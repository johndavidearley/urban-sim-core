#include "src/persistence/GameSaveStore.hpp"
#include "src/visualization/SaveBrowser.hpp"
#include "src/visualization/PlayerSettings.hpp"
#include "src/visualization/PerformanceCapture.hpp"
#include "src/visualization/RealtimeTickSchedule.hpp"
#include "src/visualization/CityGuideUI.hpp"
#include <numeric>
#include "src/gameplay/PipeTool.hpp"
#include "src/persistence/UtilityJson.hpp"
#include "src/systems/UtilityNetworkSystem.hpp"
#include "src/persistence/EnvironmentJson.hpp"
#include <iomanip>
#include "src/systems/EnvironmentSystem.hpp"
#include "src/visualization/RoadAlignmentRender.hpp"
#include "src/visualization/ScenePicking3D.hpp"
#include "src/visualization/Scene3D.hpp"
#include "src/visualization/CityActivityRender.hpp"
#include "src/visualization/UtilityOverlayGeometry.hpp"
#include "src/gameplay/CatalogUnlocks.hpp"
#include <algorithm>
#include <cctype>
#include "src/visualization/RegionalManagement.hpp"
#include <climits>
#include "src/persistence/CityHistoryJson.hpp"
#include "src/persistence/TransitReportJson.hpp"
#include "src/persistence/RegionalSettlementJson.hpp"
#include "src/persistence/TourismJson.hpp"
#include "src/systems/RegionalLogistics.hpp"
#include "src/persistence/CityAlertsJson.hpp"
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <future>
#include <iostream>
#include <limits>
#include <queue>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "src/visualization/DrawList.hpp"

#include "src/entities/EntityStore.hpp"
#include "src/entities/PopulationStore.hpp"
#include "src/gameplay/BulldozeTool.hpp"
#include "src/gameplay/DistrictTool.hpp"
#include "src/gameplay/RoadTool.hpp"
#include "src/gameplay/PortTool.hpp"
#include "src/gameplay/HotelTool.hpp"
#include "src/gameplay/Monuments.hpp"
#include "src/gameplay/ServiceTool.hpp"
#include "src/gameplay/ZoneTool.hpp"
#include "src/networks/RoadNetwork.hpp"
#include "src/persistence/GameplaySessionSystem.hpp"
#include "src/systems/DistrictSystem.hpp"
#include "src/systems/ServiceSystem.hpp"
#include "src/visualization/IsometricProjection.hpp"
#include "src/world/CityMap.hpp"
#include "src/world/TerrainGenerator.hpp"
#include "src/gameplay/StarterHighway.hpp"
#include "src/world/Zoning.hpp"

#include "src/visualization/VisualizerHud.hpp"
#include "src/visualization/VisualizerOverlay.hpp"
#include "src/visualization/VisualizerRender.hpp"
#include "src/visualization/TransitOverlay.hpp"
#include <unordered_set>
#include "src/visualization/VisualizerSession.hpp"
#include "src/visualization/VisualizerTypes.hpp"

#include "src/visualization/GraphicsSmoke.hpp"
#include "src/visualization/VulkanRenderer.hpp"
#include "src/visualization/WindowHost.hpp"
#define GLFW_INCLUDE_NONE
#include "src/playtest/PlaytestBridge.hpp"
#include "src/visualization/VisualizerApp.hpp"
#include <GLFW/glfw3.h>
using namespace visualizer;

int runVisualizer(int argc, char *argv[], visualizer::PlaytestBridge *bridge) {
  PerformanceCapture performance(environmentValue("URBAN_SIM_PERFORMANCE_CSV").value_or(""));
  WindowHost host(1280, 800);
  const auto preferencesPath=PlayerSettings::path(bridge!=nullptr);
  const bool graphicsProbe=argc>1 && (std::string(argv[1])=="--graphics-smoke" || std::string(argv[1])=="--graphics-benchmark");
  auto preferences=graphicsProbe?PlayerSettings{}:PlayerSettings::load(preferencesPath);
  gReadableUiText=preferences.readable;
  if(!graphicsProbe && std::filesystem::exists(preferencesPath)) {
    const auto size=PlayerSettings::sizes[size_t(preferences.resolution)];host.displayMode(preferences.borderless,size.x,size.y);
  }
  auto pendingPreferences=preferences;
  bool showSettings=false,settingsHelp=false;
  std::string settingsStatus;
  host.playtestInput = bridge != nullptr;
  if (bridge)
    host.playtestClock = [&]() {
      return bridge->deterministic
                 ? bridge->animationTime()
                 : static_cast<uint32_t>(glfwGetTime() * 1000);
    };
  VulkanRenderer gpu(host.window());
  DrawList drawList;
  ScenePicking3D scenePicking;
  CityActivity cityActivity;
  DrawList *renderer = &drawList;
  int windowWidth = 1280, windowHeight = 800;
  if (argc > 1 && (std::string(argv[1]) == "--graphics-smoke" ||
                   std::string(argv[1]) == "--graphics-benchmark")) {
    return runGraphicsSmoke(host, gpu, argc > 2 ? argv[2] : "graphics-smoke",
                            std::string(argv[1]) == "--graphics-benchmark");
  }
  // Opt-in bridge runs exercise the production store in an isolated run folder.
  const bool protectedSaves=!bridge || environmentValue("URBAN_SIM_PROTECTED_SAVES").has_value();
  GameSaveStore playerSaves(bridge?std::filesystem::current_path()/"player-saves":GameSaveStore::defaultRoot());
  std::string kSessionPath = "urban_sim_session.json";
  std::string recoveryNotice;
  std::string activeSaveName="City";
  bool showSaveBrowser=false;
  SaveBrowser saveBrowser;
  auto resolvePlayerSave = [&]() {
    bool recovered=false;
    auto path=playerSaves.recover(activeSaveName,recovered,&recoveryNotice);
    if(path.empty() && !std::filesystem::exists(playerSaves.root()/"City.json") &&
       !std::filesystem::exists(playerSaves.root()/"Autosave.json") && std::filesystem::exists("urban_sim_session.json")) {
      recoveryNotice="LEGACY CITY LOADED - F5 SAVES TO YOUR USER FOLDER";
      return std::string("urban_sim_session.json");
    }
    if(path.empty()) {
      path=playerSaves.recover("Autosave",recovered,&recoveryNotice);
      if(!path.empty()) recoveryNotice="RECOVERED AUTOSAVE - F5 TO KEEP THIS CITY";
      else {
        std::cerr<<"Player save recovery: "<<recoveryNotice<<'\n';
        recoveryNotice="CANNOT LOAD CITY OR AUTOSAVE - CURRENT CITY KEPT";
      }
    } else if(!recovered) recoveryNotice.clear();
    return path;
  };
  const StartScreenResult start =
      runStartScreen(host, gpu, renderer, windowWidth, windowHeight, bridge);
  if (start.quit)
    return 0;

  int mapSize = start.mapSize;
  std::string startupError;
  if (start.loadSession) {
    if(!start.selectedSession.empty()) {
      kSessionPath=start.selectedSession;activeSaveName=start.selectedSaveName;
    } else if(protectedSaves) kSessionPath=resolvePlayerSave();
    int savedWidth = 0;
    int savedHeight = 0;
    if (!GameplaySessionSystem::readMapDimensions(kSessionPath, savedWidth,
                                                  savedHeight, &startupError) ||
        savedWidth != savedHeight) {
      mapSize = 64;
      if (startupError.empty()) {
        startupError = "saved map must be square";
      }
    } else {
      mapSize = savedWidth;
    }
  }

  CityMap map({mapSize, mapSize});
  RoadNetwork roads(map);
  EntityStore store;
  PopulationStore population;
  std::vector<ServiceFacility> facilities;
  DistrictSystem districts;
  LiveSimulationState liveState;
  if (bridge)
    liveState.simulationSeed = bridge->simulationSeed;
  int64_t initialFunds = 50000;
  bool loadedAtStartup = false;

  if (start.loadSession && startupError.empty()) {
    GameplaySessionState session;
    if (GameplaySessionSystem::load(kSessionPath, map, roads, store, population,
                                    session, &startupError)) {
      facilities = std::move(session.facilities);
      initialFunds = session.funds;
      liveState.tick = session.tick;
      liveState.budgetPolicy = session.budgetPolicy;
      liveState.treasuryLedger = session.treasuryLedger;
      liveState.history = session.history;
      liveState.milestones = session.milestones;
      liveState.uniqueProgress = session.uniqueProgress;
      liveState.alerts = session.alerts;
      liveState.transitReport = session.transitReport;
      liveState.regionalConnections = session.regionalConnections;
      liveState.regionalSettlement = session.regionalSettlement;
      liveState.tourism = session.tourism;
      liveState.regionalLogisticsEnabled = session.regionalLogisticsEnabled;
      liveState.nextRegionalConnectionId = session.nextRegionalConnectionId;
      liveState.simulationSeed = session.simulationSeed;
      liveState.enableDisasters = session.enableDisasters;
      liveState.disasters = session.disasters;
      liveState.paused = session.paused;
      liveState.tickIntervalMs = session.tickIntervalMs;
      liveState.demand = session.demand;
      liveState.treasuryRevenue = session.treasuryRevenue;
      liveState.treasuryExpenses = session.treasuryExpenses;
      liveState.treasuryNet = session.treasuryNet;
      liveState.treasuryDebt = session.treasuryDebt;
      liveState.treasuryInterestRemainder = session.treasuryInterestRemainder;
      liveState.bond = session.bond;
      liveState.populationTarget = session.populationTarget;
      liveState.migrationConditions = session.migrationConditions;
      liveState.populationChange = session.populationChange;
      liveState.districtGrowthModifiers = session.growthModifiers;
      liveState.laggedEducationCoverage = session.laggedEducationCoverage;
      liveState.deathcareState.fractionalDeaths = session.fractionalDeaths;
      liveState.deathcareState.awaitingDisposition =
          session.awaitingDisposition;
      liveState.autonomousGrowth = session.autonomousGrowth;
      liveState.construction = city_sim::ConstructionState{};
      liveState.construction.extent = session.autonomousExtent;
      liveState.construction.emptyZonedCount = session.emptyZonedCount;
      liveState.transitRoutes = std::move(session.transitRoutes);
      liveState.transitCache = TransitCoverageCache{};
      applySessionDistricts(districts, session);
      loadedAtStartup = true;
    }
  }

  if (bridge && start.loadSession && !startupError.empty())
    throw std::runtime_error("Session load failed: " + startupError);

  const bool newCityWithHighway = !loadedAtStartup && (!bridge || start.starterHighway);
  if (!loadedAtStartup) {
    if (start.generateTerrain) {
      TerrainParams terrain;
      if (newCityWithHighway) {
        terrain.roadCorridor = starter_highway::corridor(map);
        const Coord end = starter_highway::junction(map);
        terrain.buildArea = TerrainBuildArea{{end.x - 3, end.y - 4}, {end.x + 5, end.y + 4}};
      }
      else if (bridge && bridge->journeyTerrain && mapSize == 96)
        terrain.buildArea = TerrainBuildArea{{4, 34}, {70, 66}};
      TerrainGenerator::generate(map, bridge ? bridge->terrainSeed : 42u, terrain);
    }
    if (newCityWithHighway)
      starter_highway::build(roads);
    facilities.clear();
    liveState.demand = Zoning::calculateDemand(1000u);
    liveState.paused = true;
  }
  if(!loadedAtStartup) {EnvironmentSystem::initialize(map,bridge ? bridge->simulationSeed : 98765u);map.pipeNetworksEnabled()=true;}
  refreshLiveDerivedState(map, roads, store, population, facilities, liveState,
                          98765u, false, true, loadedAtStartup);
  refreshRouteHeat(store, population, roads, liveState,
                   bridge ? bridge->simulationSeed : 98765u);

  const int minimumTilePixels =
      std::max(2, (windowWidth + mapSize - 1) / mapSize);
  int tilePixels = std::max(28, minimumTilePixels);
  int viewX = 0;
  int viewY = 0;
  bool threeDimensionalView = true;
  bool perspectiveView = false;
  float cameraYaw = 45.f, cameraPitch = 35.f;
  bool showBudgetPanel = false;
  bool showTransportPanel = false;
  bool showRegionalPanel = false;
  bool showUniquePanel = false;
  uint32_t selectedUnique = 1;
  bool monumentCatalog=false;
  uint32_t selectedMonument=1;
  size_t selectedRegionalTerminal = 0;
  size_t selectedRegionalHotel = 0;
  size_t selectedRegionalAlert = 0;
  bool regionalHotelTab = false;
  int regionalFocus = 0;
  size_t selectedTransitRoute = 0;
  int budgetFocus=-1,transportFocus=-1;
  uint32_t inspectedTrendTick=0;
  Coord pinnedInspector{-1,-1};
  bool budgetServices = false;
  bool budgetTrends = false;
  bool budgetAlerts = false;
  bool budgetBonds = false;
  int bondPrincipalChoice = 0, bondTermChoice = 0;
  bool cleanUiMode = false;
  float cameraOffsetX = 0.f;
  float cameraOffsetY = 0.f;
  TransitOverlayCache transitOverlayCache;
  OverlayMode overlayMode = OverlayMode::Zone;
  bool showLegend = true;
  bool roadToolActive = false;
  RoadClass selectedRoadClass = RoadClass::Local;
  int roadElevation=0;
  int roadLayout=0; // Existing grid drag, continuous line, Bezier, roundabout.
  bool roadSnap=true;
  int roadClickStage=0;
  glm::vec2 roadAnchor{0,0},roadControl{0,0};
  const std::array<const char*,4> roadLayouts{{"GRID DRAG","LINE","CURVE","ROUNDABOUT"}};
  bool zoneToolActive = false;
  bool bulldozeToolActive = false;
  bool serviceToolActive = false;
  bool districtToolActive = false;
  bool portToolActive = false;
  int portAction = 0; // Cargo, passenger, remove, enable/disable, capacity.
  const std::array<const char*,9> portActions{{"CARGO","PASSENGER","REMOVE","ON/OFF","CAPACITY","AIRPORT","HOTEL","UNIQUE","MONUMENT"}};
  auto monumentButtonRect=[&]() {return visualizer::Rect{windowWidth-366,windowHeight-268,112,32};};
  auto overMonumentButton=[&](int x,int y) {return pointInRect(x,y,monumentButtonRect());};
  auto uniqueButtonRect=[&]() {return visualizer::Rect{windowWidth-246,windowHeight-268,112,32};};
  auto overUniqueButton=[&](int x,int y) {return pointInRect(x,y,uniqueButtonRect());};
  auto portButtonRect=[&]() {return visualizer::Rect{windowWidth-126,windowHeight-108,112,32};};
  auto overPortButton=[&](int x,int y) {
    const auto r=portButtonRect();return x>=r.x && y>=r.y && x<r.x+r.w && y<r.y+r.h;
  };
  auto airportButtonRect=[&]() {return visualizer::Rect{windowWidth-126,windowHeight-148,112,32};};
  auto overAirportButton=[&](int x,int y) {
    const auto r=airportButtonRect();return x>=r.x && y>=r.y && x<r.x+r.w && y<r.y+r.h;
  };
  auto hotelButtonRect=[&]() {return visualizer::Rect{windowWidth-126,windowHeight-188,112,32};};
  auto overHotelButton=[&](int x,int y) {
    const auto r=hotelButtonRect();return x>=r.x && y>=r.y && x<r.x+r.w && y<r.y+r.h;
  };
  auto regionalButtonRect=[&]() {return visualizer::Rect{windowWidth-126,windowHeight-268,112,32};};
  auto tourismButtonRect=[&]() {return visualizer::Rect{windowWidth-126,windowHeight-228,112,32};};
  auto overTourismButton=[&](int x,int y) {
    const auto r=tourismButtonRect();return x>=r.x && y>=r.y && x<r.x+r.w && y<r.y+r.h;
  };
  auto terminalPlacement=[&]() {return portAction<2 || portAction==5;};
  auto terminalKind=[&]() {return portAction==0 ? regional::Kind::CargoPort :
    (portAction==1 ? regional::Kind::PassengerTerminal : regional::Kind::Airport);};
  auto overPortBanner=[&](int x,int y) {
    return portToolActive && !cleanUiMode && x>=14 && x<windowWidth-140 &&
      y>=windowHeight-166 && y<windowHeight-66;
  };
  ServiceType selectedService = ServiceType::Fire;
  PowerSourceType selectedPowerSource = PowerSourceType::Generic;
  bool surfaceWaterTool = start.generateTerrain && !loadedAtStartup;
  bool sewageTreatmentTool = false;
  bool clinicTool = true;
  auto treatmentMode = [&]() {
    return surfaceWaterTool && sewageTreatmentTool && selectedService == ServiceType::Sanitation;
  };
  auto surfaceMode = [&]() {
    return surfaceWaterTool && (selectedService == ServiceType::Water || selectedService == ServiceType::Sanitation);
  };
  auto serviceOptions = [&]() {
    ServicePlacementOptions options;
    options.surfaceWater = surfaceMode();
    options.sewageTreatment = treatmentMode();
    options.clinic = selectedService == ServiceType::Health && clinicTool;
    if (selectedService == ServiceType::Power) options.powerSource = selectedPowerSource;
    return options;
  };
  // "COAL PLANT", "SUBSTATION": same capitals as every other toast.
  auto powerFacilityName = [](PowerSourceType source) {
    if (source == PowerSourceType::Substation) return std::string("SUBSTATION");
    std::string name = ServiceSystem::powerSourceTypeToString(source);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::toupper(c); });
    return name + " PLANT";
  };
  auto powerPlantLabel = [&]() {
    const PowerPlantSpec spec = ServiceTool::powerPlant(selectedPowerSource);
    std::string label = powerFacilityName(selectedPowerSource) + " " +
      std::to_string(static_cast<int>(spec.capacityMW)) + " MW $" +
      std::to_string(spec.constructionCost) + " + $" + std::to_string(spec.operatingCost) + "/TICK";
    if (selectedPowerSource == PowerSourceType::Solar) label += " - 2X2";
    if (selectedPowerSource == PowerSourceType::Hydro) label += " - SHORE";
    if (selectedPowerSource == PowerSourceType::Substation) label += " - REACH ONLY";
    return label;
  };
  ZoneType selectedZone = ZoneType::Residential;
  DistrictArchetype selectedArchetype = DistrictArchetype::General;
  bool toolDragging = false;
  Coord toolDragStart{0, 0};
  bool pipeToolActive=false,pipeSnap=true,pipeRemove=false;
  int pipeKind=3;
  glm::vec2 pipeStart{};
  PipePlan pipePlan;
  RoadPlan roadPlan;
  ZonePlan zonePlan;
  BulldozePlan bulldozePlan;
  ServicePlan servicePlan;
  DistrictPlan districtPlan;
  DistrictId selectedDistrictId = 0;
  constexpr int64_t kStarvedDistrictBudgetCap = 1;
  int64_t funds = initialFunds;
  liveState.uniqueProgress.observeCurrent(funds,population.getTotalPopulation(),
    static_cast<uint32_t>(population.getTotalPopulation()*std::clamp(liveState.laggedEducationCoverage,0.f,1.f)));
  liveState.lowFunds = funds > 0 && funds < 5000;
  liveState.bankrupt = funds == 0 && liveState.treasuryDebt > 0;
  uint32_t lastHudRefreshMs = 0;
  int mouseX = 0;
  int mouseY = 0;
  bool cameraOrbiting = false;
  bool cameraPanning{false};
  int cameraLastX = 0;
  int cameraLastY = 0;
  int cameraPanRemainderX = 0;
  int cameraPanRemainderY = 0;
  ToastNotification toast;
  int onboardingStep = loadedAtStartup ? 6 : 0;
  bool guideBudgetReviewed = false;
  bool guideSaved=loadedAtStartup;
  bool showOnboarding = !loadedAtStartup;
  bool sessionDirty = !loadedAtStartup;
  bool showQuitDialog = false;

  auto camera3D = [&]() {
    Camera3D camera;
    camera.yaw = cameraYaw; camera.pitch = cameraPitch;
    camera.scale = tilePixels / 1.41421356f;
    camera.originX = windowWidth*.5f + cameraOffsetX;
    camera.originY = std::max(18.f, (windowHeight-mapSize*tilePixels*.5f)*.5f) + cameraOffsetY;
    camera.depthRange = std::max(512.f, mapSize*8.f);
    const auto offset=camera.project({float(viewX),0.f,float(viewY)});
    camera.originX -= offset.x-camera.originX;
    camera.originY -= offset.y-camera.originY;
    camera.perspective = perspectiveView;
    camera.centerX = windowWidth*.5f; camera.centerY = windowHeight*.5f;
    camera.focalLength = std::max(200.f,windowHeight*1.2f);
    return camera;
  };
  auto constructionToolActive = [&]() {
    return roadToolActive || zoneToolActive || bulldozeToolActive ||
           serviceToolActive || districtToolActive || portToolActive;
  };
  auto cameraCanOrbit = [&]() { return threeDimensionalView && !constructionToolActive(); };
  auto orbitCamera = [&](float turn, float tilt) {
    auto camera = camera3D();
    const float previousX = camera.originX, previousY = camera.originY;
    camera.orbitAt(windowWidth*.5f, windowHeight*.5f, turn, tilt);
    cameraYaw = camera.yaw; cameraPitch = camera.pitch;
    cameraOffsetX += camera.originX - previousX;
    cameraOffsetY += camera.originY - previousY;
  };
  auto tileAtScreen = [&](int screenX, int screenY) {
    if (threeDimensionalView) {
      return camera3D().screenToTile({screenX, screenY});
    }
    return Coord{viewX + screenX / tilePixels, viewY + screenY / tilePixels};
  };
  auto roadPointAtScreen=[&](int x,int y) {
    if(threeDimensionalView) {
      if(selectedRoadClass==RoadClass::Ramp && roadElevation==1) {
        const auto camera=camera3D();float best=std::max(10.f,camera.scale*.6f);best*=best;
        glm::vec2 target{-1,-1};
        for(const auto& host:roads.alignments()) if(host.roadClass==RoadClass::Highway && host.elevation==1)
          for(const auto& curve:host.curves) {
            const int steps=curve.subdivisions();
            for(int i=1;i<steps;++i) {
              const float t=float(i)/steps;if(host.height(t)<.799f) continue;
              const auto p=curve.point(t);const auto screen=camera.worldToScreen({p.x,host.height(t),p.y});
              const float dx=float(screen.x-x),dy=float(screen.y-y),distance=dx*dx+dy*dy;
              if(distance<best) {best=distance;target=p;}
            }
          }
        if(target.x>=0) return target;
      }
      const auto p=camera3D().ground(float(x),float(y));
      if(!p.valid) return glm::vec2{-1,-1};
      return glm::vec2{p.x,p.z};
    }
    return glm::vec2{viewX+float(x)/tilePixels,viewY+float(y)/tilePixels};
  };
  auto roadBar=[&]() {return visualizer::Rect{std::max(12,(windowWidth-620)/2),windowHeight-116,620,48};};
  auto overRoadBar=[&](int x,int y) {
    return (roadToolActive || bulldozeToolActive) && pointInRect(x,y,roadBar());
  };
  auto cancelRoadGesture=[&]() {roadClickStage=0;toolDragging=false;roadPlan={};};
  auto changeRoadElevation=[&](int level) {
    roadElevation=std::clamp(level,-1,1);cancelRoadGesture();bulldozePlan={};
    if(roadElevation!=0 && (roadLayout==0 || roadLayout==3)) roadLayout=1;
  };
  auto cycleRoadLayout=[&]() {
    roadLayout=(roadLayout+1)%4;cancelRoadGesture();
    if((int(selectedRoadClass)>=2 && roadLayout==0) || (roadElevation!=0 && (roadLayout==0 || roadLayout==3))) roadLayout=1;
  };
  auto cycleRoadClass=[&]() {
    selectedRoadClass=static_cast<RoadClass>((int(selectedRoadClass)+1)%4);cancelRoadGesture();
    if((int(selectedRoadClass)>=2 && roadLayout==0) || (roadElevation!=0 && (roadLayout==0 || roadLayout==3))) roadLayout=1;
  };
  auto previewAlignment=[&](glm::vec2 point) {
    RoadAlignment alignment;
    if(roadLayout==3) {
      const auto delta=point-roadAnchor;
      alignment=RoadTool::roundabout(roadAnchor,std::sqrt(delta.x*delta.x+delta.y*delta.y),selectedRoadClass,roadSnap);
    } else if(roadLayout==2 && roadClickStage==2) {
      alignment=RoadTool::curve(roadAnchor,roadControl,point,selectedRoadClass,roadSnap);
    } else alignment=RoadTool::straight(roadAnchor,point,selectedRoadClass,roadSnap);
    alignment.elevation=roadElevation;
    roadPlan=RoadTool::planAlignment(map,roads,alignment,funds,&facilities);
  };
  auto inspectorTileAtScreen = [&](int screenX,int screenY) {
    if(!threeDimensionalView) return tileAtScreen(screenX,screenY);
    if(screenX<0 || screenY<0 || screenX>=windowWidth || screenY>=windowHeight) return Coord{-1,-1};
    // Keyboard pinning and tool queries may follow camera or city changes in
    // the same event batch, so rebuild from current geometry for these queries.
    DrawList scratch;scratch.viewportWidth=windowWidth;scratch.viewportHeight=windowHeight;
    scratch.frameTimeMs=renderer->frameTimeMs;
    ScenePicking3D picking;
    const auto delivered=liveState.budgetPolicy.fundedFacilities(facilities);
    const auto& shown=(overlayMode==OverlayMode::Zone || overlayMode==OverlayMode::Transit) ? facilities : delivered;
    const TransitMarks* marks=overlayMode==OverlayMode::Transit ? &transitOverlayCache.update(roads,liveState.transitRoutes) : nullptr;
    const auto camera=camera3D();
    drawCity3D(&scratch,camera,map,roads,store,shown,overlayMode,liveState.routeHeatByTile,
               liveState.waste.happinessPenalty+liveState.deathcare.happinessPenalty,
               districts,selectedDistrictId,marks,&liveState.regionalConnections,&picking);
    return picking.pick(camera,{screenX,screenY});
  };
  auto centerCameraOn = [&](Coord tile, float x, float y) {
    auto camera = camera3D();
    const float previousX=camera.originX, previousY=camera.originY;
    camera.centerOn({tile.x+.5f,0.f,tile.y+.5f},x,y);
    cameraOffsetX += camera.originX-previousX;
    cameraOffsetY += camera.originY-previousY;
  };
  auto focusDevelopedArea = [&]() {
    int minX = mapSize;
    int minY = mapSize;
    int maxX = -1;
    int maxY = -1;
    for (int y = 0; y < mapSize; ++y) {
      for (int x = 0; x < mapSize; ++x) {
        const Tile &tile = map.getTile({x, y});
        if (!tile.hasRoad && tile.buildingId == 0 && tile.zone == 0)
          continue;
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
      }
    }
    for (const ServiceFacility &facility : facilities) {
      const int span = facilityFootprintSpan(facility);
      minX = std::min(minX, facility.position.x);
      minY = std::min(minY, facility.position.y);
      maxX = std::max(maxX, facility.position.x + span - 1);
      maxY = std::max(maxY, facility.position.y + span - 1);
    }
    const Coord center = maxX >= 0 ? Coord{(minX + maxX) / 2, (minY + maxY) / 2}
                                   : Coord{mapSize / 2, mapSize / 2};
    if (!threeDimensionalView) {
      const int visibleX = std::max(1, windowWidth / tilePixels);
      const int visibleY = std::max(1, windowHeight / tilePixels);
      viewX = std::clamp(center.x - visibleX / 2, 0, std::max(0, mapSize - visibleX));
      viewY = std::clamp(center.y - visibleY / 2, 0, std::max(0, mapSize - visibleY));
    }
    cameraOffsetX = 0;
    cameraOffsetY = 0;
    centerCameraOn(center,windowWidth*.5f,windowHeight*.5f);
  };
  if (newCityWithHighway)
    centerCameraOn(starter_highway::junction(map),windowWidth*.5f,windowHeight*.5f);
  else
    focusDevelopedArea();

  bool lastActionSuccess = true;
  auto notify = [&](const std::string &message, bool success) {
    lastActionSuccess = success;
    toast.message = message;
    toast.color = success ? RGB{105, 230, 135} : RGB{255, 125, 110};
    toast.expiresAtMs = host.timeMs() + 2400u;
  };
  if (!startupError.empty()) {
    notify("LOAD FAILED - NEW CITY STARTED", false);
  } else if (loadedAtStartup) {
    notify(protectedSaves && !recoveryNotice.empty()?recoveryNotice:"GAME LOADED", true);
  }

  auto executeSimulationTick = [&]() {
    const auto tickStarted = performance.enabled() ? PerformanceCapture::Clock::now() : PerformanceCapture::Clock::time_point{};
    if (bridge)
      ++bridge->revision;
    const auto previousMilestone = liveState.milestones.highestReached;
    const auto previousUniqueProgress = liveState.uniqueProgress;
    const bool wasLow = liveState.lowFunds;
    const bool wasBankrupt = liveState.bankrupt;
    const bool wasInDebt = liveState.treasuryDebt > 0;
    runSimulationTick(map, roads, store, population, facilities, districts,
                      liveState, funds);
    if (performance.enabled()) performance.tick(PerformanceCapture::ms(PerformanceCapture::Clock::now() - tickStarted));
    sessionDirty = true;
    if (liveState.milestones.highestReached > previousMilestone) {
      showOnboarding = true;
      notify("POPULATION MILESTONE " + std::to_string(liveState.milestones.highestReached) + " RESIDENTS", true);
    } else if (std::any_of(uniques::catalog.begin(),uniques::catalog.end(),[&](const auto& item) {
        return !previousUniqueProgress.unlocked(item.id) && liveState.uniqueProgress.unlocked(item.id); })) {
      notify("UNIQUE BUILDING UNLOCKED - E TO VIEW",true);
    } else if (liveState.treasuryDebt > 0 && !wasInDebt) {
      notify("CITY TOOK ON DEBT $" + std::to_string(liveState.treasuryDebt),
             false);
    } else if (liveState.treasuryDebt == 0 && wasInDebt) {
      notify("DEBT PAID OFF", true);
    } else if (liveState.bankrupt && !wasBankrupt) {
      notify("BUDGET DEFICIT CANNOT BE PAID", false);
    } else if (liveState.lowFunds && !wasLow) {
      notify("LOW FUNDS - WATCH THE BUDGET", false);
    } else if (!liveState.lowFunds && !liveState.bankrupt &&
               liveState.treasuryDebt == 0 && (wasLow || wasBankrupt)) {
      notify("TREASURY RECOVERED", true);
    } else if (liveState.alerts.hasNotice()) {
      notify("CITY ALERTS " + std::to_string(liveState.alerts.activeCount()) + " ACTIVE - F7", false);
    }
  };

  uint32_t lastAutosaveTick=liveState.tick;
  auto saveSession = [&](bool automatic=false,const std::string& namedSlot=std::string{}) -> bool {
    GameplaySessionState session;
    session.funds = funds;
    session.tick = liveState.tick;
    session.budgetPolicy = liveState.budgetPolicy;
    session.treasuryLedger = liveState.treasuryLedger;
    session.history = liveState.history;
    session.milestones = liveState.milestones;
    session.uniqueProgress = liveState.uniqueProgress;
    session.alerts = liveState.alerts;
    session.transitReport = liveState.transitReport;
    session.regionalConnections = liveState.regionalConnections;
    session.regionalSettlement = liveState.regionalSettlement;
    session.tourism = liveState.tourism;
    session.regionalLogisticsEnabled = liveState.regionalLogisticsEnabled;
    session.nextRegionalConnectionId = liveState.nextRegionalConnectionId;
    session.simulationSeed = liveState.simulationSeed;
    session.enableDisasters = liveState.enableDisasters;
    session.disasters = liveState.disasters;
    session.paused = liveState.paused;
    session.tickIntervalMs = liveState.tickIntervalMs;
    session.demand = liveState.demand;
    session.treasuryRevenue = liveState.treasuryRevenue;
    session.treasuryExpenses = liveState.treasuryExpenses;
    session.treasuryNet = liveState.treasuryNet;
    session.treasuryDebt = liveState.treasuryDebt;
    session.treasuryInterestRemainder = liveState.treasuryInterestRemainder;
    session.bond = liveState.bond;
    session.populationTarget = liveState.populationTarget;
    session.migrationConditions = liveState.migrationConditions;
    session.populationChange = liveState.populationChange;
    session.growthModifiers = liveState.districtGrowthModifiers;
    session.laggedEducationCoverage = liveState.laggedEducationCoverage;
    session.fractionalDeaths = liveState.deathcareState.fractionalDeaths;
    session.awaitingDisposition = liveState.deathcareState.awaitingDisposition;
    session.autonomousGrowth = liveState.autonomousGrowth;
    session.autonomousExtent = liveState.construction.extent;
    session.emptyZonedCount = liveState.construction.emptyZonedCount;
    session.facilities = facilities;
    session.transitRoutes = liveState.transitRoutes;
    captureSessionDistricts(districts, session);
    std::string error;
    const auto writeSave = [&] {
      if (!protectedSaves && namedSlot.empty()) {
        return GameplaySessionSystem::save(kSessionPath, map, roads, store,
                                           population, session, &error);
      }
      const auto& slot = namedSlot.empty() ? activeSaveName : namedSlot;
      return playerSaves.save(automatic ? "Autosave" : slot, map, roads, store,
                              population, session, &error);
    };
    bool saved;
    if (bridge) {
      saved = writeSave();
    } else {
      // Keep the last city frame visible while the writer reads the city.
      // Poll native events without dispatching gameplay until the write ends.
      const auto residents = population.getTotalPopulation();
      auto pending = std::async(std::launch::async, writeSave);
      DrawList savingFrame = *renderer;
      const auto cityVertices = savingFrame.vertices.size();
      const ToastNotification saving{
          automatic ? "AUTOSAVING..." : "SAVING...", {220, 235, 245}, UINT32_MAX};
      constexpr std::chrono::milliseconds frameDelay{8};
      while (pending.wait_for(std::chrono::milliseconds{0}) != std::future_status::ready) {
        glfwPollEvents();
        if (host.drawable()) {
          int width, height;
          host.dimensions(width, height);
          savingFrame.vertices.resize(cityVertices);
          drawToast(&savingFrame, width, saving, 0);
          if (gpu.present(savingFrame)) {
            performance.present(session.tick, session.tickIntervalMs,
                                residents, width, height, true);
          }
        }
        pending.wait_for(frameDelay);
      }
      saved = pending.get();
      liveState.lastTickMs = host.timeMs();
    }
    if (saved) {
      if(!automatic) {guideSaved=true;if(!namedSlot.empty()) activeSaveName=namedSlot;}
      notify(automatic?"AUTOSAVE COMPLETE":"GAME SAVED", true);
      if(!automatic) sessionDirty = false;
      return true;
    } else {
      if(protectedSaves) {
        std::cerr<<"Player save: "<<error<<'\n';
        notify("SAVE FAILED - PREVIOUS SAVES KEPT",false);
      } else notify(error.empty() ? "SAVE FAILED" : error, false);
      return false;
    }
  };

  auto loadSession = [&](const std::string& selectedPath=std::string{},const std::string& selectedName=std::string{}) {
    if(!selectedPath.empty()) {kSessionPath=selectedPath;recoveryNotice.clear();}
    else if(protectedSaves) {
      const auto path=resolvePlayerSave();
      if(path.empty()) {notify(recoveryNotice,false);return false;}
      kSessionPath=path;
    }
    GameplaySessionState session;
    std::string error;
    if (!GameplaySessionSystem::load(kSessionPath, map, roads, store,
                                     population, session, &error)) {
      notify(error.empty() ? "LOAD FAILED" : error, false);
      return false;
    }
    if(!selectedName.empty()) activeSaveName=selectedName;
    funds = session.funds;
    liveState.tick = session.tick;
    liveState.budgetPolicy = session.budgetPolicy;
    liveState.treasuryLedger = session.treasuryLedger;
    liveState.history = session.history;
    liveState.milestones = session.milestones;
    liveState.uniqueProgress = session.uniqueProgress;
    liveState.alerts = session.alerts;
    liveState.transitReport = session.transitReport;
    liveState.regionalConnections = session.regionalConnections;
    liveState.regionalSettlement = session.regionalSettlement;
    liveState.tourism = session.tourism;
    liveState.regionalLogisticsEnabled = session.regionalLogisticsEnabled;
    liveState.nextRegionalConnectionId = session.nextRegionalConnectionId;
    liveState.simulationSeed = session.simulationSeed;
    liveState.enableDisasters = session.enableDisasters;
    liveState.disasters = session.disasters;
    liveState.paused = session.paused;
    liveState.tickIntervalMs = session.tickIntervalMs;
    liveState.demand = session.demand;
    cityActivity.invalidate();
    liveState.treasuryRevenue = session.treasuryRevenue;
    liveState.treasuryExpenses = session.treasuryExpenses;
    liveState.treasuryNet = session.treasuryNet;
    liveState.treasuryDebt = session.treasuryDebt;
    liveState.treasuryInterestRemainder = session.treasuryInterestRemainder;
    liveState.bond = session.bond;
    liveState.treasuryDebtIssued = 0;
    liveState.treasuryDebtRepaid = 0;
    liveState.treasuryInterestCharged = 0;
    liveState.treasuryShortfall = 0;
    liveState.lowFunds = funds > 0 && funds < 5000;
    liveState.bankrupt = funds == 0 && liveState.treasuryDebt > 0;
    liveState.populationTarget = session.populationTarget;
    liveState.migrationConditions = session.migrationConditions;
    liveState.populationChange = session.populationChange;
    liveState.districtGrowthModifiers = session.growthModifiers;
    liveState.laggedEducationCoverage = session.laggedEducationCoverage;
    liveState.deathcareState.fractionalDeaths = session.fractionalDeaths;
    liveState.deathcareState.awaitingDisposition = session.awaitingDisposition;
    liveState.autonomousGrowth = session.autonomousGrowth;
    liveState.construction = city_sim::ConstructionState{};
    liveState.construction.extent = session.autonomousExtent;
    liveState.construction.emptyZonedCount = session.emptyZonedCount;
    liveState.lastTickMs = host.timeMs();
    liveState.transitRoutes = std::move(session.transitRoutes);
    liveState.transitCache = TransitCoverageCache{};
    liveState.transitSummary = TransitSummary{};
    pinnedInspector={-1,-1};inspectedTrendTick=0;budgetFocus=transportFocus=-1;selectedTransitRoute=0;
    showUniquePanel=false;monumentCatalog=false;selectedMonument=1;selectedUnique=1;selectedRegionalTerminal=selectedRegionalHotel=selectedRegionalAlert=0;regionalHotelTab=false;regionalFocus=0;showRegionalPanel=false;
    liveState.serviceCache = ServiceCoverageCache{};
    facilities = std::move(session.facilities);
    applySessionDistricts(districts, session);
    refreshLiveDerivedState(map, roads, store, population, facilities,
                            liveState, 3001u + (liveState.tick * 31u), false,
                            true, true);
    refreshRouteHeat(store, population, roads, liveState,
                     3001u + (liveState.tick * 31u));
    pipeToolActive=false;pipePlan={};
    roadToolActive = false;
    zoneToolActive = false;
    bulldozeToolActive = false;
    serviceToolActive = false;
    districtToolActive = false;
    portToolActive = false;
    toolDragging = false;
    roadPlan = {};
    zonePlan = {};
    bulldozePlan = {};
    servicePlan = {};
    districtPlan = {};
    selectedDistrictId = 0;
    guideSaved=true;
    onboardingStep = city_guide::Complete;
    showOnboarding = false;
    sessionDirty = false;
    notify(protectedSaves && !recoveryNotice.empty()?recoveryNotice:"GAME LOADED", true);
    return true;
  };

  auto activatePaletteTool = [&](PaletteTool tool) {
    cameraOrbiting = false;
    if (tool == PaletteTool::Zone && zoneToolActive) {
      selectedZone = nextPlayableZone(selectedZone);
    } else if (tool == PaletteTool::Service && serviceToolActive) {
      selectedService = nextPlayableService(selectedService);
    } else if (tool == PaletteTool::District && districtToolActive) {
      selectedArchetype = nextPlayableArchetype(selectedArchetype);
    }
    if(tool==PaletteTool::Pipe && pipeToolActive) pipeKind=pipeKind>=4?1:pipeKind%3+1;
    pipeToolActive=tool==PaletteTool::Pipe;pipePlan={};
    if(pipeToolActive) overlayMode=OverlayMode::Utilities;
    roadToolActive = tool == PaletteTool::Road;
    zoneToolActive = tool == PaletteTool::Zone;
    bulldozeToolActive = tool == PaletteTool::Bulldoze;
    serviceToolActive = tool == PaletteTool::Service;
    districtToolActive = tool == PaletteTool::District;
    portToolActive = tool == PaletteTool::Port;
    toolDragging = false;
    roadPlan = {};
    zonePlan = {};
    bulldozePlan = {};
    servicePlan = {};
    districtPlan = {};
  };

  auto savesShortcut=[&]() {return visualizer::Rect{144,windowHeight-56,120,42};};
  auto toggleSaves=[&]() {
    showSaveBrowser=!showSaveBrowser;
    if(showSaveBrowser) {saveBrowser.refresh(playerSaves);saveBrowser.name=activeSaveName;}
    toolDragging=cameraPanning=cameraOrbiting=false;roadPlan={};pipePlan={};
    liveState.lastTickMs=host.timeMs();
  };
  auto browserAction=[&](int action) {
    if(action==0) {toggleSaves();return;}
    if(action==7) {saveBrowser.refresh(playerSaves);return;}
    if(action==2) {
      auto name=saveBrowser.name;
      if(!GameSaveStore::validName(name) || SaveBrowser::folded(name)=="autosave") {
        saveBrowser.status="Choose a valid name; Autosave is reserved.";return;
      }
      bool exists=false;
      for(const auto& entry:saveBrowser.rows) if(SaveBrowser::folded(entry.name)==SaveBrowser::folded(name)) {
        name=entry.name;exists=true;break;
      }
      if(exists && saveBrowser.confirmation!="save:"+name) {
        saveBrowser.confirmation="save:"+name;saveBrowser.status="Replace "+name+"? Press Save city again to confirm.";return;
      }
      if(saveSession(false,name)) {
        saveBrowser.refresh(playerSaves);saveBrowser.name=name;saveBrowser.status="Saved "+name+". Previous generations are kept as backups.";
        for(size_t i=0;i<saveBrowser.rows.size();++i) if(saveBrowser.rows[i].name==name && !saveBrowser.rows[i].backup) {
          saveBrowser.selected=int(i);saveBrowser.page=int(i)/SaveBrowser::pageSize;break;
        }
      } else saveBrowser.status="Save failed. Current city and previous saves are kept.";
    }
    if(action==1 && saveBrowser.selected>=0 && saveBrowser.selected<int(saveBrowser.rows.size())) {
      const auto row=saveBrowser.rows[size_t(saveBrowser.selected)];
      if(!row.valid) {saveBrowser.status="This generation is unavailable. Choose a valid backup.";return;}
      if(row.width!=mapSize || row.height!=mapSize) {saveBrowser.status="Different map size. Load this city from the start-screen Saves browser.";return;}
      const auto key="load:"+row.name+":"+std::to_string(row.backup);
      if(sessionDirty && saveBrowser.confirmation!=key) {
        saveBrowser.confirmation=key;saveBrowser.status="Unsaved changes. Press Load selected again to replace this city.";return;
      }
      std::string reason;
      const auto path=playerSaves.resolve(row.name,row.backup,&reason);
      if(path.empty() || !loadSession(path,SaveBrowser::folded(row.name)=="autosave"?"City":row.name)) {
        saveBrowser.status="Cannot load this generation. Current city is kept.";return;
      }
      showSaveBrowser=false;liveState.lastTickMs=host.timeMs();notify("LOADED "+row.name+(row.backup?" BACKUP "+std::to_string(row.backup):""),true);
    }
  };

  auto settingsToggle=[&]() {
    showSettings=!showSettings;pendingPreferences=preferences;settingsStatus.clear();
    toolDragging=false;cameraPanning=cameraOrbiting=false;roadPlan={};pipePlan={};
    liveState.lastTickMs=host.timeMs();
  };
  auto settingsAction=[&](int action) {
    if(action==0 || (action==6 && settingsHelp)) {settingsToggle();return;}
    if(action==1) pendingPreferences.resolution=(pendingPreferences.resolution+1)%int(PlayerSettings::sizes.size());
    if(action==2) pendingPreferences.borderless=!pendingPreferences.borderless;
    if(action==3) pendingPreferences.readable=!pendingPreferences.readable;
    if(action==4) pendingPreferences={};
    if(action==5) settingsHelp=!settingsHelp;
    if(action==6) {
      if(!pendingPreferences.save(preferencesPath)) {settingsStatus="Could not save preferences; previous settings retained.";return;}
      preferences=pendingPreferences;gReadableUiText=preferences.readable;
      const auto size=PlayerSettings::sizes[size_t(preferences.resolution)];host.displayMode(preferences.borderless,size.x,size.y);
      settingsStatus="Preferences saved. Close to resume your city.";
    }
  };
  auto settingsShortcut=[&]() {return visualizer::Rect{12,windowHeight-56,120,42};};
  auto guideAction=[&](int action) {
    if(action==2) {showOnboarding=false;return;}
    if(action==1) {settingsHelp=true;settingsToggle();return;}
    if(action!=0) return;
    switch(onboardingStep) {
      case city_guide::Road:
      case city_guide::Highway:activatePaletteTool(PaletteTool::Road);break;
      case city_guide::Zones:activatePaletteTool(PaletteTool::Zone);selectedZone=ZoneType::Residential;break;
      case city_guide::Power:case city_guide::PowerRepair:
        activatePaletteTool(PaletteTool::Service);selectedService=ServiceType::Power;selectedPowerSource=PowerSourceType::Generic;break;
      case city_guide::Water:activatePaletteTool(PaletteTool::Service);selectedService=ServiceType::Water;surfaceWaterTool=false;break;
      case city_guide::Sanitation:activatePaletteTool(PaletteTool::Service);selectedService=ServiceType::Sanitation;surfaceWaterTool=false;break;
      case city_guide::Pipes:case city_guide::WaterRepair:case city_guide::Drainage:
        activatePaletteTool(PaletteTool::Pipe);pipeKind=onboardingStep==city_guide::Drainage?2:3;pipeRemove=false;break;
      case city_guide::Waste:activatePaletteTool(PaletteTool::Service);selectedService=ServiceType::Garbage;break;
      case city_guide::Time:liveState.paused=false;sessionDirty=true;break;
      case city_guide::Save:saveSession();break;
      case city_guide::Complete:guideBudgetReviewed=false;break;
      default:showBudgetPanel=true;showTransportPanel=false;showRegionalPanel=false;toolDragging=false;break;
    }
  };
  auto setTourism=[&](bool enabled) {
    liveState.tourism.enabled=enabled;sessionDirty=true;
    notify(enabled ? "TOURISM ON - ARRIVALS REQUIRE REACHABLE PARKS" :
      "TOURISM OFF - STAYS DEPART NEXT TICK",true);
  };
  auto setHotelOpen=[&](uint32_t id,bool open) {
    if (!HotelTool::setOpen(store,id,open)) throw std::runtime_error("Select a hotel");
    sessionDirty=true;
    notify(open ? "HOTEL OPEN - BEDS AVAILABLE NEXT TICK" :
      "HOTEL CLOSED - GUESTS DEPART NEXT TICK; JOBS/UPKEEP CONTINUE",true);
  };
  auto portCivicSites=[&]() {
    std::vector<Coord> sites;
    for (const auto& f:facilities) sites.push_back(f.position);
    return sites;
  };
  auto planTerminalAt=[&](Coord tile) {
    return TerminalTool::plan(map,roads,liveState.regionalConnections,tile,terminalKind(),
      liveState.nextRegionalConnectionId,portCivicSites(),funds);
  };
  auto selectPortAction=[&]() {
    const int next=portToolActive && portAction<5 ? (portAction+1)%5 : 0;
    activatePaletteTool(PaletteTool::Port); portAction=next;
    notify(std::string("PORT ")+portActions[portAction]+" - V CYCLES, ESC CANCELS",true);
  };
  auto toolUnlockThreshold = [&]() -> uint32_t {
    if (roadToolActive) return selectedRoadClass != RoadClass::Local ? catalog::arterials : 0;
    if (zoneToolActive) return catalog::zone(selectedZone);
    if (serviceToolActive) return catalog::service(selectedService, selectedPowerSource, treatmentMode());
    if (districtToolActive) return catalog::districts;
    if (portToolActive) return portAction == 5 ? catalog::airports : portAction == 6 ? catalog::hotels :
      (portAction == 0 || portAction == 1) ? catalog::terminals : 0;
    return 0;
  };
  auto rejectLocked = [&](uint32_t threshold) {
    const auto reason = catalog::lockedReason(liveState.milestones, threshold);
    if (reason.empty()) return false;
    notify(reason, false);
    return true;
  };
  auto applyPort=[&](Coord tile,int capacity=-1) {
    if (!map.isValid(tile)) {notify("TERMINAL OUTSIDE MAP",false);return;}
    std::string error, message;
    if (portAction==8) {
      const auto plan=MonumentTool::plan(map,roads,store,facilities,selectedMonument,tile,funds);
      if(!plan.valid) {notify(plan.error,false);return;}
      if(!MonumentTool::build(map,roads,store,facilities,plan,funds)) {notify("MONUMENT SITE CHANGED",false);return;}
      message=std::string(monuments::spec(selectedMonument)->name)+" BUILT $"+std::to_string(plan.cost);
    } else if (portAction==7) {
      liveState.uniqueProgress.observeCurrent(funds, population.getTotalPopulation(),
        static_cast<uint32_t>(population.getTotalPopulation() * std::clamp(liveState.laggedEducationCoverage, 0.f, 1.f)));
      const auto plan=UniqueBuildingTool::plan(map,roads,store,facilities,liveState.uniqueProgress,selectedUnique,tile,funds);
      if (!plan.valid) {notify(plan.error,false);return;}
      if (!UniqueBuildingTool::build(map,roads,store,facilities,liveState.uniqueProgress,plan,funds)) {
        notify("UNIQUE SITE CHANGED",false);return;
      }
      message=std::string(uniques::spec(selectedUnique)->name)+" BUILT $"+std::to_string(plan.cost);
    } else if (portAction==6) {
      const auto* existing=store.getBuilding(map.getTile(tile).buildingId);
      if (existing && existing->hotelBeds) {
        setHotelOpen(existing->id,!existing->hotelOpen);
        return;
      }
      if (rejectLocked(catalog::hotels)) return;
      const auto plan=HotelTool::plan(map,roads,facilities,tile,funds);
      if (!plan.valid) {notify(plan.error,false);return;}
      if (!HotelTool::build(map,roads,store,facilities,plan,funds)) {notify("HOTEL SITE CHANGED",false);return;}
      liveState.tourism.enabled=true;
      message="HOTEL BUILT $" + std::to_string(plan.cost) + " - 32 BEDS / 12 JOBS; TOURISM ON";
    } else if (terminalPlacement()) {
      if (rejectLocked(toolUnlockThreshold())) return;
      const auto plan=planTerminalAt(tile);
      if (!plan.valid) {notify(plan.error,false);return;}
      if (!TerminalTool::build(map,roads,liveState.regionalConnections,plan.connection,
            plan.destination,portCivicSites(),funds,&error)) {notify(error,false);return;}
      liveState.nextRegionalConnectionId=static_cast<uint64_t>(plan.connection.id)+1;
      if (portAction==0) liveState.regionalLogisticsEnabled=true;
      message=std::string(portAction==0 ? "CARGO PORT" : portAction==5 ? "AIRPORT" : "PASSENGER TERMINAL") +
        " BUILT $" + std::to_string(plan.cost) + (portAction==0 ? " - FINITE LOGISTICS ON; ROAD 100/TICK" :
          portAction==5 ? " - $30/TICK; VISITORS REQUIRE TOURISM ON AND PARK ACCESS" :
          " - $10/TICK; VISITORS REQUIRE TOURISM ON AND PARK ACCESS");
    } else {
      const auto id=map.getTile(tile).regionalConnectionId;
      const auto found=std::find_if(liveState.regionalConnections.begin(),liveState.regionalConnections.end(),
        [&](const auto& c){return c.id==id && c.constructed &&
          regional::terminalSpec(c.kind)!=nullptr;});
      if (!id || found==liveState.regionalConnections.end()) {notify("SELECT A CONSTRUCTED TERMINAL",false);return;}
      if (portAction==2) {
        const auto cost=regional::terminalSpec(found->kind)->demolitionCost;
        if (!TerminalTool::remove(map,liveState.regionalConnections,id,found->kind,funds,&error)) {notify(error,false);return;}
        message="TERMINAL REMOVED $"+std::to_string(cost)+" - CARGO RULES UNCHANGED";
      } else if (portAction==3) {
        found->enabled=!found->enabled;
        message=found->enabled ? "TERMINAL ENABLED - UPKEEP RESUMED" : "TERMINAL DISABLED - NO UPKEEP OR FLOW";
      } else {
        const bool cargo=found->kind==regional::Kind::CargoPort;
        auto& value=cargo ? found->goodsPerTick : found->passengersPerTick;
        const auto* spec=regional::terminalSpec(found->kind);
        const uint32_t high=cargo ? spec->goods : spec->passengers, low=high/4;
        if (capacity<-1 || capacity>static_cast<int>(high)) {notify("CAPACITY OUTSIDE DESIGN LIMIT",false);return;}
        value=capacity>=0 ? static_cast<uint32_t>(capacity) : (value<low ? low : (value<high ? std::min(high,value*2) : low));
        message="TERMINAL CAPACITY "+std::to_string(value)+(cargo ? " GOODS/TICK" : " PASSENGERS/TICK");
      }
    }
    // Rebuild autonomous candidates after reserving/releasing sites. Removal
    // must make the released land eligible again, not retain a stale cache.
    liveState.construction.zoningCandidates={};
    liveState.construction.zoningCandidatesExtent=0;
    sessionDirty=true;
    refreshLiveDerivedState(map,roads,store,population,facilities,liveState,
      1003u+liveState.tick*31u,false,true);
    refreshRouteHeat(store,population,roads,liveState,1003u+liveState.tick*31u);
    notify(message,true);
  };
  auto applyService = [&](Coord tile) {
    if (rejectLocked(toolUnlockThreshold())) return;
    servicePlan =
        ServiceTool::plan(map, roads, facilities, selectedService, tile, funds, serviceOptions());
    const int64_t cost = servicePlan.cost;
    if (ServiceTool::build(map, roads, facilities, servicePlan, funds)) {
      sessionDirty = true;
      refreshLiveDerivedState(map, roads, store, population, facilities,
                              liveState, 1001u + (liveState.tick * 31u),
                              /*reallocPopulation=*/false,
                              /*runTraffic=*/false);
      const std::string built = selectedService == ServiceType::Power
        ? powerFacilityName(servicePlan.facility.powerSource)
        : (selectedService == ServiceType::Health ? (clinicTool ? "Clinic" : "Hospital") : ServiceSystem::serviceTypeToString(selectedService, surfaceMode(), treatmentMode(), clinicTool));
      notify(built + " BUILT $" + std::to_string(cost), true);
    } else {
      notify(servicePlan.error.empty() ? "SERVICE BUILD FAILED"
                                       : servicePlan.error,
             false);
    }
    servicePlan =
        ServiceTool::plan(map, roads, facilities, selectedService, tile, funds, serviceOptions());
  };
  auto applyPlacement = [&](Coord tile) {
    // Existing districts may still be inspected or removed in legacy cities.
    const bool existingDistrict = districtToolActive &&
      ((toolDragStart == tile && DistrictTool::districtAt(districts, tile) != 0) ||
       DistrictTool::plan(map, districts, toolDragStart, tile, selectedArchetype).removeId != 0);
    if (!existingDistrict && rejectLocked(toolUnlockThreshold())) return;
    if(pipeToolActive) {
      if(pipePlan.tiles.empty()) pipePlan=PipeTool::plan(map,glm::vec2(toolDragStart)+glm::vec2{.5f,.5f},glm::vec2(tile)+glm::vec2{.5f,.5f},pipeKind,pipeSnap,pipeRemove,funds);
      const auto cost=pipePlan.cost;
      if(PipeTool::apply(map,pipePlan,funds)) {
        sessionDirty=true;
        refreshLiveDerivedState(map,roads,store,population,facilities,liveState,1003u+liveState.tick*31u,false,false);
        notify(std::string(pipeKind==5?(pipeRemove?"WATER BOOSTER REMOVED $":"WATER BOOSTER BUILT $"):pipeKind==4?(pipeRemove?"SEWER LIFT REMOVED $":"SEWER LIFT BUILT $"):(pipeRemove?"PIPES REMOVED $":"PIPES LAID $"))+std::to_string(cost),true);
      } else notify(pipePlan.error.empty()?"PIPE ROUTE CHANGED":pipePlan.error,false);
      pipePlan={};
    } else if (roadToolActive) {
      if(roadLayout==0)
        roadPlan = RoadTool::plan(map, roads, toolDragStart, tile, funds,
                                  selectedRoadClass, &facilities);
      const int64_t cost = roadPlan.cost;
      if (RoadTool::build(map, roads, roadPlan, funds, &facilities)) {
        sessionDirty = true;
        refreshLiveDerivedState(map, roads, store, population, facilities,
                                liveState, 1003u + (liveState.tick * 31u),
                                /*reallocPopulation=*/false,
                                /*runTraffic=*/false);
        refreshRouteHeat(store, population, roads, liveState,
                         1003u + (liveState.tick * 31u));
        notify("ROAD BUILT $" + std::to_string(cost), true);
      } else {
        notify(roadPlan.error.empty() ? "ROAD BUILD FAILED" : roadPlan.error,
               false);
      }
    } else if (zoneToolActive) {
      zonePlan = ZoneTool::plan(map, toolDragStart, tile, selectedZone, funds, &facilities);
      const int64_t cost = zonePlan.cost;
      if (ZoneTool::apply(map, zonePlan, funds, &facilities)) {
        sessionDirty = true;
        refreshLiveDerivedState(map, roads, store, population, facilities,
                                liveState, 1003u + liveState.tick * 31u,
                                /*reallocPopulation=*/false, /*runTraffic=*/false);
        notify("ZONE APPLIED $" + std::to_string(cost), true);
      } else {
        notify(zonePlan.error.empty() ? "ZONING FAILED" : zonePlan.error,
               false);
      }
    } else if (bulldozeToolActive) {
      bulldozePlan = BulldozeTool::plan(map, roads, facilities, toolDragStart,
                                        tile, funds,roadElevation);
      const int64_t cost = bulldozePlan.cost;
      if (BulldozeTool::apply(map, roads, store, facilities, bulldozePlan,
                              funds)) {
        sessionDirty = true;
        refreshLiveDerivedState(map, roads, store, population, facilities,
                                liveState, 2005u + (liveState.tick * 31u),
                                /*reallocPopulation=*/true,
                                /*runTraffic=*/true);
        refreshRouteHeat(store, population, roads, liveState,
                         2005u + (liveState.tick * 31u));
        notify("DEMOLISHED $" + std::to_string(cost), true);
      } else {
        notify(bulldozePlan.error.empty() ? "DEMOLITION FAILED"
                                          : bulldozePlan.error,
               false);
      }
    } else if (districtToolActive) {
      const bool singleTile =
          toolDragStart.x == tile.x && toolDragStart.y == tile.y;
      const DistrictId underCursor = DistrictTool::districtAt(districts, tile);
      if (singleTile && underCursor != 0) {
        selectedDistrictId = underCursor;
        notify("DISTRICT SELECTED", true);
      } else {
        districtPlan = DistrictTool::plan(map, districts, toolDragStart, tile,
                                          selectedArchetype);
        if (DistrictTool::apply(districts, map, districtPlan)) {
          sessionDirty = true;
          if (districtPlan.removeId != 0) {
            if (selectedDistrictId == districtPlan.removeId) {
              selectedDistrictId = 0;
            }
            notify("DISTRICT REMOVED", true);
          } else {
            if (!threeDimensionalView && !districts.getDistricts().empty()) {
              selectedDistrictId = districts.getDistricts().back().id;
            }
            notify(std::string("DISTRICT ") +
                       DistrictSystem::archetypeToString(selectedArchetype),
                   true);
          }
        } else {
          notify(districtPlan.error.empty() ? "DISTRICT FAILED"
                                            : districtPlan.error,
                 false);
        }
      }
    }
  };
  auto setBudgetPolicy = [&](const BudgetPolicy& policy) {
    if (policy.taxPercent == liveState.budgetPolicy.taxPercent && policy.servicePercent == liveState.budgetPolicy.servicePercent) return;
    const bool fundingChanged = policy.servicePercent != liveState.budgetPolicy.servicePercent;
    liveState.budgetPolicy = policy;
    if (fundingChanged)
      refreshLiveDerivedState(map, roads, store, population, facilities, liveState,
                              1003u + liveState.tick * 31u, false, false);
    else {
      liveState.economy = EconomySystem::calculateEconomy(
        store, population, policy.rates(), &map, TradeRates{}, 1.f, {}, EconomyValuation::playable());
      if (liveState.regionalLogisticsEnabled)
        regional::applyFulfilledTrade(liveState.economy,liveState.trafficSummary.freight);
    }
    sessionDirty = true;
  };
  auto viewCityAlert = [&](size_t index) {
    if (index >= 5) throw std::runtime_error("Alert index must be 0 to 4");
    showTransportPanel=false;
    budgetAlerts = false; budgetTrends = false;
    toolDragging = false; cameraPanning = cameraOrbiting = false;
    activatePaletteTool(PaletteTool::None);
    if (index == 4) { showBudgetPanel = true; budgetServices = false; budgetBonds = false; }
    else {
      showBudgetPanel = false;
      overlayMode = index == 2 ? OverlayMode::Demand : OverlayMode::ServiceCoverage;
      std::vector<EntityId> ids;
      for (const auto& item:store.getBuildings()) ids.push_back(item.first);
      std::sort(ids.begin(),ids.end());
      const Building* target=nullptr; int best=-1;
      for (const auto id:ids) {
        const auto* b=store.getBuilding(id); const auto& tile=map.getTile(b->position);
        int score=-1;
        if (index==0 && !tile.connectedToPower) score=1;
        if (index==1 && !tile.connectedToWater) score=1;
        if (index==2 && b->type!=BuildingType::Residential) score=std::max(0,b->capacity-b->occupancy);
        if (index==3) {
          const auto mask=BuildingDiagnostics::serviceMask(roads,liveState.serviceCache,b->position);
          score=4; for (int bit=0;bit<4;++bit) if (mask&(1u<<bit)) --score;
        }
        if (score>best) {best=score;target=b;}
      }
      pinnedInspector=target ? target->position : Coord{-1,-1};
      if (target) {threeDimensionalView=false;viewX=std::max(0,target->position.x-5);viewY=std::max(0,target->position.y-8);}
    }
  };
  auto budgetPreview = [&]() {
    const auto serviceCosts = liveState.budgetPolicy.serviceCost(facilities) + TransitSystem::operatingCost(liveState.transitRoutes) + regional::regionalOperatingCost(liveState.regionalConnections);
    return TreasurySystem::breakdown(liveState.economy, 0.01, serviceCosts);
  };
  auto routePeak = [&](size_t index) -> std::pair<float,Coord> {
    if (liveState.transitRoutes.empty()) return {0.f,{0,0}};
    index=std::min(index,liveState.transitRoutes.size()-1);
    const auto& route=liveState.transitRoutes[index];
    Coord target=route.stops.empty() ? Coord{0,0} : route.stops.front();
    float peak=0;
    const auto entry=std::find_if(liveState.transitCache.entries.begin(),liveState.transitCache.entries.end(),
      [&](const auto& e){return e.routeId==route.id;});
    if (entry!=liveState.transitCache.entries.end()) for (const auto& edge:roads.getAllEdgeTraffic()) {
      if (entry->distanceField.count(edge.from) && entry->distanceField.count(edge.to) && edge.congestion>peak) {
        peak=edge.congestion; target=roadTile(edge.from);
      }
    }
    return {peak,target};
  };
  auto setTransitVehicles = [&](TransitRouteId id,int vehicles) {
    if (vehicles<0 || vehicles>20) throw std::runtime_error("Bus fleet must be 0 to 20 vehicles");
    const auto found=std::find_if(liveState.transitRoutes.begin(),liveState.transitRoutes.end(),[&](const auto& r){return r.id==id;});
    if (found==liveState.transitRoutes.end() || found->mode!=TransitMode::Bus)
      throw std::runtime_error("Choose an existing bus route");
    if (static_cast<int64_t>(vehicles)*found->capacityPerVehicle>INT_MAX) throw std::runtime_error("Fleet capacity exceeds supported range");
    found->vehicleCount=vehicles;
    projectTreasuryHud(liveState,facilities);
    sessionDirty=true;
  };
  auto transportAction = [&](int action) {
    if (action==0) {showTransportPanel=false;return;}
    if (liveState.transitRoutes.empty()) return;
    selectedTransitRoute=std::min(selectedTransitRoute,liveState.transitRoutes.size()-1);
    if (action==1) selectedTransitRoute=(selectedTransitRoute+liveState.transitRoutes.size()-1)%liveState.transitRoutes.size();
    if (action==2) selectedTransitRoute=(selectedTransitRoute+1)%liveState.transitRoutes.size();
    const auto& route=liveState.transitRoutes[selectedTransitRoute];
    if ((action==3 || action==4) && route.mode==TransitMode::Bus) {
      const int vehicles=static_cast<int>(std::clamp(static_cast<int64_t>(route.vehicleCount)+(action==3?-1:1),int64_t{0},int64_t{20}));
      if (static_cast<int64_t>(vehicles)*route.capacityPerVehicle<=INT_MAX) setTransitVehicles(route.id,vehicles);
    }
    if ((action==5 || action==6) && !route.stops.empty()) {
      const Coord target=action==6 ? routePeak(selectedTransitRoute).second : route.stops.front();
      showTransportPanel=false; showBudgetPanel=false;
      overlayMode=action==6 ? OverlayMode::TrafficCongestion : OverlayMode::Transit;
      threeDimensionalView=false; viewX=std::max(0,target.x-5); viewY=std::max(0,target.y-8);
      activatePaletteTool(PaletteTool::None);
    }
  };
  auto garbageCollected = [&]() {
    return liveState.waste.generated > 0 ? liveState.waste.collectionRate : -1.f;
  };
  auto bondView = [&]() {
    BudgetBondView view;
    view.open = budgetBonds;
    view.principalChoice = bondPrincipalChoice;
    view.termChoice = bondTermChoice;
    view.unlocked = liveState.milestones.unlocks(catalog::bonds);
    view.bond = liveState.bond;
    view.funds = funds;
    view.nextDue = TreasurySystem::bondDue(liveState.bond);
    return view;
  };
  auto afterBondCash = [&]() {
    liveState.uniqueProgress.observeCurrent(funds,population.getTotalPopulation(),
      static_cast<uint32_t>(population.getTotalPopulation()*std::clamp(liveState.laggedEducationCoverage,0.f,1.f)));
    liveState.lowFunds = funds > 0 && funds < 5000;
    liveState.bankrupt = funds == 0 && liveState.treasuryDebt > 0;
    sessionDirty = true;
  };
  auto issueBond = [&](int64_t principal, uint32_t term) {
    const auto reason = catalog::lockedReason(liveState.milestones, catalog::bonds);
    if (!reason.empty()) throw std::runtime_error(reason);
    if (liveState.bond.active()) throw std::runtime_error("A bond is already open");
    if (!TreasurySystem::issueBond(liveState.bond, funds, principal, term))
      throw std::runtime_error("Bond principal must be 10000, 50000 or 200000 and term 100, 200 or 400 ticks");
    afterBondCash();
    notify("BOND ISSUED $" + std::to_string(principal) + " OVER " + std::to_string(term) + " TICKS", true);
  };
  auto payOffBond = [&]() {
    if (!liveState.bond.active()) throw std::runtime_error("No open bond");
    const int64_t remaining = TreasurySystem::bondRemaining(liveState.bond);
    if (!TreasurySystem::payOffBond(liveState.bond, funds))
      throw std::runtime_error("Paying off the bond needs $" + std::to_string(remaining) + " cash");
    afterBondCash();
    notify("BOND PAID OFF $" + std::to_string(remaining), true);
  };
  auto bondJson = [](const BondPayment& b) -> Json {
    return {{"installment", b.installment}, {"interest", b.interest}, {"paid", b.paid},
      {"missed", b.missed}, {"remaining_before", b.remainingBefore}, {"remaining_after", b.remainingAfter}};
  };
  auto departmentStatus = [&]() -> Json {
    Json result = Json::object();
    const char* names[] = {"fire", "police", "sanitation"};
    for (size_t i=0;i<3;++i) {
      const auto& d = liveState.serviceSummary.departments[i];
      result[names[i]] = {{"capacity",d.capacity},{"demand",d.demand},{"reachable",d.reachable},
        {"served",d.served},{"unserved",d.unserved}};
    }
    return result;
  };
  auto budgetStatus = [&]() -> Json {
    const auto preview = budgetPreview();
    const auto& ledger = liveState.treasuryLedger;
    Json milestoneCatalog = Json::array();
    for (auto threshold : PopulationMilestones::thresholds)
      milestoneCatalog.push_back({{"residents", threshold},
        {"unlocked", liveState.milestones.unlocks(threshold)},
        {"catalog", catalog::unlockedSummary(threshold)}});
    const Json constructionPrices = {
      {"local_segment", RoadTool::kCostPerSegment}, {"arterial_segment", RoadTool::kArterialCostPerSegment},
      {"arterial_upgrade", RoadTool::kUpgradeCostPerSegment},
      {"rci_tile", ZoneTool::kCostPerTile}, {"park_tile", ZoneTool::costPerTile(ZoneType::Park)},
      {"office_tile", ZoneTool::costPerTile(ZoneType::Office)},
      {"cemetery", catalog::cemeteryCost}, {"recycling", catalog::recyclingCost},
      {"gas", catalog::gasCost}, {"solar", catalog::solarCost},
      {"substation", catalog::substationCost}, {"hydro", catalog::hydroCost},
      {"treatment", catalog::treatmentCost}, {"crematorium", catalog::crematoriumCost},
      {"incinerator", catalog::incineratorCost}, {"hotel", HotelTool::kConstructionCost},
      {"cargo_port", catalog::cargoPortCost}, {"passenger_terminal", catalog::passengerTerminalCost},
      {"nuclear", catalog::nuclearCost}, {"airport", catalog::airportCost}};
    Json uniqueCatalog=Json::array();
    for (const auto& item:uniques::catalog) uniqueCatalog.push_back({
      {"id",item.id},{"key",item.key},{"name",item.name},{"requirement",item.requirement},
      {"progress",liveState.uniqueProgress.values[item.id-1]},{"threshold",item.threshold},
      {"unlocked",liveState.uniqueProgress.unlocked(item.id)},{"built",uniques::built(store,item.id)},
      {"cost",item.cost},{"upkeep",item.upkeep},{"radius",item.radius},{"land_value_bonus",item.landValue}});
    Json monumentItems=Json::array();
    for(const auto& item:monuments::catalog) {
      Json requirements=Json::array();
      for(auto required:item.prerequisites) requirements.push_back({{"key",uniques::spec(required)->key},{"built",uniques::built(store,required)}});
      monumentItems.push_back({{"id",item.id},{"key",item.key},{"name",item.name},{"requirements",requirements},
        {"unlocked",monuments::eligible(store,item.id)},{"built",monuments::built(store,item.id)},
        {"active",monuments::active(store,roads,item.id)},{"cost",item.cost},{"upkeep",item.upkeep},{"effect",item.effect}});
    }
    return {{"monuments",monumentItems},{"unique_buildings",uniqueCatalog},{"department_capacity", departmentStatus()}, {"construction_prices", constructionPrices}, {"catalog_milestones", milestoneCatalog}, {"tax_percent", liveState.budgetPolicy.taxPercent},
      {"transit_cost",TransitSystem::operatingCost(liveState.transitRoutes)},
      {"transit_report",transitReportJson(liveState.transitReport)},
      {"history", cityHistoryJson(liveState.history)},
      {"population_milestone", liveState.milestones.highestReached},
      {"next_population_milestone", liveState.milestones.nextThreshold()},
      {"milestone_unlocks", catalog::unlockedSummary(liveState.milestones.highestReached)},
      {"alerts", cityAlertsJson(liveState.alerts)},
      {"tax_attraction", liveState.budgetPolicy.taxAttraction()},
      {"service_percent", liveState.budgetPolicy.servicePercent},
      {"service_costs", liveState.budgetPolicy.serviceCosts(facilities)},
      {"service_coverage", BudgetPolicy::coverage(liveState.serviceSummary, garbageCollected())},
      {"bond", {{"active", liveState.bond.active()}, {"principal", liveState.bond.principal},
        {"term", liveState.bond.term}, {"ticks_elapsed", liveState.bond.ticksElapsed},
        {"remaining", TreasurySystem::bondRemaining(liveState.bond)},
        {"interest_remainder", liveState.bond.interestRemainder}}},
      {"preview", {{"revenue", preview.revenue}, {"expenses", preview.expenses},
                   {"export_volume", preview.exportVolume}, {"export_unit_price", preview.exportUnitPrice},
                   {"bond", bondJson(TreasurySystem::bondDue(liveState.bond))},
                   {"total_revenue", preview.totalRevenue}, {"total_expenses", preview.totalExpenses}}},
      {"last_tick", {{"valid", ledger.valid}, {"tick", ledger.tick},
        {"export_volume", ledger.breakdown.exportVolume}, {"export_unit_price", ledger.breakdown.exportUnitPrice},
        {"tourism_fees",ledger.breakdown.tourismFees},{"tourism_services",ledger.breakdown.tourismServices},
        {"revenue", ledger.breakdown.revenue}, {"expenses", ledger.breakdown.expenses},
        {"total_revenue", ledger.flow.revenue}, {"total_expenses", ledger.flow.expenses},
        {"funds_before", ledger.fundsBefore}, {"funds_after", ledger.fundsAfter},
        {"debt_before", ledger.debtBefore}, {"debt_after", ledger.flow.outstandingDebt},
        {"borrowed", ledger.flow.debtIssued}, {"repaid", ledger.flow.debtRepaid},
        {"interest", ledger.flow.interestCharged}, {"net", ledger.flow.net},
        {"bond", bondJson(ledger.bond)}}}};
  };
  auto activateBudgetAction = [&](int action) {
    const auto bonds = bondView();
    if (!budgetControlEnabled(action,liveState.budgetPolicy,budgetServices,budgetTrends,budgetAlerts,&bonds)) return;
          if (action == 0) showBudgetPanel = false;
          if (action == 12) { budgetServices = false; budgetTrends = false; budgetAlerts = false; budgetBonds = false; }
          if (action == 13) { budgetServices = true; budgetTrends = false; budgetAlerts = false; budgetBonds = false; }
          if (action == 36) { budgetTrends = true; budgetAlerts = false; budgetBonds = false; }
          if (action == 37) { budgetAlerts = true; budgetTrends = false; budgetBonds = false; }
          if (action == 45) { budgetBonds = true; budgetServices = false; budgetTrends = false; budgetAlerts = false; }
          if (action >= 46 && action < 49) bondPrincipalChoice = action - 46;
          if (action >= 49 && action < 52) bondTermChoice = action - 49;
          if (action == 52) issueBond(TreasurySystem::kBondPrincipals[static_cast<size_t>(bondPrincipalChoice)],
                                      TreasurySystem::kBondTerms[static_cast<size_t>(bondTermChoice)]);
          if (action == 53) payOffBond();
          if (action >= 38 && action < 43) viewCityAlert(static_cast<size_t>(action - 38));
          if (action == 1) {
            auto policy = liveState.budgetPolicy;
            if (budgetServices) policy.servicePercent = BudgetPolicy{}.servicePercent;
            else policy.taxPercent = BudgetPolicy{}.taxPercent;
            setBudgetPolicy(policy);
          }
          if (action == 43 || action == 44) {
            auto policy = liveState.budgetPolicy;
            policy.servicePercent[11] = std::clamp(policy.servicePercent[11] + (action == 43 ? -25 : 25), 0, 100);
            setBudgetPolicy(policy);
          }
          if (action >= 14 && action < 36) {
            auto policy = liveState.budgetPolicy;
            const size_t index = static_cast<size_t>((action - 14) / 2);
            policy.servicePercent[index] = std::clamp(policy.servicePercent[index] + (action % 2 == 0 ? -25 : 25), 0, 100);
            setBudgetPolicy(policy);
          }
          if (action >= 2 && action < 12) {
            auto policy = liveState.budgetPolicy;
            const size_t index = static_cast<size_t>((action - 2) / 2);
            policy.taxPercent[index] = std::clamp(policy.taxPercent[index] + (action % 2 == 0 ? -1 : 1), 0, 20);
            setBudgetPolicy(policy);
          }
  };
  auto cycleBudgetFocus = [&](int direction) {
    int candidate=budgetFocus<0 ? (direction>0?-1:0) : budgetFocus;
    const auto bonds = bondView();
    for (int i=0;i<kBudgetControlCount;++i) {
      candidate=(candidate+direction+kBudgetControlCount)%kBudgetControlCount;
      if (budgetControlEnabled(candidate,liveState.budgetPolicy,budgetServices,budgetTrends,budgetAlerts,&bonds)) {budgetFocus=candidate;return;}
    }
  };
  auto cycleTransportFocus = [&](int direction) {
    int candidate=transportFocus<0 ? (direction>0?-1:0) : transportFocus;
    for (int i=0;i<7;++i) {
      candidate=(candidate+direction+7)%7;
      if (transportControlEnabled(candidate,liveState.transitRoutes,selectedTransitRoute)) {transportFocus=candidate;return;}
    }
  };
  bool running = true;
  bool suspended = false;
  auto state = [&]() {
    Json result = bridge->metadata(
        host, gpu, showQuitDialog ? "quit_dialog" : "gameplay", liveState.tick);
    Json regionalGateways=Json::array();
    for (const auto& u:liveState.trafficSummary.freight.gateways)
      regionalGateways.push_back({{"id",u.gateway.id},{"entrance",{u.gateway.position.x,u.gateway.position.y}},
        {"goods_per_tick",u.gateway.goodsPerTick},{"enabled",u.gateway.enabled},
        {"imports",u.importedGoods},{"exports",u.exportedGoods}});
    result.update(
        {{"population_change",
          {{"arrivals", liveState.populationChange.arrivals},
           {"departures", liveState.populationChange.departures},
           {"deaths", liveState.populationChange.deaths},
           {"net", liveState.populationChange.net},
           {"desirability", liveState.populationChange.desirability}}},
         {"budget", budgetStatus()},
         {"pipe_networks",map.pipeNetworksEnabled()},
         {"environment",map.environment()},
         {"funds", funds},
         {"paused", liveState.paused},
         {"disasters", {{"enabled", liveState.enableDisasters},
                         {"active_fires", liveState.disasters.fire.activeFires},
                         {"lost_fire", liveState.disasters.buildingsLostToFire},
                         {"fires_put_out", liveState.disasters.fire.extinguished},
                         {"lost_disaster", liveState.disasters.buildingsLostToDisaster},
                         {"earthquake", liveState.disasters.disaster.earthquakeOccurred},
                         {"flood", liveState.disasters.disaster.floodOccurred}}},
         {"dirty", sessionDirty},
         {"activity", [&]() {
           nlohmann::json sample=nlohmann::json::array();
           size_t cars=0,trucks=0,people=0;
           for(const auto& a:cityActivity.actors()) {
             const char* kind=a.kind==CityActivity::Kind::Car ? "car" : a.kind==CityActivity::Kind::Truck ? "truck" : "pedestrian";
             if(a.kind==CityActivity::Kind::Car) ++cars;
             else if(a.kind==CityActivity::Kind::Truck) ++trucks;else ++people;
             if(sample.size()<12) sample.push_back({{"kind",kind},{"x",a.x},{"z",a.z}});
           }
           return nlohmann::json{{"cars",cars},{"trucks",trucks},{"pedestrians",people},
                                  {"seconds",cityActivity.seconds()},{"sample",sample}};
         }()},
         {"population", population.getTotalPopulation()},
         {"buildings", store.getBuildingCount()},
         {"facilities", facilities.size()},
         {"park_tiles", liveState.economy.parkTiles},
         {"park_upkeep", liveState.economy.parkTiles * 2},
         {"districts", districts.getDistricts().size()},
         {"routes", liveState.transitRoutes.size()},
         {"debt", liveState.treasuryDebt},
         {"revenue", liveState.treasuryRevenue},
         {"expenses", liveState.treasuryExpenses},
         {"autonomous_growth", liveState.autonomousGrowth},
         {"overlay", static_cast<int>(overlayMode)},
         {"projection", threeDimensionalView ? (perspectiveView ? "perspective" : "3d") : "top_down"},
         {"tile_pixels", tilePixels},
         {"camera",
          {{"view_x", viewX},
           {"view_y", viewY},
           {"offset_x", cameraOffsetX},
           {"offset_y", cameraOffsetY}, {"yaw", cameraYaw}, {"pitch", cameraPitch}}},
         {"tools",
          {{"road", roadToolActive},
           {"road_class",
            roadClassToken(selectedRoadClass)},
           {"pipe",pipeToolActive},{"pipe_kind",pipeKind},{"pipe_snap",pipeSnap},{"pipe_remove",pipeRemove},
           {"zone", zoneToolActive},
           {"bulldoze", bulldozeToolActive},
           {"service", serviceToolActive},
           {"district", districtToolActive},
           {"port",portToolActive && portAction!=6},{"port_action",portAction},
           {"hotel",portToolActive && portAction==6},
           {"unique",portToolActive && portAction==7},{"unique_kind",selectedUnique},
           {"monument",portToolActive && portAction==8},{"monument_kind",selectedMonument},
           {"road_layout",roadLayouts[roadLayout]},{"road_snap",roadSnap},{"road_elevation",roadElevation},
           {"road_click_stage",roadClickStage},{"road_alignment_count",roads.alignments().size()},
           {"dragging", toolDragging},
           {"zone_type", static_cast<int>(selectedZone)},
           {"service_type", static_cast<int>(selectedService)},
           {"power_source", ServiceSystem::powerSourceTypeToString(selectedPowerSource)},
           {"surface_water", surfaceMode()},{"sewage_treatment", treatmentMode()}, {"clinic", selectedService == ServiceType::Health && clinicTool},
           {"archetype", static_cast<int>(selectedArchetype)}}},
         {"preview",
          {{"pipe",{{"valid",pipePlan.valid},{"cost",pipePlan.cost},{"changed",pipePlan.changed},{"error",pipePlan.error}}},
           {"road_error", roadPlan.error},
           {"zone_error", zonePlan.error},
           {"bulldoze_error", bulldozePlan.error},
           {"service_error", servicePlan.error},
           {"district_error", districtPlan.error},
           {"road",
            {{"valid", roadPlan.valid},
             {"cost", roadPlan.cost},
             {"new_segments", roadPlan.newSegments},
             {"upgraded_segments", roadPlan.upgradedSegments},
             {"road_class", roadClassToken(roadPlan.roadClass)},{"elevation",roadPlan.alignment.elevation},
             {"tiles", roadPlan.tiles.size()}}},
           {"zone",
            {{"valid", zonePlan.valid},
             {"cost", zonePlan.cost},
             {"tiles", zonePlan.tiles.size()}}},
           {"bulldoze",
            {{"valid", bulldozePlan.valid},
             {"cost", bulldozePlan.cost},
             {"tiles", bulldozePlan.tiles.size()}}},
           {"service",
            {{"valid", servicePlan.valid},
             {"cost", servicePlan.cost},
             {"has_site", servicePlan.hasSite},
             {"x", servicePlan.facility.position.x},
             {"y", servicePlan.facility.position.y}}},
           {"district",
            {{"valid", districtPlan.valid},
             {"tiles", districtPlan.tiles.size()}}}}},
         {"metrics",
          {{"illness_rate", liveState.illnessRate},
           {"crime_rate", liveState.crimeRate},
           {"economic_health", liveState.economy.economicHealth},
           {"average_land_value", liveState.economy.averageLandValue},
           {"commuting_population",
            liveState.trafficSummary.commutingPopulation},
           {"average_commute_time",
            liveState.trafficSummary.averageCommuteTime},
           {"average_congestion",
            liveState.trafficSummary.averageEdgeCongestion},
           {"fire_coverage", liveState.serviceSummary.fireCoverage},
           {"police_coverage", liveState.serviceSummary.policeCoverage},
           {"health_coverage", liveState.serviceSummary.healthCoverage},
           {"education_coverage", liveState.serviceSummary.educationCoverage},
           {"school_seats", liveState.serviceSummary.schoolSeats},
           {"school_demand", liveState.serviceSummary.schoolDemand},
           {"school_seats_used", liveState.serviceSummary.schoolSeatsUsed},
           {"effective_education_coverage", liveState.serviceSummary.effectiveEducationCoverage},
           {"hospital_beds", liveState.serviceSummary.hospitalBeds},
           {"patient_demand", liveState.serviceSummary.patientDemand},
           {"hospital_beds_used", liveState.serviceSummary.hospitalBedsUsed},
           {"hospital_capacity_factor", liveState.serviceSummary.hospitalCapacityFactor},
           {"clinic_visit_capacity",liveState.serviceSummary.clinicVisitCapacity},
           {"clinic_visits_used",liveState.serviceSummary.clinicVisitsUsed},
           {"outpatient_demand",liveState.serviceSummary.outpatientDemand},
           {"critical_patient_demand",liveState.serviceSummary.criticalPatientDemand},
           {"power_coverage", liveState.serviceSummary.powerCoverage},
           {"water_coverage", liveState.serviceSummary.waterCoverage},
           {"sanitation_coverage", liveState.serviceSummary.sanitationCoverage},
           {"department_capacity", departmentStatus()},
           {"garbage_coverage", BudgetPolicy::coverage(liveState.serviceSummary, garbageCollected())[7]},
           {"garbage_reach", liveState.serviceSummary.garbageCoverage},
           {"incinerator_coverage", liveState.serviceSummary.incineratorCoverage},
           {"waste_incinerated", liveState.waste.incinerated},
           {"landfill_remaining", liveState.waste.landfillRemaining},
           {"landfill_fill_rate", liveState.waste.landfillFillRate},
           {"waste_stored_incinerated", liveState.waste.storedIncinerated},
           {"waste_power_mw", liveState.waste.powerGenerationMW},
           {"recycling_coverage", liveState.serviceSummary.recyclingCoverage},
           {"cemetery_coverage", liveState.serviceSummary.cemeteryCoverage},
           {"crematorium_coverage",
            liveState.serviceSummary.crematoriumCoverage},
           {"power_demand_mw", liveState.serviceSummary.powerDemandMW},
           {"power_supply_mw", liveState.serviceSummary.powerGenerationMW},
           {"power_supply_ratio", liveState.serviceSummary.powerSupplyRatio},
           {"water_demand", liveState.serviceSummary.waterDemand},
           {"water_supply", liveState.serviceSummary.waterSupply},
           {"water_supply_ratio", liveState.serviceSummary.waterSupplyRatio},
           {"deathcare_backlog", liveState.deathcareState.awaitingDisposition},
           {"regional_gateways",regionalGateways},
           {"regional_logistics_enabled",liveState.regionalLogisticsEnabled},
           {"port_operating_cost",regional::portOperatingCost(liveState.regionalConnections)},
           {"airport_operating_cost",regional::regionalOperatingCost(liveState.regionalConnections)-regional::portOperatingCost(liveState.regionalConnections)},
           {"regional_operating_cost",regional::regionalOperatingCost(liveState.regionalConnections)},
           {"tourism_enabled",liveState.tourism.enabled},
           {"tourism_tick",liveState.tourism.report.tick},
           {"visitor_day_arrivals",liveState.tourism.report.dayArrivals},
           {"visitor_overnight_arrivals",liveState.tourism.report.overnightArrivals},
           {"visitors_staying",liveState.tourism.report.staying},
           {"visitor_pending_departures",liveState.tourism.state.pendingEarlyDepartures},
           {"visitor_road_trips",liveState.tourism.travel.road},
           {"visitor_transit_trips",liveState.tourism.travel.transit},
           {"visitor_walking_trips",liveState.tourism.travel.walking},
           {"visitor_unrouted_trips",liveState.tourism.travel.unrouted},
           {"tourism_fees",liveState.tourism.accounting.fees()},
           {"tourism_services",liveState.tourism.accounting.services},
           {"goods_availability",liveState.economy.goodsAvailability},
           {"freight_trucks", liveState.trafficSummary.freight.trucks},
           {"freight_routes", liveState.trafficSummary.freight.routes},
           {"freight_domestic_goods",
            liveState.trafficSummary.freight.domesticGoods},
           {"freight_exported_goods",
            liveState.trafficSummary.freight.exportedGoods},
           {"freight_imported_goods",
            liveState.trafficSummary.freight.importedGoods},
           {"freight_unrouted_goods",
            liveState.trafficSummary.freight.unroutedGoods},
           {"freight_gate",
            {{"x", 0},
             {"y", mapSize / 2},
             {"connected", liveState.trafficSummary.freight.gateConnected}}}}},
         {"demand",
          {{"residential", liveState.demand.residential},
           {"commercial", liveState.demand.commercial},
           {"industrial", liveState.demand.industrial},
           {"office", liveState.demand.office}}},
         {"ui",
          {{"save_browser",showSaveBrowser},{"save_name",activeSaveName},{"save_browser_name",saveBrowser.name},{"save_browser_status",saveBrowser.status},{"save_browser_selected",saveBrowser.selected},{"save_browser_page",saveBrowser.page},{"save_browser_editing",saveBrowser.editing},{"settings",showSettings},{"settings_help",settingsHelp},{"settings_resolution",pendingPreferences.resolution},{"settings_borderless",pendingPreferences.borderless},
           {"legend", showLegend},
           {"compact", cleanUiMode},
           {"budget", showBudgetPanel},
           {"transport",showTransportPanel},
           {"regional",showRegionalPanel},{"regional_focus",regionalFocus},
           {"regional_selected",selectedRegionalTerminal},{"regional_hotel_tab",regionalHotelTab},
           {"regional_selected_hotel",selectedRegionalHotel},
           {"regional_selected_alert",selectedRegionalAlert},
           {"regional_alert_count",regional::diagnose(liveState.regionalSettlement,liveState.tourism).size()},
           {"budget_focus",budgetFocus},{"transport_focus",transportFocus},
           {"trends_tick",liveState.history.samples.empty() ? 0 : liveState.history.samples[trendSampleIndex(liveState.history,inspectedTrendTick)].tick},
           {"port_button",{{"x",portButtonRect().x},{"y",portButtonRect().y},
             {"width",portButtonRect().w},{"height",portButtonRect().h}}},
           {"pinned_tile",{pinnedInspector.x,pinnedInspector.y}},
           {"budget_services", budgetServices},
           {"budget_trends", budgetTrends},
           {"budget_alerts", budgetAlerts},
           {"large_text", gReadableUiText},
           {"onboarding", showOnboarding},
           {"onboarding_step", onboardingStep},
           {"selected_district", selectedDistrictId}}},
         {"toast", toast.message},
         {"speed_interval_ms", liveState.tickIntervalMs}});
    size_t roadTiles = 0, zonedTiles = 0;
    for (int y = 0; y < mapSize; ++y)
      for (int x = 0; x < mapSize; ++x) {
        const auto &t = map.getTile({x, y});
        roadTiles += t.hasRoad;
        zonedTiles += t.zone != 0;
      }
    result["road_tiles"] = roadTiles;
    result["zoned_tiles"] = zonedTiles;
    result["map_size"] = mapSize;
    return result;
  };
  while (running) {
    if (bridge) {
      if (bridge->disconnected())
        break;
      bridge->begin(host,
                    [&](const std::string &command, const Json &args) -> Json {
#include "src/playtest/GameplayCommands.inc"
                    });
    }
    host.dimensions(windowWidth, windowHeight);
    renderer->frameTimeMs = bridge && bridge->deterministic
                                ? bridge->animationTime()
                                : host.timeMs();
    InputEvent event;
    while (host.pollEvent(event)) {
      host.dimensions(windowWidth, windowHeight);
      if (event.type == EventType::FocusLost) {
        toolDragging = false;
        cameraPanning = cameraOrbiting = false;
        roadPlan = {};
        zonePlan = {};
        bulldozePlan = {};
        servicePlan = {};
        districtPlan = {};
        continue;
      }
      if (event.type == EventType::MouseMotion) {
        mouseX = event.motion.x;
        mouseY = event.motion.y;
      } else if (event.type == EventType::MouseDown ||
                 event.type == EventType::MouseUp) {
        mouseX = event.button.x;
        mouseY = event.button.y;
      }
      if(!showQuitDialog && !showSettings && !showSaveBrowser &&
         ((event.type==EventType::KeyDown && event.key.sym==Key::F11) ||
          (event.type==EventType::MouseDown && event.button.button==MouseButton::Left && SaveBrowser::contains(savesShortcut(),event.button.x,event.button.y)))) {
        toggleSaves();continue;
      }
      if(showSaveBrowser) {
        if(event.type==EventType::Quit) {showSaveBrowser=false;showQuitDialog=true;}
        else browserAction(saveBrowser.input(event,windowWidth,windowHeight,true));
        continue;
      }
      if(!showQuitDialog && event.type==EventType::KeyDown && event.key.sym==Key::F10) {settingsToggle();continue;}
      if(showSettings) {
        if(event.type==EventType::Quit) {showSettings=false;showQuitDialog=true;}
        if(event.type==EventType::KeyDown && event.key.sym==Key::Escape) settingsToggle();
        if(event.type==EventType::MouseDown && event.button.button==MouseButton::Left)
          settingsAction(settingsHit(event.button.x,event.button.y,windowWidth,windowHeight,settingsHelp));
        continue;
      }
      if(!showQuitDialog && !showBudgetPanel && !showTransportPanel && !showRegionalPanel && !showUniquePanel &&
         event.type==EventType::MouseDown && event.button.button==MouseButton::Left &&
         pointInRect(event.button.x,event.button.y,settingsShortcut())) {settingsHelp=false;settingsToggle();continue;}
      if(!showQuitDialog && !cleanUiMode && showOnboarding && !showBudgetPanel && !showTransportPanel && !showRegionalPanel && !showUniquePanel &&
         event.type==EventType::MouseDown && event.button.button==MouseButton::Left && overGuide(event.button.x,event.button.y,windowHeight)) {
        guideAction(guideHit(event.button.x,event.button.y,windowHeight));continue;
      }
      if (showQuitDialog) {
        if (event.type == EventType::KeyDown && event.key.sym == Key::Escape) {
          showQuitDialog = false;
        } else if (event.type == EventType::MouseDown &&
                   event.button.button == MouseButton::Left) {
          switch (quitHitTest(event.button.x, event.button.y, windowWidth,
                              windowHeight)) {
          case QuitAction::SaveAndQuit:
            if (saveSession()) {
              running = false;
            }
            break;
          case QuitAction::QuitWithoutSaving:
            running = false;
            break;
          case QuitAction::Cancel:
            showQuitDialog = false;
            break;
          case QuitAction::None:
          default:
            break;
          }
        }
        continue;
      }
      if (event.type==EventType::KeyDown && (event.key.sym==Key::E || event.key.sym==Key::M)) {
        const bool requestedMonuments=event.key.sym==Key::M;
        showUniquePanel=!(showUniquePanel && monumentCatalog==requestedMonuments);
        monumentCatalog=requestedMonuments;
        showBudgetPanel=showTransportPanel=showRegionalPanel=false;
        toolDragging=cameraPanning=cameraOrbiting=false;
        continue;
      }
      if (showUniquePanel) {
        const size_t entryCount=monumentCatalog ? monuments::count : uniques::count;
        auto& selectedEntry=monumentCatalog ? selectedMonument : selectedUnique;
        if (event.type==EventType::Quit) showQuitDialog=true;
        if (event.type==EventType::KeyDown) {
          if (event.key.sym==Key::Escape) showUniquePanel=false;
          if (event.key.sym==Key::Down || event.key.sym==Key::Tab) selectedEntry=static_cast<uint32_t>(selectedEntry%entryCount+1);
          if (event.key.sym==Key::Up) selectedEntry=static_cast<uint32_t>((selectedEntry+entryCount-2)%entryCount+1);
          if (event.key.sym==Key::Enter) {
            activatePaletteTool(PaletteTool::Port);portAction=monumentCatalog ? 8 : 7;showUniquePanel=false;
            notify(std::string(monumentCatalog ? monuments::spec(selectedMonument)->name : uniques::spec(selectedUnique)->name)+
              " - CLICK AN EMPTY SERVICED SITE",true);
          }
          if (event.key.sym==Key::F5) saveSession();
          if (event.key.sym==Key::Space) {liveState.paused=!liveState.paused;sessionDirty=true;}
          if (liveState.paused && (event.key.sym==Key::N || event.key.sym==Key::Period)) executeSimulationTick();
        }
        if (event.type==EventType::MouseDown && event.button.button==MouseButton::Left)
          for (size_t i=0;i<entryCount;++i)
            if (pointInRect(event.button.x,event.button.y,monumentCatalog ? monumentCatalogRow(static_cast<int>(i),windowWidth,windowHeight) :
                uniqueCatalogRow(static_cast<int>(i),windowWidth,windowHeight))) selectedEntry=static_cast<uint32_t>(i+1);
        continue;
      }
      const auto regionalButton=regionalButtonRect();
      const bool clickedRegional=event.type==EventType::MouseDown && event.button.button==MouseButton::Left &&
        !cleanUiMode && !showRegionalPanel && !showBudgetPanel && !showTransportPanel &&
        event.button.x>=regionalButton.x && event.button.x<regionalButton.x+regionalButton.w &&
        event.button.y>=regionalButton.y && event.button.y<regionalButton.y+regionalButton.h;
      if ((event.type==EventType::KeyDown && event.key.sym==Key::U) || clickedRegional) {
        showRegionalPanel=!showRegionalPanel;
        showTransportPanel=false;showBudgetPanel=false;
        toolDragging=false;cameraPanning=cameraOrbiting=false;
        continue;
      }
      if (showRegionalPanel) {
        auto activateRegional=[&](int action) {
          if (action==0) {showRegionalPanel=false;return;}
          if (action==5) {setTourism(!liveState.tourism.enabled);return;}
          if (action==6) {regionalHotelTab=!regionalHotelTab;return;}
          const auto terminals=managedTerminals(liveState.regionalConnections);
          const auto hotels=managedHotels(store,liveState.tourism.state);
          const auto alerts=regional::diagnose(liveState.regionalSettlement,liveState.tourism);
          if (action>=8) {
            if (alerts.empty()) return;
            selectedRegionalAlert=std::min(selectedRegionalAlert,alerts.size()-1);
            if (action==8) {selectedRegionalAlert=(selectedRegionalAlert+1)%alerts.size();return;}
            const auto& alert=alerts[selectedRegionalAlert];
            regionalHotelTab=alert.problem==regional::Problem::HotelBeds;
            if (alert.problem==regional::Problem::VisitorTravel) {
              showRegionalPanel=false;showTransportPanel=true;return;
            }
            if (regionalHotelTab) {
              selectedRegionalHotel=0;
              for (size_t i=0;i<hotels.size();++i) if (hotels[i].building.id==alert.targetId) selectedRegionalHotel=i;
            } else {
              selectedRegionalTerminal=0;
              const bool cargo=alert.problem!=regional::Problem::PassengerAccess;
              for (size_t i=0;i<terminals.size();++i)
                if ((terminals[i].kind==regional::Kind::CargoPort)==cargo) {selectedRegionalTerminal=i;break;}
              for (size_t i=0;i<terminals.size();++i) if (terminals[i].id==alert.targetId) selectedRegionalTerminal=i;
            }
            return;
          }
          const size_t count=regionalHotelTab ? hotels.size() : terminals.size();
          if (!regionalControlEnabled(action,regionalHotelTab,count,alerts.size())) return;
          auto& selected=regionalHotelTab ? selectedRegionalHotel : selectedRegionalTerminal;
          selected=std::min(selected,count-1);
          if (action==1) selected=(selected+count-1)%count;
          if (action==2) selected=(selected+1)%count;
          if (action==7) {
            const Coord target=regionalHotelTab ? hotels[selected].building.position : terminals[selected].origin;
            showRegionalPanel=false;
            activatePaletteTool(PaletteTool::None);
            pinnedInspector=target;
            overlayMode=OverlayMode::ServiceCoverage;
            threeDimensionalView=true;
            centerCameraOn(target,windowWidth*.5f,windowHeight*2.f/3.f);
          }
          if (action==3 && regionalHotelTab) {
            const auto& building=hotels[selected].building;
            setHotelOpen(building.id,!building.hotelOpen);
          }
          if ((action==3 || action==4) && !regionalHotelTab) {
            const int previousAction=portAction;
            portAction=action==3 ? 3 : 4;
            applyPort(terminals[selectedRegionalTerminal].origin);
            portAction=previousAction;
          }
        };
        if (event.type==EventType::Quit) showQuitDialog=true;
        if (event.type==EventType::KeyDown) {
          if (event.key.sym==Key::Escape) showRegionalPanel=false;
          if (event.key.sym==Key::F8) {showRegionalPanel=false;showTransportPanel=true;}
          if (event.key.sym==Key::F6 || event.key.sym==Key::F7) {
            showRegionalPanel=false;showBudgetPanel=true;
            budgetAlerts=event.key.sym==Key::F7;budgetTrends=false;
          }
          if (event.key.sym==Key::F2) gReadableUiText=!gReadableUiText;
          if (event.key.sym==Key::Tab || event.key.sym==Key::Down) regionalFocus=(regionalFocus+1)%10;
          if (event.key.sym==Key::Up) regionalFocus=(regionalFocus+9)%10;
          if (event.key.sym==Key::Enter) activateRegional(regionalFocus);
          if (event.key.sym==Key::Left) activateRegional(1);
          if (event.key.sym==Key::Right) activateRegional(2);
          if (event.key.sym==Key::Space) {liveState.paused=!liveState.paused;sessionDirty=true;}
          if (liveState.paused && (event.key.sym==Key::N || event.key.sym==Key::Period)) executeSimulationTick();
          if (event.key.sym==Key::F5) saveSession();
        }
        if (event.type==EventType::MouseMotion) {mouseX=event.motion.x;mouseY=event.motion.y;}
        if (event.type==EventType::MouseDown && event.button.button==MouseButton::Left) {
          const int action=regionalHitTest(event.button.x,event.button.y,windowWidth,windowHeight);
          if (action>=0) {regionalFocus=action;activateRegional(action);}
        }
        continue;
      }
      if (showTransportPanel) {
        if (event.type==EventType::Quit) showQuitDialog=true;
        if (event.type==EventType::KeyDown) {
          if (event.key.sym==Key::F2) gReadableUiText=!gReadableUiText;
          if (event.key.sym==Key::Tab || event.key.sym==Key::Down) cycleTransportFocus(1);
          if (event.key.sym==Key::Up) cycleTransportFocus(-1);
          if (event.key.sym==Key::Enter && transportControlEnabled(transportFocus,liveState.transitRoutes,selectedTransitRoute)) transportAction(transportFocus);
          if (event.key.sym==Key::Left) transportAction(1);
          if (event.key.sym==Key::Right) transportAction(2);
          if (event.key.sym==Key::Escape || event.key.sym==Key::F8) showTransportPanel=false;
          if (event.key.sym==Key::F6 || event.key.sym==Key::F7) {showTransportPanel=false;showBudgetPanel=true;budgetAlerts=event.key.sym==Key::F7;budgetTrends=false;}
          if (event.key.sym==Key::Space) {liveState.paused=!liveState.paused;sessionDirty=true;}
          if (liveState.paused && (event.key.sym==Key::N || event.key.sym==Key::Period)) executeSimulationTick();
          if (event.key.sym==Key::F5) saveSession();
        }
        if (event.type==EventType::MouseMotion) {mouseX=event.motion.x;mouseY=event.motion.y;}
        if (event.type==EventType::MouseDown && event.button.button==MouseButton::Left)
          {transportFocus=transportHitTest(event.button.x,event.button.y,windowWidth,windowHeight);if (transportFocus>=0) transportAction(transportFocus);}
        continue;
      }
      if (showBudgetPanel) {
        if (event.type==EventType::KeyDown) {
          if (event.key.sym==Key::F2) gReadableUiText=!gReadableUiText;
          if (event.key.sym==Key::Tab || event.key.sym==Key::Down) cycleBudgetFocus(1);
          if (event.key.sym==Key::Up) cycleBudgetFocus(-1);
          if (event.key.sym==Key::Enter && budgetFocus>=0) activateBudgetAction(budgetFocus);
          if (budgetTrends && !liveState.history.samples.empty()) {
            auto index=trendSampleIndex(liveState.history,inspectedTrendTick);
            if (event.key.sym==Key::Left && index) --index;
            if (event.key.sym==Key::Right) index=std::min(index+1,liveState.history.samples.size()-1);
            if (event.key.sym==Key::Home) index=0;
            if (event.key.sym==Key::End) inspectedTrendTick=0;
            else if (event.key.sym==Key::Left || event.key.sym==Key::Right || event.key.sym==Key::Home) inspectedTrendTick=liveState.history.samples[index].tick;
          }
        }
        if (event.type==EventType::KeyDown && event.key.sym==Key::F8) {showBudgetPanel=false;showTransportPanel=true;continue;}
        if (event.type == EventType::Quit) showQuitDialog = true;
        if (event.type == EventType::KeyDown &&
            (event.key.sym == Key::Escape || event.key.sym == Key::F6 || (event.key.sym == Key::F7 && budgetAlerts))) showBudgetPanel = false;
        else if (event.type == EventType::KeyDown && event.key.sym == Key::F7) {
          budgetAlerts = true; budgetTrends = false;
        }
        if (event.type == EventType::KeyDown && event.key.sym == Key::Space) {
          liveState.paused = !liveState.paused;
          sessionDirty = true;
        }
        if (event.type == EventType::KeyDown && liveState.paused &&
            (event.key.sym == Key::Period || event.key.sym == Key::N)) executeSimulationTick();
        if (event.type == EventType::KeyDown && event.key.sym == Key::F5) saveSession();
        if (event.type == EventType::MouseMotion) {
          mouseX = event.motion.x; mouseY = event.motion.y;
          if (budgetTrends && !budgetAlerts) {const auto tick=trendHitTick(mouseX,mouseY,windowWidth,windowHeight,liveState.history);if (tick) inspectedTrendTick=tick;}
        }
        if (event.type == EventType::MouseDown && event.button.button == MouseButton::Left) {
          const auto bonds = bondView();
          const int action = budgetHitTest(event.button.x, event.button.y, windowWidth, windowHeight, budgetServices, budgetTrends, budgetAlerts, &bonds);
          budgetFocus=action;
          if (action<0 && budgetTrends) {const auto tick=trendHitTick(event.button.x,event.button.y,windowWidth,windowHeight,liveState.history);if (tick) inspectedTrendTick=tick;}
          activateBudgetAction(action);
        }
        continue;
      }
      OverlayMode clickedOverlay = overlayMode;
      if (event.type == EventType::Quit) {
        showQuitDialog = true;
      } else if (event.type == EventType::KeyDown) {
        if(event.key.sym==Key::R || event.key.sym==Key::Z || event.key.sym==Key::B || event.key.sym==Key::S || event.key.sym==Key::P) {pipeToolActive=false;pipePlan={};}
        switch (event.key.sym) {
        case Key::X:
          if(!event.key.repeat) activatePaletteTool(PaletteTool::Pipe);
          break;
        case Key::T:
          cameraOrbiting = false;
          perspectiveView = !threeDimensionalView || !perspectiveView;
          if(!threeDimensionalView) { threeDimensionalView=true; focusDevelopedArea(); }
          toolDragging=false; roadPlan={}; zonePlan={}; bulldozePlan={}; districtPlan={};
          notify(perspectiveView ? "PERSPECTIVE VIEW - T FOR ORTHOGRAPHIC" : "ORTHOGRAPHIC 3D VIEW - T FOR PERSPECTIVE",true);
          break;
        case Key::Home:
          if (threeDimensionalView) orbitCamera(-15.f,0.f);
          break;
        case Key::End:
          if (threeDimensionalView) orbitCamera(15.f,0.f);
          break;
        case Key::PageUp:
          if(roadToolActive || bulldozeToolActive) {changeRoadElevation(roadElevation+1);break;}
          if (threeDimensionalView) orbitCamera(0.f,5.f);
          break;
        case Key::PageDown:
          if(roadToolActive || bulldozeToolActive) {changeRoadElevation(roadElevation-1);break;}
          if (threeDimensionalView) orbitCamera(0.f,-5.f);
          break;
        case Key::K:
          activatePaletteTool(PaletteTool::Port); portAction=6;
          notify("HOTEL $" + std::to_string(HotelTool::kConstructionCost) + " - 32 BEDS / 12 JOBS; EMPTY LAND, ROAD AND UTILITIES",true);
          break;
        case Key::J:
          activatePaletteTool(PaletteTool::Port); portAction=5;
          notify("AIRPORT $" + std::to_string(regional::terminalSpec(regional::Kind::Airport)->constructionCost) + " + $30/TICK - 4X2 LAND; UTILITIES ON EVERY TILE",true);
          break;
        case Key::V:
          if(pipeToolActive) {pipeRemove=!pipeRemove;toolDragging=false;pipePlan={};break;}
          if (serviceToolActive && selectedService == ServiceType::Power) {
            constexpr std::array<PowerSourceType, 8> sources{{
              PowerSourceType::Generic, PowerSourceType::Coal, PowerSourceType::NaturalGas,
              PowerSourceType::Nuclear, PowerSourceType::Solar, PowerSourceType::Wind,
              PowerSourceType::Hydro, PowerSourceType::Substation
            }};
            const auto found = std::find(sources.begin(), sources.end(), selectedPowerSource);
            selectedPowerSource = sources[static_cast<size_t>(found - sources.begin() + 1) % sources.size()];
            servicePlan = {};
            notify(powerPlantLabel(), true);
          } else if (serviceToolActive && selectedService == ServiceType::Health) {
            clinicTool = !clinicTool;
            servicePlan = {};
            notify(clinicTool ? "CLINIC $2500 + $12/TICK - 200 VISITS - NO BEDS - V FOR HOSPITAL" :
                "HOSPITAL $6500 + $35/TICK - 400 BEDS - V FOR CLINIC", true);
          } else if (serviceToolActive && (selectedService == ServiceType::Water || selectedService == ServiceType::Sanitation)) {
            if (selectedService == ServiceType::Sanitation && surfaceWaterTool && !sewageTreatmentTool) {
              sewageTreatmentTool = true;
            } else {
              surfaceWaterTool = !surfaceWaterTool;
              sewageTreatmentTool = false;
            }
            servicePlan = {};
            notify(treatmentMode() ? "SHORE TREATMENT $" + std::to_string(catalog::treatmentCost) + " + $34/TICK - NO RAW DISCHARGE" :
              (surfaceMode() ? "SHORE MODE - WATER INTAKE / RAW SEWAGE OUTLET" : "INLAND WATER / SANITATION"), true);
          } else selectPortAction();
          break;
        case Key::I:
          if (map.isValid(pinnedInspector)) pinnedInspector={-1,-1};
          else {pinnedInspector=inspectorTileAtScreen(mouseX,mouseY);activatePaletteTool(PaletteTool::None);}
          break;
        case Key::Escape:
          if (map.isValid(pinnedInspector)) {pinnedInspector={-1,-1};break;}
          if (pipeToolActive || toolDragging || roadToolActive || zoneToolActive ||
              bulldozeToolActive || serviceToolActive || districtToolActive || portToolActive) {
            toolDragging = false;
            pipeToolActive=false;pipePlan={};
            roadToolActive = false;
            zoneToolActive = false;
            bulldozeToolActive = false;
            serviceToolActive = false;
            districtToolActive = false;
            portToolActive = false;
            roadPlan = {};
            zonePlan = {};
            bulldozePlan = {};
            servicePlan = {};
            districtPlan = {};
          } else {
            showQuitDialog = true;
          }
          break;
        case Key::Equal:
        case Key::Plus:
          tilePixels = std::min(48, tilePixels + 1);
          break;
        case Key::Minus:
          tilePixels = std::max(minimumTilePixels, tilePixels - 1);
          break;
        case Key::Left:
          if (threeDimensionalView)
            cameraOffsetX += 18;
          else
            viewX = std::max(0, viewX - 1);
          break;
        case Key::Right:
          if (threeDimensionalView)
            cameraOffsetX -= 18;
          else
            viewX = std::min(mapSize - 1, viewX + 1);
          break;
        case Key::Up:
          if (threeDimensionalView)
            cameraOffsetY += 18;
          else
            viewY = std::max(0, viewY - 1);
          break;
        case Key::Down:
          if (threeDimensionalView)
            cameraOffsetY -= 18;
          else
            viewY = std::min(mapSize - 1, viewY + 1);
          break;
        case Key::Num1:
          overlayMode = OverlayMode::Zone;
          break;
        case Key::Num2:
          overlayMode = OverlayMode::LandValue;
          break;
        case Key::Num3:
          overlayMode = OverlayMode::Pollution;
          break;
        case Key::Num4:
          overlayMode = OverlayMode::ServiceCoverage;
          break;
        case Key::Num5:
          overlayMode = OverlayMode::TrafficCongestion;
          break;
        case Key::Num6:
          overlayMode = OverlayMode::Demand;
          break;
        case Key::Num7:
          overlayMode = OverlayMode::Happiness;
          break;
        case Key::Num9:
          overlayMode = OverlayMode::Transit;
          break;
        case Key::Num8:
          overlayMode = OverlayMode::RouteHeatmap;
          break;
        case Key::Space:
          liveState.paused = !liveState.paused;
          sessionDirty = true;
          break;
        case Key::Period:
        case Key::N:
          if (liveState.paused) {
            const auto milestoneBeforeStep = liveState.milestones.highestReached;
            executeSimulationTick();
            if (liveState.milestones.highestReached == milestoneBeforeStep)
              notify("STEPPED TO TICK " + std::to_string(liveState.tick) +
                       " - AUTO RUN PAUSED", true);
          }
          break;
        case Key::H:
          showLegend = !showLegend;
          break;
        case Key::F1:
          if (onboardingStep == 6 && liveState.milestones.highestReached == 0) guideBudgetReviewed = false;
          showOnboarding = !showOnboarding;
          break;
        case Key::F3:
          cameraOrbiting = false;
          threeDimensionalView = !threeDimensionalView;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          notify(threeDimensionalView ? (perspectiveView ? "PERSPECTIVE VIEW" : "ORTHOGRAPHIC 3D VIEW - T FOR PERSPECTIVE") : "TOP DOWN VIEW", true);
          break;
        case Key::F4:
          cleanUiMode = !cleanUiMode;
          notify(cleanUiMode ? "CLEAN UI" : "DETAIL UI", true);
          break;
        case Key::F:
          if (threeDimensionalView) {
            focusDevelopedArea();
            notify("CAMERA FOCUSED", true);
          }
          break;
        case Key::F2:
          gReadableUiText = !gReadableUiText;
          notify(gReadableUiText ? "LARGE TEXT ON" : "COMPACT TEXT ON", true);
          break;
        case Key::G:
          liveState.autonomousGrowth = !liveState.autonomousGrowth;
          notify(liveState.autonomousGrowth
                     ? "AUTONOMOUS GROWTH ON (CITYSIM ROADS/ZONES/SERVICES)"
                     : "AUTONOMOUS GROWTH OFF (PLAYER BUILD ONLY)",
                 true);
          break;
        case Key::F8:
          showTransportPanel=true;showBudgetPanel=false;toolDragging=false;cameraPanning=cameraOrbiting=false;
          break;
        case Key::F7:
          showBudgetPanel = true; budgetAlerts = true; budgetTrends = false;
          toolDragging = false; cameraPanning = cameraOrbiting = false;
          break;
        case Key::F6:
          showBudgetPanel = true;
          budgetAlerts = false;
          budgetTrends = false;
          toolDragging = false;
          cameraPanning = cameraOrbiting = false;
          break;
        case Key::F5:
          saveSession();
          break;
        case Key::F9:
          loadSession();
          break;
        case Key::W:
          overlayMode=overlayMode==OverlayMode::Wind ? OverlayMode::WaterCurrent :
            overlayMode==OverlayMode::WaterCurrent ? OverlayMode::Utilities :
            overlayMode==OverlayMode::Utilities ? OverlayMode::Zone : OverlayMode::Wind;
          break;
        case Key::A:
          if(pipeToolActive) {pipeKind=pipeKind==5?3:5;toolDragging=false;pipePlan={};break;}
          if (roadToolActive && !event.key.repeat) {
            cycleRoadClass();
            notify(std::string(roadClassName(selectedRoadClass))+" - L LAYOUT - O SNAP",true);
          }
          break;
        case Key::R:
          roadToolActive = !roadToolActive;
          zoneToolActive = false;
          bulldozeToolActive = false;
          serviceToolActive = false;
          districtToolActive = false;
          portToolActive = false;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          servicePlan = {};
          districtPlan = {};
          break;
        case Key::Z:
          if (zoneToolActive) {
            selectedZone = nextPlayableZone(selectedZone);
          } else {
            zoneToolActive = true;
            selectedZone = ZoneType::Residential;
          }
          roadToolActive = false;
          bulldozeToolActive = false;
          serviceToolActive = false;
          districtToolActive = false;
          portToolActive = false;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          servicePlan = {};
          districtPlan = {};
          break;
        case Key::B:
          bulldozeToolActive = !bulldozeToolActive;
          roadToolActive = false;
          zoneToolActive = false;
          serviceToolActive = false;
          districtToolActive = false;
          portToolActive = false;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          servicePlan = {};
          districtPlan = {};
          break;
        case Key::S:
          if (serviceToolActive) {
            selectedService = nextPlayableService(selectedService);
          } else {
            serviceToolActive = true;
            selectedService = ServiceType::Fire;
          }
          roadToolActive = false;
          zoneToolActive = false;
          bulldozeToolActive = false;
          districtToolActive = false;
          portToolActive = false;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          servicePlan = {};
          districtPlan = {};
          break;
        case Key::P:
          if (districtToolActive) {
            selectedArchetype = nextPlayableArchetype(selectedArchetype);
          } else {
            districtToolActive = true;
            selectedArchetype = DistrictArchetype::General;
          }
          roadToolActive = false;
          zoneToolActive = false;
          bulldozeToolActive = false;
          serviceToolActive = false;
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          servicePlan = {};
          districtPlan = {};
          break;
        case Key::L:
          if(pipeToolActive) {pipeKind=pipeKind==4?3:4;toolDragging=false;pipePlan={};break;}
          if(roadToolActive && !event.key.repeat) {cycleRoadLayout();notify(roadLayouts[roadLayout],true);}
          break;
        case Key::O:
          if(pipeToolActive) {pipeSnap=!pipeSnap;toolDragging=false;pipePlan={};break;}
          if(roadToolActive && !event.key.repeat) {
            roadSnap=!roadSnap;if(roadLayout==0 && !roadSnap) roadLayout=1;
            cancelRoadGesture();notify(roadSnap ? "GRID SNAP ON" : "FREEFORM PLACEMENT",true);break;
          }
          cycleOriginFilter(liveState, store);
          refreshRouteHeat(store, population, roads, liveState,
                           1003u + (liveState.tick * 31u));
          break;
        case Key::D:
          cycleDestinationFilter(liveState, store);
          refreshRouteHeat(store, population, roads, liveState,
                           1003u + (liveState.tick * 31u));
          break;
        case Key::C:
          clearRouteFilters(liveState);
          refreshRouteHeat(store, population, roads, liveState,
                           1003u + (liveState.tick * 31u));
          break;
        default:
          break;
        }
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Right && cameraCanOrbit()) {
        cameraOrbiting = true;
        cameraPanning = false;
        cameraLastX = event.button.x;
        cameraLastY = event.button.y;
      } else if (event.type == EventType::MouseUp &&
                 event.button.button == MouseButton::Right) {
        cameraOrbiting = false;
      } else if (event.type == EventType::MouseMotion && cameraOrbiting) {
        if(cameraCanOrbit())
          orbitCamera((event.motion.x-cameraLastX)*.35f,
                      (cameraLastY-event.motion.y)*.25f);
        else cameraOrbiting = false;
        cameraLastX = event.motion.x;
        cameraLastY = event.motion.y;
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Middle) {
        cameraOrbiting = false;
        cameraPanning = true;
        cameraLastX = event.button.x;
        cameraLastY = event.button.y;
        cameraPanRemainderX = 0;
        cameraPanRemainderY = 0;
      } else if (event.type == EventType::MouseUp &&
                 event.button.button == MouseButton::Middle) {
        cameraPanning = cameraOrbiting = false;
      } else if (event.type == EventType::Scroll) {
        host.mousePosition(&mouseX, &mouseY);
        const bool overHud = mouseX >= windowWidth - kHudPanelWidth - 12 &&
                             mouseY >= 12 && mouseY < 12 + kHudPanelHeight;
        const bool overLegend = showLegend && mouseX >= 12 && mouseX < 532 &&
                                mouseY >= 12 && mouseY < (overlayMode == OverlayMode::Transit ? 210 : 158);
        const bool overPalette =
            paletteHitTest(mouseX, mouseY, windowWidth, windowHeight) !=
            PaletteTool::None;
        const bool overDistrictPanel =
            !cleanUiMode && selectedDistrictId != 0 &&
            districts.getDistrictConst(selectedDistrictId) != nullptr &&
            pointInDistrictPanel(mouseX, mouseY);
        if (!overHud && !overLegend && !overPalette && !overDistrictPanel &&
            event.wheel.y != 0) {
          const Coord anchor = tileAtScreen(mouseX, mouseY);
          auto camera = camera3D();
          const int direction = event.wheel.y > 0 ? 1 : -1;
          tilePixels = std::max(minimumTilePixels,
                                std::min(48, tilePixels + direction * 2));
          if (threeDimensionalView) {
            camera.zoomAt(float(mouseX), float(mouseY), tilePixels/1.41421356f);
            // Changing tile scale also changes the camera's base origin.
            const auto updated = camera3D();
            cameraOffsetX += camera.originX - updated.originX;
            cameraOffsetY += camera.originY - updated.originY;
          } else {
            viewX = anchor.x - mouseX / tilePixels;
            viewY = anchor.y - mouseY / tilePixels;
          }
        }
      } else if (event.type == EventType::MouseMotion && cameraPanning) {
        if (threeDimensionalView) {
          cameraOffsetX += event.motion.x - cameraLastX;
          cameraOffsetY += event.motion.y - cameraLastY;
          cameraLastX = event.motion.x;
          cameraLastY = event.motion.y;
          continue;
        }
        cameraPanRemainderX += event.motion.x - cameraLastX;
        cameraPanRemainderY += event.motion.y - cameraLastY;
        cameraLastX = event.motion.x;
        cameraLastY = event.motion.y;
        while (cameraPanRemainderX >= tilePixels) {
          --viewX;
          cameraPanRemainderX -= tilePixels;
        }
        while (cameraPanRemainderX <= -tilePixels) {
          ++viewX;
          cameraPanRemainderX += tilePixels;
        }
        while (cameraPanRemainderY >= tilePixels) {
          --viewY;
          cameraPanRemainderY -= tilePixels;
        }
        while (cameraPanRemainderY <= -tilePixels) {
          ++viewY;
          cameraPanRemainderY += tilePixels;
        }
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Left && showLegend &&
                 overlayHitTest(event.button.x, event.button.y,
                                clickedOverlay)) {
        overlayMode = clickedOverlay;
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Left && !cleanUiMode &&
                 hudHitTest(event.button.x, event.button.y, windowWidth) !=
                     HudAction::None) {
        const HudAction action =
            hudHitTest(event.button.x, event.button.y, windowWidth);
        switch (action) {
        case HudAction::TogglePause:
          liveState.paused = !liveState.paused;
          sessionDirty = true;
          break;
        case HudAction::Slow:
          liveState.tickIntervalMs = 700;
          sessionDirty = true;
          break;
        case HudAction::Normal:
          liveState.tickIntervalMs = 350;
          sessionDirty = true;
          break;
        case HudAction::Fast:
          liveState.tickIntervalMs = 120;
          sessionDirty = true;
          break;
        case HudAction::Save:
          saveSession();
          break;
        case HudAction::Load:
          loadSession();
          break;
        case HudAction::Transport:
          showTransportPanel=true;showBudgetPanel=false;toolDragging=false;cameraPanning=cameraOrbiting=false;
          break;
        case HudAction::Alerts:
          showBudgetPanel = true; budgetAlerts = true; budgetTrends = false;
          toolDragging = false; cameraPanning = cameraOrbiting = false;
          break;
        case HudAction::Budget:
          showBudgetPanel = true;
          toolDragging = false;
          cameraPanning = cameraOrbiting = false;
          break;
        case HudAction::ToggleDisasters:
          liveState.enableDisasters = !liveState.enableDisasters;
          if (!liveState.enableDisasters) liveState.disasters.stopEvents();
          sessionDirty = true;
          notify(liveState.enableDisasters ? "DISASTERS ON - BUILDINGS CAN BE LOST" : "DISASTERS OFF", true);
          break;
        case HudAction::None:
        default:
          break;
        }
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Left && !cleanUiMode &&
                 selectedDistrictId != 0 &&
                 districts.getDistrict(selectedDistrictId) != nullptr &&
                 districtPanelHitTest(event.button.x, event.button.y) !=
                     DistrictPanelAction::None) {
        District *district = districts.getDistrict(selectedDistrictId);
        switch (districtPanelHitTest(event.button.x, event.button.y)) {
        case DistrictPanelAction::CycleArchetype: {
          const DistrictArchetype next =
              nextPlayableArchetype(district->archetype);
          if (districts.setDistrictArchetype(selectedDistrictId, next)) {
            sessionDirty = true;
            notify(std::string("DISTRICT ") +
                       DistrictSystem::archetypeToString(next),
                   true);
          }
          break;
        }
        case DistrictPanelAction::ToggleCap: {
          const bool starve = district->serviceBudgetCap < 0;
          if (districts.setDistrictServiceBudgetCap(
                  selectedDistrictId,
                  starve ? kStarvedDistrictBudgetCap : int64_t{-1})) {
            sessionDirty = true;
            notify(starve ? "DISTRICT GROWTH STARVED"
                          : "DISTRICT GROWTH FUNDED",
                   true);
          }
          break;
        }
        case DistrictPanelAction::CycleHeight: {
          if (rejectLocked(catalog::heightCaps)) break;
          const int next = DistrictSystem::nextHeightCap(district->heightCap);
          if (districts.setDistrictHeightCap(selectedDistrictId, next)) {
            sessionDirty = true;
            notify(next <= 0 ? "DISTRICT HEIGHT UNCAPPED"
                             : "DISTRICT HEIGHT " + std::to_string(next) + "X",
                   true);
          }
          break;
        }
        case DistrictPanelAction::None:
        default:
          break;
        }
      } else if(event.type==EventType::MouseDown && overRoadBar(event.button.x,event.button.y)) {
        if(event.button.button==MouseButton::Left) {
          const int button=(event.button.x-roadBar().x)/124;
          if(button==0 && roadToolActive) cycleRoadClass();
          else if(button==1 && roadToolActive) cycleRoadLayout();
          else if(button==2 && roadToolActive) {roadSnap=!roadSnap;if(roadLayout==0&&!roadSnap) roadLayout=1;cancelRoadGesture();}
          else if(button==3) changeRoadElevation(roadElevation==0 ? 1 : roadElevation==1 ? -1 : 0);
          else if(button==4) cancelRoadGesture();
        }
      } else if (event.type == EventType::MouseDown &&
                 event.button.button == MouseButton::Left &&
                 paletteHitTest(event.button.x, event.button.y, windowWidth,
                                windowHeight) != PaletteTool::None) {
        activatePaletteTool(paletteHitTest(event.button.x, event.button.y,
                                           windowWidth, windowHeight));
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button==MouseButton::Left && overMonumentButton(event.button.x,event.button.y)) {
        showUniquePanel=true;monumentCatalog=true;toolDragging=cameraPanning=cameraOrbiting=false;
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button==MouseButton::Left && overUniqueButton(event.button.x,event.button.y)) {
        showUniquePanel=true;monumentCatalog=false;toolDragging=cameraPanning=cameraOrbiting=false;
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button == MouseButton::Left && overPortButton(event.button.x,event.button.y)) {
        selectPortAction();
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button==MouseButton::Left && overAirportButton(event.button.x,event.button.y)) {
        activatePaletteTool(PaletteTool::Port);portAction=5;
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button==MouseButton::Left && overHotelButton(event.button.x,event.button.y)) {
        activatePaletteTool(PaletteTool::Port);portAction=6;
      } else if (event.type == EventType::MouseDown && !cleanUiMode &&
                 event.button.button==MouseButton::Left && overTourismButton(event.button.x,event.button.y)) {
        setTourism(!liveState.tourism.enabled);
      } else if (event.type == EventType::MouseDown && overPortBanner(event.button.x,event.button.y)) {
        // The informational port panel consumes clicks rather than building underneath it.
      } else if (event.type == EventType::MouseDown && portToolActive) {
        if (event.button.button==MouseButton::Left) applyPort(tileAtScreen(event.button.x,event.button.y));
        else if (event.button.button==MouseButton::Right) activatePaletteTool(PaletteTool::None);
      } else if (event.type == EventType::MouseDown && serviceToolActive) {
        if (event.button.button == MouseButton::Right) {
          servicePlan = {};
        } else if (event.button.button == MouseButton::Left) {
          const Coord tile = tileAtScreen(event.button.x, event.button.y);
          applyService(tile);
        }
      } else if(roadToolActive && roadLayout!=0 && event.type==EventType::MouseDown) {
        if(!toolDragging) roadClickStage=0;
        if(event.button.button==MouseButton::Right) cancelRoadGesture();
        else if(event.button.button==MouseButton::Left) {
          const auto point=roadPointAtScreen(event.button.x,event.button.y);
          const Coord tile{int(std::floor(point.x)),int(std::floor(point.y))};
          if(map.isValid(tile)) {
            if(roadClickStage==0) {
              roadAnchor=point;roadClickStage=1;toolDragging=true;toolDragStart=tile;roadPlan={};
            } else if(roadLayout==2 && roadClickStage==1) {
              roadControl=point;roadClickStage=2;previewAlignment(point);
            } else {
              previewAlignment(point);
              const bool wasValid=roadPlan.valid;
              applyPlacement(tile);
              if(wasValid) cancelRoadGesture();
            }
          }
        }
      } else if(roadToolActive && roadLayout!=0 && event.type==EventType::MouseMotion) {
        if(roadClickStage>0 && toolDragging) previewAlignment(roadPointAtScreen(event.motion.x,event.motion.y));
      } else if(roadToolActive && roadLayout!=0 && event.type==EventType::MouseUp) {
        // Continuous roads use click stages; releasing a click does not build.
      } else if (event.type == EventType::MouseDown &&
                 (pipeToolActive || roadToolActive || zoneToolActive || bulldozeToolActive ||
                  districtToolActive)) {
        if (event.button.button == MouseButton::Right) {
          if (districtToolActive && !toolDragging) {
            const Coord tile = tileAtScreen(event.button.x, event.button.y);
            const DistrictId id = DistrictTool::districtAt(districts, tile);
            if (id != 0 && districts.deleteDistrict(id)) {
              if (selectedDistrictId == id) {
                selectedDistrictId = 0;
              }
              sessionDirty = true;
              notify("DISTRICT REMOVED", true);
            }
          }
          toolDragging = false;
          roadPlan = {};
          zonePlan = {};
          bulldozePlan = {};
          districtPlan = {};
        } else if (event.button.button == MouseButton::Left) {
          const Coord tile = tileAtScreen(event.button.x, event.button.y);
          if (map.isValid(tile)) {
            toolDragging = true;
            toolDragStart = tile;
            if(pipeToolActive) {pipeStart=roadPointAtScreen(event.button.x,event.button.y);pipePlan=PipeTool::plan(map,pipeStart,pipeStart,pipeKind,pipeSnap,pipeRemove,funds);}
            roadPlan = {};
            zonePlan = {};
            bulldozePlan = {};
            districtPlan = {};
          }
        }
      } else if (event.type == EventType::MouseMotion && serviceToolActive) {
        const Coord tile = tileAtScreen(event.motion.x, event.motion.y);
        servicePlan = ServiceTool::plan(map, roads, facilities, selectedService,
                                        tile, funds, serviceOptions());
      } else if (event.type == EventType::MouseMotion && toolDragging) {
        const Coord tile = tileAtScreen(event.motion.x, event.motion.y);
        if (map.isValid(tile)) {
          if(pipeToolActive) {pipePlan=PipeTool::plan(map,pipeStart,roadPointAtScreen(event.motion.x,event.motion.y),pipeKind,pipeSnap,pipeRemove,funds);}
          else if (roadToolActive) {
            roadPlan = RoadTool::plan(map, roads, toolDragStart, tile, funds,
                                      selectedRoadClass, &facilities);
          } else if (zoneToolActive) {
            zonePlan =
                ZoneTool::plan(map, toolDragStart, tile, selectedZone, funds, &facilities);
          } else if (bulldozeToolActive) {
            bulldozePlan = BulldozeTool::plan(map, roads, facilities,
                                              toolDragStart, tile, funds,roadElevation);
          } else if (districtToolActive) {
            districtPlan = DistrictTool::plan(map, districts, toolDragStart,
                                              tile, selectedArchetype);
          }
        }
      } else if (event.type == EventType::MouseUp && toolDragging &&
                 event.button.button == MouseButton::Left) {
        const Coord tile = tileAtScreen(event.button.x, event.button.y);
        if (map.isValid(tile)) {
          if(pipeToolActive) pipePlan=PipeTool::plan(map,pipeStart,roadPointAtScreen(event.button.x,event.button.y),pipeKind,pipeSnap,pipeRemove,funds);
          applyPlacement(tile);
        }
        toolDragging = false;
        roadPlan = {};
        zonePlan = {};
        bulldozePlan = {};
        districtPlan = {};
      }
    }

    if (showBudgetPanel && !budgetAlerts && !budgetTrends)
      guideBudgetReviewed = true;
    onboardingStep=city_guide::evaluate(map,roads,facilities,liveState.tick,population.getTotalPopulation(),guideBudgetReviewed,guideSaved);

    if (!running) {
      if (bridge)
        bridge->complete(state());
      break;
    }
    host.dimensions(windowWidth, windowHeight);
    if (!host.drawable()) {
      performance.suspend();
      suspended = true;
      if (bridge)
        bridge->complete(state());
      if (running)
        host.waitEvents();
      continue;
    }
    if (suspended) {
      liveState.lastTickMs = host.timeMs();
      suspended = false;
    }
    const int visibleTilesX = std::max(1, windowWidth / tilePixels);
    const int visibleTilesY = std::max(1, windowHeight / tilePixels);
    const int maxViewX = std::max(0, mapSize - visibleTilesX);
    const int maxViewY = std::max(0, mapSize - visibleTilesY);
    viewX = std::min(viewX, maxViewX);
    viewY = std::min(viewY, maxViewY);
    viewX = std::max(0, viewX);
    viewY = std::max(0, viewY);

    const uint32_t nowMs = host.timeMs();
    renderer->frameTimeMs =
        bridge && bridge->deterministic ? bridge->animationTime() : nowMs;
    if (!bridge || !bridge->deterministic) {
      const auto previousTickMs=liveState.lastTickMs;
      if (realtimeTickDue(nowMs,liveState.tickIntervalMs,liveState.lastTickMs,
          liveState.paused || showQuitDialog || showSettings || showSaveBrowser)) {
        performance.late((nowMs - previousTickMs) - liveState.tickIntervalMs);
        executeSimulationTick();
      }
    }

    if(protectedSaves && liveState.tick>=lastAutosaveTick && liveState.tick-lastAutosaveTick>=200 && !showQuitDialog && !showSettings && !showSaveBrowser) {
      lastAutosaveTick=liveState.tick; // Retry after another interval, including on failure.
      saveSession(true);
      liveState.lastTickMs=host.timeMs();
    }
    if(liveState.tick<lastAutosaveTick) lastAutosaveTick=liveState.tick;

    cityActivity.refresh(roads,store,liveState.tick);
    cityActivity.advance(renderer->frameTimeMs,liveState.paused || showQuitDialog || showSettings || showSaveBrowser,
                         700.f/float(liveState.tickIntervalMs));
    const auto visibleActivity=cityActivity.actors();
    setDrawColor(renderer, 91, 108, 91, 255);
    clearFrame(renderer);

    if(!toolDragging || !roadToolActive) roadClickStage=0;

    const auto deliveredFacilities = liveState.budgetPolicy.fundedFacilities(facilities);
    const auto& overlayFacilities = (overlayMode == OverlayMode::Zone || overlayMode == OverlayMode::Transit) ? facilities : deliveredFacilities;
    std::unordered_set<Coord, Vec2Hash> burningCoords;
    for (const auto& tile : liveState.disasters.burningTiles) burningCoords.insert(tile.position);
    HotelPlan hoveredHotelPlan;
    liveState.uniqueProgress.observeCurrent(funds, population.getTotalPopulation(),
      static_cast<uint32_t>(population.getTotalPopulation() * std::clamp(liveState.laggedEducationCoverage, 0.f, 1.f)));
    UniqueBuildingPlan hoveredUniquePlan;
    MonumentPlan hoveredMonumentPlan;
    if(portToolActive && portAction==8)
      hoveredMonumentPlan=MonumentTool::plan(map,roads,store,facilities,selectedMonument,tileAtScreen(mouseX,mouseY),funds);
    if (portToolActive && portAction==7)
      hoveredUniquePlan=UniqueBuildingTool::plan(map,roads,store,facilities,liveState.uniqueProgress,
        selectedUnique,tileAtScreen(mouseX,mouseY),funds);
    if (portToolActive && portAction==6 && !showBudgetPanel && !showTransportPanel)
      hoveredHotelPlan=HotelTool::plan(map,roads,facilities,tileAtScreen(mouseX,mouseY),funds);
    PortPlan hoveredPortPlan;
    if (portToolActive && terminalPlacement() && !showBudgetPanel && !showTransportPanel)
      hoveredPortPlan=planTerminalAt(tileAtScreen(mouseX,mouseY));
    const auto previewLock = catalog::lockedReason(liveState.milestones, toolUnlockThreshold());
    if (!previewLock.empty()) {
      if (serviceToolActive) { servicePlan.valid = false; servicePlan.error = previewLock; }
      if (roadToolActive) { roadPlan.valid = false; roadPlan.error = previewLock; }
      if (zoneToolActive) { zonePlan.valid = false; zonePlan.error = previewLock; }
      if (districtToolActive) { districtPlan.valid = false; districtPlan.error = previewLock; }
      if (portToolActive && portAction == 6) { hoveredHotelPlan.valid = false; hoveredHotelPlan.error = previewLock; }
      if (portToolActive && terminalPlacement()) { hoveredPortPlan.valid = false; hoveredPortPlan.error = previewLock; }
    }
    std::unordered_map<uint32_t,const regional::Connection*> portById;
    for (const auto& c:liveState.regionalConnections) if (c.constructed) portById.emplace(c.id,&c);
    const auto& transitMarks = transitOverlayCache.update(roads, liveState.transitRoutes);
    renderer->viewportWidth=windowWidth; renderer->viewportHeight=windowHeight;
    if (threeDimensionalView) {
      drawCity3D(renderer,camera3D(),map,roads,store,overlayFacilities,overlayMode,
                 liveState.routeHeatByTile,liveState.waste.happinessPenalty+liveState.deathcare.happinessPenalty,
                 districts,selectedDistrictId,overlayMode==OverlayMode::Transit ? &transitMarks : nullptr, &liveState.regionalConnections,&scenePicking);
      for(const auto coord:burningCoords) {
        const auto p=camera3D().tileCenter(coord);
        drawFireMarker(renderer,{p.x,p.y},tilePixels);
      }
    } else {
      for (int ty = 0; ty < visibleTilesY; ++ty) {
        for (int tx = 0; tx < visibleTilesX; ++tx) {
          const Coord coord{viewX + tx, viewY + ty};
          if (!map.isValid(coord)) {
            continue;
          }

          const RGB color = tileColor(map, roads, store, coord, overlayMode == OverlayMode::Transit ? OverlayMode::Zone : overlayMode,
                                      overlayFacilities, liveState.routeHeatByTile,
                                      liveState.waste.happinessPenalty +
                                          liveState.deathcare.happinessPenalty);
          setDrawColor(renderer, color.r, color.g, color.b, 255);

          visualizer::Rect rect{tx * tilePixels, ty * tilePixels, tilePixels,
                                tilePixels};
          fillRect(renderer, &rect);

          if (overlayMode == OverlayMode::Zone || overlayMode == OverlayMode::Transit) {
            drawNormalTileDetail(renderer, map, store, facilities, coord,
                                 rect.x, rect.y, tilePixels, &roads);
          }
          const auto port=portById.find(map.getTile(coord).regionalConnectionId);
          if (port!=portById.end() && port->second->kind==regional::Kind::Airport)
            drawAirportTile(renderer,{rect.x,rect.y},tilePixels,tilePixels,false,port->second->enabled,
              coord.x-port->second->origin.x,coord.y-port->second->origin.y);
          else if (port!=portById.end()) drawPortTile(renderer,{rect.x,rect.y},tilePixels,tilePixels,false,
            port->second->kind,port->second->enabled,coord.x==port->second->origin.x);
          if (burningCoords.count(coord) != 0)
            drawFireMarker(renderer, {rect.x + tilePixels / 2, rect.y + tilePixels / 2}, tilePixels);
          if (overlayMode == OverlayMode::Transit && map.getTile(coord).hasRoad)
            drawTransitTile(renderer, transitMarks, coord,
                            {rect.x + tilePixels / 2, rect.y + tilePixels / 2},
                            tilePixels, tilePixels, false);
        }
      }
    }

    if(!threeDimensionalView) for(int level:{-1,0,1}) for(const auto& alignment:roads.alignments())
      if(alignment.elevation==level) drawAlignmentTopDown(renderer,alignment,viewX,viewY,tilePixels,{57,63,70},false,&roads);

    if(threeDimensionalView) drawCityActivity3D(renderer,camera3D(),visibleActivity);
    else drawCityActivityTopDown(renderer,visibleActivity,viewX,viewY,tilePixels);

    if(overlayMode==OverlayMode::Utilities) {
      const auto point=[&](float x,float z) -> ScreenPoint {
        if(threeDimensionalView) return camera3D().worldToScreen({x,.09f,z});
        return {int((x-viewX)*tilePixels),int((z-viewY)*tilePixels)};
      };
      for(int kind:{1,2}) {
        const auto geometry=utilityOverlayGeometry(map,roads,kind==1);
        const float offset=kind==1?-.07f:.07f;
        const RGB color=kind==1?RGB{75,200,255}:RGB{245,150,65};
        setDrawColor(renderer,color.r,color.g,color.b,255);
        for(const auto& segment:geometry.segments) {
          const auto a=point(segment.first.x+offset,segment.first.y+offset);
          const auto b=point(segment.second.x+offset,segment.second.y+offset);
          renderer->line(a.x,a.y,b.x,b.y);renderer->line(a.x+1,a.y,b.x+1,b.y);
        }
        for(const auto p:geometry.junctions) {
          const auto a=point(p.x+offset,p.y+offset);
          drawFilledRect(renderer,a.x-2,a.y-2,4,4,color);
        }
      }
      const auto dims=map.getDimensions();
      for(int y=0;y<dims.y;++y) for(int x=0;x<dims.x;++x) {
        const auto& cell=map.utility({x,y});
        for(int station:{4,5}) {
          if(station==4?!cell.sewageLift:!cell.waterBooster) continue;
          const auto p=point(x+.5f,y+.5f);const bool powered=station==4?cell.liftPowered:cell.boosterPowered;
          const RGB status=powered?RGB{135,250,125}:RGB{255,85,85};
          const int cx=p.x+(cell.sewageLift && cell.waterBooster?(station==4?7:-7):0);
          drawFilledRect(renderer,cx-6,p.y-6,12,12,{25,35,40},255);
          drawRectOutline(renderer,cx-6,p.y-6,12,12,status,255);
          drawText(renderer,cx-3,p.y-5,station==4?"L":"B",status,1);
        }
      }
      const int panelX=std::max(12,windowWidth/2-230);
      drawFilledRect(renderer,panelX,104,460,94,{18,31,40},240);
      drawText(renderer,panelX+8,112,"BLUE WATER - ORANGE SEWER - TRUNKS 100 M3/TICK",{210,235,245},1);
      drawText(renderer,panelX+8,130,"HOMES: GREEN SERVED - RED NO WATER - AMBER SEWAGE",{210,235,245},1);
      drawText(renderer,panelX+8,148,"X TYPE - L LIFT - A BOOST - O SNAP - V REMOVE",{210,235,245},1);
      drawText(renderer,panelX+8,164,map.pipeNetworksEnabled()?"HEAD 20M - LIFT 50 / BOOST 75 M3/T - NEED POWER":"LEGACY ROAD WATER - FIRST PIPE ENABLES NETWORKS",{175,215,225},1);
      const Coord pressureTile=map.isValid(pinnedInspector)?pinnedInspector:tileAtScreen(mouseX,mouseY);
      std::string pressureText="HOVER A PIPE OR PARCEL FOR PRESSURE AND DELIVERY";
      if(map.isValid(pressureTile)) {
        const auto& c=map.utility(pressureTile);std::ostringstream pressure;
        pressure<<std::fixed<<std::setprecision(1)<<"HEAD "<<c.waterPressure<<" M - WATER "<<c.waterDelivered<<"/"<<c.waterDemand<<" M3/T";
        pressureText=pressure.str();
      }
      drawText(renderer,panelX+8,182,pressureText,{175,215,225},1);
    }
    if(overlayMode==OverlayMode::Wind || overlayMode==OverlayMode::WaterCurrent) {
      const auto dims=map.getDimensions();
      for(int z=0;z<dims.y;++z) for(int x=0;x<dims.x;++x) {
        const Coord tile{x,z};const auto& e=map.environment(tile);
        if(overlayMode==OverlayMode::Wind && (x%4 || z%4)) continue;
        if(overlayMode==OverlayMode::WaterCurrent && map.getTile(tile).type!=2) continue;
        const float vx=overlayMode==OverlayMode::Wind ? e.windX : e.currentX,vz=overlayMode==OverlayMode::Wind ? e.windZ : e.currentZ;
        const float norm=std::sqrt(vx*vx+vz*vz);if(norm<.000001f) continue;
        const float dx=vx/norm*.32f,dz=vz/norm*.32f;
        ScreenPoint a,b;
        if(threeDimensionalView) {
          a=camera3D().worldToScreen({x+.5f,.08f,z+.5f});b=camera3D().worldToScreen({x+.5f+dx,.08f,z+.5f+dz});
        } else {
          a={int((x+.5f-viewX)*tilePixels),int((z+.5f-viewY)*tilePixels)};
          b={int((x+.5f+dx-viewX)*tilePixels),int((z+.5f+dz-viewY)*tilePixels)};
        }
        if(a.x<0||a.y<0||a.x>=windowWidth||a.y>=windowHeight) continue;
        const float sx=float(b.x-a.x),sy=float(b.y-a.y),length=std::sqrt(sx*sx+sy*sy);if(length<1) continue;
        setDrawColor(renderer,240,248,232,230);renderer->line(a.x,a.y,b.x,b.y);
        renderer->triangle(float(b.x),float(b.y),b.x-sx/length*4-sy/length*3,b.y-sy/length*4+sx/length*3,
                            b.x-sx/length*4+sy/length*3,b.y-sy/length*4-sx/length*3);
      }
      const auto& e=map.environment();std::ostringstream weather;
      weather<<std::fixed<<std::setprecision(1)<<"WIND "<<std::sqrt(e.windX*e.windX+e.windZ*e.windZ)<<" M/S - W CYCLES WIND/FLOW";
      drawFilledRect(renderer,windowWidth/2-190,104,380,60,{18,31,40},235);
      drawText(renderer,windowWidth/2-182,112,weather.str(),{215,235,240},1);
      drawText(renderer,windowWidth/2-182,132,e.initialized ?
        "SEWAGE BACKLOG " + std::to_string(static_cast<int64_t>(e.sewageBacklog))+" M3" : "ENVIRONMENT INITIALIZES ON NEXT TICK",{215,235,240},1);
      drawText(renderer,windowWidth/2-182,148,overlayMode==OverlayMode::Wind ?
        "BLUE CALM - YELLOW STRONG - ARROWS DOWNWIND" : "BLUE CLEAN - BROWN CONTAMINATED - ARROWS DOWNSTREAM",{175,215,225},1);
    }

    if (selectedDistrictId != 0 &&
        districts.getDistrictConst(selectedDistrictId) == nullptr) {
      selectedDistrictId = 0;
    }
    if (!threeDimensionalView && !districts.getDistricts().empty()) {
      drawDistrictOutlines(renderer, districts, threeDimensionalView,
                           IsometricProjection(2, 2), viewX, viewY, tilePixels,
                           selectedDistrictId);
    }

    if (overlayMode == OverlayMode::Transit && !cleanUiMode && showLegend) {
      const auto& summary = liveState.transitSummary;
      drawFilledRect(renderer, 12, 164, 520, 46, {14, 16, 20}, 220);
      drawText(renderer, 24, 174, "BUS " + std::to_string(summary.busRoutes) +
               " RAIL " + std::to_string(summary.railRoutes) +
               " STOPS " + std::to_string(summary.totalStops), {235, 245, 250}, 1);
      drawText(renderer, 24, 190, "RIDERS " + std::to_string(summary.ridership) +
               " DEMAND " + std::to_string(summary.demand) +
               " CAPACITY " + std::to_string(summary.totalCapacity), {235, 245, 250}, 1);
    }

    const bool mouseOverHud =
        cleanUiMode
            ? (mouseX >= windowWidth - 342 && mouseY >= 12 && mouseY <
                ((liveState.enableDisasters || liveState.disasters.buildingsLostToFire > 0 ||
                  liveState.disasters.buildingsLostToDisaster > 0) ? 166 : 130))
            : (mouseX >= windowWidth - kHudPanelWidth - 12 && mouseY >= 12 &&
               mouseY < 12 + kHudPanelHeight);
    const bool mouseOverLegend = !cleanUiMode && showLegend && mouseX >= 12 &&
                                 mouseX < 532 && mouseY >= 12 && mouseY < (overlayMode == OverlayMode::Transit ? 210 : 158);
    const bool mouseOverPalette =
        paletteHitTest(mouseX, mouseY, windowWidth, windowHeight) !=
        PaletteTool::None;
    const bool mouseOverDistrictPanel =
        !cleanUiMode && selectedDistrictId != 0 &&
        districts.getDistrictConst(selectedDistrictId) != nullptr &&
        pointInDistrictPanel(mouseX, mouseY);
    const bool mouseOverGuide =
        !cleanUiMode && showOnboarding && overGuide(mouseX,mouseY,windowHeight);
    const Coord hoverSelection=threeDimensionalView && !constructionToolActive()
      ? scenePicking.pick(camera3D(),{mouseX,mouseY}) : tileAtScreen(mouseX,mouseY);
    const Coord hoveredTile = map.isValid(pinnedInspector) ? pinnedInspector : hoverSelection;
    const bool inspectMap = !showRegionalPanel && !showTransportPanel && !showBudgetPanel &&
      (map.isValid(pinnedInspector) || (!overRoadBar(mouseX,mouseY) && !mouseOverHud && !mouseOverLegend && !mouseOverPalette && !mouseOverDistrictPanel && !mouseOverGuide &&
        (cleanUiMode || (!overMonumentButton(mouseX,mouseY) && !overUniqueButton(mouseX,mouseY) && !overPortButton(mouseX,mouseY) && !overAirportButton(mouseX,mouseY) && !overHotelButton(mouseX,mouseY) && !overTourismButton(mouseX,mouseY))) && !overPortBanner(mouseX,mouseY))) && map.isValid(hoveredTile);
    if (inspectMap && !portToolActive) {
      if (threeDimensionalView) {
        drawGroundHighlight(renderer,camera3D(),hoveredTile,{255,245,150},90);
      } else {
        const int screenX = (hoveredTile.x - viewX) * tilePixels;
        const int screenY = (hoveredTile.y - viewY) * tilePixels;
        drawRectOutline(renderer, screenX, screenY, tilePixels, tilePixels,
                        {255, 245, 150}, 255);
      }
    }

    if (toolDragging) {
      const bool valid =
          pipeToolActive ? pipePlan.valid : roadToolActive
              ? roadPlan.valid
              : (zoneToolActive ? zonePlan.valid
                                : (districtToolActive ? districtPlan.valid
                                                      : bulldozePlan.valid));
      const std::vector<Coord> &previewTiles =
          pipeToolActive ? pipePlan.tiles : roadToolActive
              ? roadPlan.tiles
              : (zoneToolActive ? zonePlan.tiles
                                : (districtToolActive ? districtPlan.tiles
                                                      : bulldozePlan.tiles));
      const RGB previewColor =
          valid ? (roadToolActive
                       ? RGB{80, 220, 120}
                       : (zoneToolActive
                              ? zoneColor(static_cast<int>(selectedZone))
                              : (districtToolActive
                                     ? (districtPlan.removeId != 0
                                            ? RGB{255, 155, 45}
                                            : districtArchetypeColor(
                                                  selectedArchetype))
                                     : RGB{255, 155, 45})))
                : RGB{235, 75, 75};
      for (const Coord tile : previewTiles) {
        if (threeDimensionalView) {
          drawGroundHighlight(renderer,camera3D(),tile,previewColor,165);
        } else {
          const int screenX = (tile.x - viewX) * tilePixels;
          const int screenY = (tile.y - viewY) * tilePixels;
          drawFilledRect(renderer, screenX, screenY, tilePixels, tilePixels,
                         previewColor, 150);
          drawRectOutline(renderer, screenX, screenY, tilePixels, tilePixels,
                          {245, 245, 245}, 220);
        }
      }
    }

    if (serviceToolActive && servicePlan.hasSite &&
        map.isValid(servicePlan.facility.position)) {
      const Coord tile = servicePlan.facility.position;
      const RGB previewColor = servicePlan.valid
                                   ? serviceFacilityColor(selectedService)
                                   : RGB{235, 75, 75};
      if (threeDimensionalView) {
        drawGroundHighlight(renderer,camera3D(),tile,previewColor,190);
      } else {
        const int screenX = (tile.x - viewX) * tilePixels;
        const int screenY = (tile.y - viewY) * tilePixels;
        drawFilledRect(renderer, screenX, screenY, tilePixels, tilePixels,
                       previewColor, 190);
        drawRectOutline(renderer, screenX, screenY, tilePixels, tilePixels,
                        {255, 255, 255}, 240);
      }
    }

    if (portToolActive && !showBudgetPanel && !showTransportPanel &&
        (cleanUiMode || (!overMonumentButton(mouseX,mouseY) && !overUniqueButton(mouseX,mouseY) && !overPortButton(mouseX,mouseY) && !overAirportButton(mouseX,mouseY) && !overHotelButton(mouseX,mouseY) && !overTourismButton(mouseX,mouseY))) && !overPortBanner(mouseX,mouseY)) {
      const Coord hover=tileAtScreen(mouseX,mouseY);
      if (map.isValid(hover)) {
        std::vector<Coord> tiles;
        bool valid=false;
        if (portAction==8) {
          tiles.push_back(hover);valid=hoveredMonumentPlan.valid;
        } else if (portAction==7) {
          tiles.push_back(hover);valid=hoveredUniquePlan.valid;
        } else if (portAction==6) {
          tiles.push_back(hover);valid=hoveredHotelPlan.valid;
          const auto* hotel=store.getBuilding(map.getTile(hover).buildingId);
          if (hotel && hotel->hotelBeds) valid=true;
        } else if (terminalPlacement()) {
          const auto& plan=hoveredPortPlan;
          tiles=plan.tiles;valid=plan.valid;
        } else {
          const auto id=map.getTile(hover).regionalConnectionId;
          const auto found=portById.find(id);
          if (found!=portById.end()) {
            for (int y=found->second->origin.y;y<found->second->origin.y+found->second->height;++y)
              for (int x=found->second->origin.x;x<found->second->origin.x+found->second->width;++x) tiles.push_back({x,y});
            valid=portAction!=2 || funds>=regional::terminalSpec(found->second->kind)->demolitionCost;
          }
        }
        for (const auto tile:tiles) if (map.isValid(tile)) {
          const RGB color=valid ? RGB{80,220,170} : RGB{235,75,75};
          if (threeDimensionalView) {
            drawGroundHighlight(renderer,camera3D(),tile,color,110);
          } else drawRectOutline(renderer,(tile.x-viewX)*tilePixels,(tile.y-viewY)*tilePixels,tilePixels,tilePixels,color);
        }
      }
    }
    if (!cleanUiMode && showLegend) {
      drawLegendPanel(renderer, overlayMode, windowWidth, windowHeight, mouseX,
                      mouseY);
    }
    if (!cleanUiMode && inspectMap && !portToolActive) {
      const bool burning = std::any_of(liveState.disasters.burningTiles.begin(), liveState.disasters.burningTiles.end(),
        [&](const auto& tile) { return tile.position == hoveredTile; });
      const auto diagnostics = BuildingDiagnostics::evaluate(map,roads,store,hoveredTile,liveState.demand,
        liveState.serviceCache,burning,&liveState.districtGrowthModifiers,&districts);
      const auto residents = population.getTotalPopulation();
      const float joblessness = residents ? static_cast<float>(residents-std::min(residents,population.getTotalEmployed()))/residents : 0.f;
      drawTileInspector(renderer, map, roads, store, deliveredFacilities, hoveredTile,
                        &districts, &diagnostics, joblessness,map.isValid(pinnedInspector), &liveState.waste, &liveState.serviceSummary);
    }
    if (!cleanUiMode) {
      if (const District *selected =
              districts.getDistrictConst(selectedDistrictId)) {
        drawDistrictPanel(renderer, *selected, mouseX, mouseY);
      }
    }

    if(roadToolActive && toolDragging && roadPlan.hasAlignment && !roadPlan.alignment.curves.empty()) {
      const RGB color=roadPlan.valid ? RGB{80,220,235} : RGB{235,75,75};
      if(threeDimensionalView) drawAlignment3D(renderer,camera3D(),roadPlan.alignment,color,true);
      else drawAlignmentTopDown(renderer,roadPlan.alignment,viewX,viewY,tilePixels,color,true);
    }

    std::string activeToolLabel = "NONE";
    if(pipeToolActive) activeToolLabel=std::string(pipeKind==5?"WATER BOOSTER $3000 +$5/T":pipeKind==4?"SEWER LIFT $2500 +$4/T":pipeKind==3?"WATER + SEWER":pipeKind==1?"WATER PIPE":"SEWER PIPE")+(pipeRemove?" / REMOVE":" / LAY")+(pipeSnap?" / SNAP":" / FREE");
    else if (portToolActive) activeToolLabel=portAction==8 ? monuments::spec(selectedMonument)->name :
      portAction==7 ? uniques::spec(selectedUnique)->name :
      portAction==6 ? "HOTEL" : std::string("TERMINAL ")+portActions[portAction];
    else if (roadToolActive) {
      activeToolLabel =
          std::string(roadClassName(selectedRoadClass))+" / "+roadLayouts[roadLayout]+(roadSnap ? " / SNAP / " : " / FREE / ")+roadElevationName(roadElevation);
    } else if (zoneToolActive) {
      activeToolLabel = Zoning::zoneToString(static_cast<int>(selectedZone));
    } else if (bulldozeToolActive) {
      activeToolLabel = std::string("BULLDOZE / ")+roadElevationName(roadElevation);
    } else if (serviceToolActive) {
      activeToolLabel = selectedService == ServiceType::Power
        ? powerFacilityName(selectedPowerSource)
        : (selectedService == ServiceType::Health ? (clinicTool ? "Clinic" : "Hospital") : ServiceSystem::serviceTypeToString(selectedService, surfaceMode(), treatmentMode(), clinicTool));
    } else if (districtToolActive) {
      activeToolLabel = DistrictSystem::archetypeToString(selectedArchetype);
    }
    const auto toolLockReason = catalog::lockedReason(liveState.milestones, toolUnlockThreshold());
    if (!toolLockReason.empty()) activeToolLabel += " LOCKED " + std::to_string(toolUnlockThreshold());
    if (cleanUiMode) {
      drawCompactGameplayHud(renderer, windowWidth, liveState.paused,
                             population.getTotalPopulation(), funds,
                             activeToolLabel, liveState.populationChange,
                             liveState.trafficSummary.freight,
                             &liveState.disasters, liveState.enableDisasters, &liveState.serviceSummary);
    } else {
      drawGameplayHud(renderer, windowWidth, population.getTotalPopulation(),
                      store.getBuildingCount(), funds, activeToolLabel,
                      liveState, population, mouseX, mouseY);
    }
    drawToolPalette(renderer, windowWidth, windowHeight, roadToolActive,
                    zoneToolActive, bulldozeToolActive, serviceToolActive,
                    districtToolActive, mouseX, mouseY,pipeToolActive);
    if (!cleanUiMode && !showRegionalPanel && !showBudgetPanel && !showTransportPanel) {
      const auto uniqueButton=uniqueButtonRect();
      const auto monumentButton=monumentButtonRect();
      drawFilledRect(renderer,monumentButton.x,monumentButton.y,monumentButton.w,monumentButton.h,{35,55,75});
      drawText(renderer,monumentButton.x+4,monumentButton.y+8,"M MONUMENTS",{170,220,255},1);
      drawFilledRect(renderer,uniqueButton.x,uniqueButton.y,uniqueButton.w,uniqueButton.h,{44,56,70});
      drawText(renderer,uniqueButton.x+6,uniqueButton.y+8,"E UNIQUES",{245,220,160},1);
      const auto management=regionalButtonRect();
      const bool bottleneck=!regional::diagnose(liveState.regionalSettlement,liveState.tourism).empty();
      drawFilledRect(renderer,management.x,management.y,management.w,management.h,bottleneck ? RGB{105,66,25} : RGB{28,43,53});
      drawText(renderer,management.x+4,management.y+8,"U CONNECTIONS",{225,240,245},1);
      const auto r=portButtonRect();
      drawFilledRect(renderer,r.x,r.y,r.w,r.h,portToolActive ? RGB{40,100,110} : RGB{28,43,53});
      drawRectOutline(renderer,r.x,r.y,r.w,r.h,{135,170,190});
      drawText(renderer,r.x+8,r.y+8,"V PORTS",{225,240,245},1);
      const auto a=airportButtonRect();
      drawFilledRect(renderer,a.x,a.y,a.w,a.h,portToolActive && portAction==5 ? RGB{40,100,110} : RGB{28,43,53});
      drawRectOutline(renderer,a.x,a.y,a.w,a.h,{135,170,190});
      drawText(renderer,a.x+6,a.y+8,"J AIRPORT",{225,240,245},1);
      const auto h=hotelButtonRect();
      drawFilledRect(renderer,h.x,h.y,h.w,h.h,portToolActive && portAction==6 ? RGB{40,100,110} : RGB{28,43,53});
      drawRectOutline(renderer,h.x,h.y,h.w,h.h,{135,170,190});
      drawText(renderer,h.x+8,h.y+8,"K HOTEL",{225,240,245},1);
      const auto t=tourismButtonRect();
      drawFilledRect(renderer,t.x,t.y,t.w,t.h,liveState.tourism.enabled ? RGB{40,100,110} : RGB{28,43,53});
      drawRectOutline(renderer,t.x,t.y,t.w,t.h,{135,170,190});
      drawText(renderer,t.x+4,t.y+8,liveState.tourism.enabled ? "TOURISM ON" : "TOURISM OFF",{225,240,245},1);
      if (portToolActive && portAction==8) {
        const auto* item=monuments::spec(selectedMonument);
        const int x=14,y=windowHeight-166;
        drawFilledRect(renderer,x,y,windowWidth-x-140,100,{22,29,36},245);
        drawText(renderer,x+8,y+8,std::string(item->name)+" - M CATALOG / ESC CANCEL",{160,220,255},1);
        drawText(renderer,x+8,y+29,"$"+std::to_string(item->cost)+" + $"+std::to_string(item->upkeep)+"/TICK",{245,220,160},1);
        drawText(renderer,x+8,y+50,item->effect,{185,225,205},1);
        drawText(renderer,x+8,y+73,(hoveredMonumentPlan.valid ? std::string("VALID SITE - CLICK TO BUILD") : hoveredMonumentPlan.error).substr(0,static_cast<size_t>((windowWidth-x-156)/8)),{195,220,235},1);
      } else if (portToolActive && portAction==7) {
        const auto* item=uniques::spec(selectedUnique);
        const int x=14,y=windowHeight-166;
        drawFilledRect(renderer,x,y,windowWidth-x-140,100,{22,29,36},245);
        drawText(renderer,x+8,y+8,std::string(item->name)+" - E CATALOG / ESC CANCEL",{245,220,150},1);
        drawText(renderer,x+8,y+29,"$"+std::to_string(item->cost)+" + $"+std::to_string(item->upkeep)+
          "/TICK; LAND VALUE +"+std::to_string(static_cast<int>(item->landValue))+" / RADIUS "+std::to_string(item->radius),{220,225,215},1);
        drawText(renderer,x+8,y+50,hoveredUniquePlan.valid ? "VALID SITE - CLICK TO BUILD" : hoveredUniquePlan.error,
          {195,220,235},1);
        drawText(renderer,x+8,y+73,"ONE OF EACH; BENEFIT NEEDS ROAD, POWER AND WATER",{185,205,215},1);
      } else if (portToolActive && portAction==6) {
        const int x=14, y=windowHeight-166;
        drawFilledRect(renderer,x,y,windowWidth-x-140,100,{14,24,32},245);
        drawText(renderer,x+8,y+7,"HOTEL - K SELECTS - CLICK HOTEL TO OPEN/CLOSE",{150,225,235},1);
        drawText(renderer,x+8,y+24,"$" + std::to_string(HotelTool::kConstructionCost) + "; 32 BEDS/12 JOBS; FEES $2 DAY/$4 STAY; SERVICE $1",{230,215,165},1);
        const auto& travel=liveState.tourism.travel;
        const auto travelInfo=travel.measured ? "LAST TRIPS ROAD "+std::to_string(travel.road)+
          " TRANSIT "+std::to_string(travel.transit)+" WALK "+std::to_string(travel.walking)+
          " UNROUTED "+std::to_string(travel.unrouted) : "VISITOR TRIPS USE TRANSIT AFTER RESIDENTS";
        drawText(renderer,x+8,y+42,travelInfo,{175,200,210},1);
        std::string hotelInfo=hoveredHotelPlan.valid ? "VALID SITE - CLICK TO BUILD" : hoveredHotelPlan.error;
        const auto hover=tileAtScreen(mouseX,mouseY);
        const auto* building=map.isValid(hover) ? store.getBuilding(map.getTile(hover).buildingId) : nullptr;
        if (building && building->hotelBeds) {
          uint32_t guests=0;
          for (const auto& stay:liveState.tourism.state.stays)
            if (stay.hotelId==building->id) guests+=stay.guests;
          hotelInfo=std::string(building->hotelOpen ? "OPEN: " : "CLOSED: ")+std::to_string(guests)+"/"+std::to_string(building->hotelBeds)+
            " BEDS; JOBS/UPKEEP CONTINUE";
        }
        drawText(renderer,x+8,y+61,hotelInfo,{200,220,230},1);
        const auto& visitors=liveState.tourism.report;
        const auto visitorInfo=visitors.tick ? "LAST T"+std::to_string(visitors.tick)+
          " DAY "+std::to_string(visitors.dayArrivals)+" NIGHT "+std::to_string(visitors.overnightArrivals)+
          " STAY "+std::to_string(visitors.staying)+
          " OUT "+std::to_string(visitors.scheduledDepartures+visitors.earlyDepartures)+
          " EARLY "+std::to_string(visitors.earlyDepartures)+" UNMET "+
          std::to_string(visitors.unmetDayTransport+visitors.unmetOvernightTransport+visitors.unmetOvernightBeds) :
          "PARKS ATTRACT VISITORS; 3-TICK STAYS; B BULLDOZES";
        drawText(renderer,x+8,y+79,visitorInfo,{175,205,215},1);
      } else if (portToolActive) {
        const int x=14, y=windowHeight-166;
        drawFilledRect(renderer,x,y,windowWidth-x-140,100,{14,24,32},245);
        drawText(renderer,x+8,y+7,std::string("TERMINAL ")+portActions[portAction]+" - V MANAGES - ESC CANCELS",{150,225,235},1);
        std::string info=portAction==5 ? "$" + std::to_string(catalog::airportCost) + " + $30/TICK; 4X2 LAND; 120 PASSENGERS/TICK"
          : portAction==0 ? "$" + std::to_string(catalog::cargoPortCost) + " + $20/TICK; DESIGN CAPACITY 200 GOODS/TICK"
          : (portAction==1 ? "$" + std::to_string(catalog::passengerTerminalCost) + " + $10/TICK; 60 PASSENGERS; TOURISM CONTROLS ARRIVALS"
          : (portAction==2 ? "REMOVE WHOLE TERMINAL: PORT $500 / AIRPORT $1000; NO REFUND"
          : (portAction==3 ? "CLICK PORT TO ENABLE/DISABLE; DISABLED PORTS HAVE NO UPKEEP"
          : "CLICK TO CYCLE CAPACITY; PORT 200 GOODS/60 PASS; AIRPORT 120 PASS")));
        drawText(renderer,x+8,y+24,info,{230,215,165},1);
        if (portAction==0) drawText(renderer,x+8,y+42,
          "FIRST PORT: DELIVERED TRADE ONLY; REMOVAL KEEPS ROAD LIMIT 100/TICK",{230,215,165},1);
        else drawText(renderer,x+8,y+42,portAction==5 ?
          "UTILITIES EVERY TILE; ROAD BOTH LONG SIDES; TOURISM NEEDS PARK ACCESS" :
          "HOVER A TERMINAL FOR ACCESS AND LAST COMPLETED FLOW",{175,200,210},1);
        const auto hover=tileAtScreen(mouseX,mouseY);
        if (map.isValid(hover)) {
          const auto found=portById.find(map.getTile(hover).regionalConnectionId);
          if (found!=portById.end()) {
            const auto& c=*found->second;
            const auto access=regional::diagnoseOperation(c,map,roads,regional::SeaAccess(map),c.entrance);
            info="ID "+std::to_string(c.id)+" "+regional::accessName(access)+" CAP "+
              std::to_string(c.goodsPerTick ? c.goodsPerTick : c.passengersPerTick)+" UPKEEP $"+
              std::to_string(regional::regionalOperatingCost({c}))+"/TICK";
          } else if (terminalPlacement()) {
            const auto& plan=hoveredPortPlan;
            info=plan.valid ? "VALID SHORE SITE - ROAD GATEWAY LIMITED TO 100 GOODS/TICK AFTER CARGO" : plan.error;
          } else info="SELECT A CONSTRUCTED TERMINAL";
          if (found!=portById.end() && terminalPlacement()) info="OCCUPIED - "+info;
          drawText(renderer,x+8,y+61,info,{200,220,230},1);
          if (found!=portById.end()) {
            const auto& report=liveState.regionalSettlement;
            const auto row=std::find_if(report.allocation.connections.begin(),report.allocation.connections.end(),
              [&](const auto& u){return u.id==found->second->id;});
            if (report.valid && row!=report.allocation.connections.end()) info="LAST T"+
              std::to_string(report.allocation.tick)+" IN "+std::to_string(row->imports)+" OUT "+
              std::to_string(row->exports)+" PASS "+std::to_string(row->passengers)+"/"+
              (row->capacityMeasured ? std::to_string(row->availablePassengers) : "?")+"; UNMET TRADE "+
              std::to_string(static_cast<uint64_t>(report.allocation.unmet.imports)+report.allocation.unmet.exports);
            else info="NO COMPLETED FLOW RECORDED FOR THIS TERMINAL";
            if (found->second->kind==regional::Kind::Airport || found->second->kind==regional::Kind::PassengerTerminal) {
              const auto& visitors=liveState.tourism.report;
              const auto usage=std::find_if(visitors.connections.begin(),visitors.connections.end(),
                [&](const auto& value){return value.id==found->second->id;});
              info=usage!=visitors.connections.end() ? "TOURISM T"+std::to_string(visitors.tick)+
                " ARRIVALS "+std::to_string(usage->day+usage->overnight)+"/"+std::to_string(usage->capacity)+
                " - "+regional::accessName(usage->access) : "NO COMPLETED TOURISM FLOW FOR THIS TERMINAL";
            }
            drawText(renderer,x+8,y+79,info,{175,205,215},1);
          }
        }
      }
    }
    if (!cleanUiMode && showOnboarding && !portToolActive) {
      drawOnboarding(renderer, windowHeight, onboardingStep, &liveState.milestones);
    }

    std::string uiHoverText;
    const PaletteTool hoveredTool =
        paletteHitTest(mouseX, mouseY, windowWidth, windowHeight);
    switch (hoveredTool) {
    case PaletteTool::Pipe:
      uiHoverText="PIPES: X TYPE - L SEWER LIFT - A WATER BOOSTER - O SNAP - V REMOVE";break;
    case PaletteTool::Road:
      uiHoverText =
          "ROAD: A TYPE - L LAYOUT - O SNAP - $" + std::to_string(RoadTool::segmentPrice(selectedRoadClass))+"/NEW SEGMENT";
      break;
    case PaletteTool::Zone:
      uiHoverText = std::string("ZONE ") +
                    Zoning::zoneToString(static_cast<int>(selectedZone)) +
                    ": $" + std::to_string(ZoneTool::costPerTile(selectedZone)) + " PER TILE" +
                    (selectedZone == ZoneType::Park ? " - $2 UPKEEP PER TICK" : " - DRAG TO ZONE EMPTY LAND");
      break;
    case PaletteTool::Bulldoze:
      uiHoverText =
          "BULLDOZER: DRAG TO REMOVE ROADS ZONES BUILDINGS OR SERVICES";
      break;
    case PaletteTool::Service:
      if (selectedService == ServiceType::Power) {
        uiHoverText = powerPlantLabel() + " - V CYCLES SOURCE";
      } else {
        uiHoverText = std::string((selectedService == ServiceType::Health ? (clinicTool ? "Clinic" : "Hospital") : ServiceSystem::serviceTypeToString(selectedService, surfaceMode(), treatmentMode(), clinicTool))) +
            " $" + std::to_string(ServiceTool::constructionCost(selectedService, surfaceMode(), selectedPowerSource, treatmentMode(), clinicTool)) +
            " + $" + std::to_string(ServiceTool::operatingCostPerTick(selectedService, surfaceMode(), selectedPowerSource, treatmentMode(), clinicTool)) + "/TICK";
        if (selectedService == ServiceType::Water || selectedService == ServiceType::Sanitation)
          uiHoverText += selectedService == ServiceType::Sanitation ? " - V INLAND/RAW/TREATED" : " - V INLAND/SHORE";
        else uiHoverText += " - CLICK BESIDE ROAD";
      }
      break;
    case PaletteTool::District:
      uiHoverText = std::string("DISTRICT ") +
                    DistrictSystem::archetypeToString(selectedArchetype) +
                    ": DRAG TO PAINT - CLICK TO SELECT - RIGHT-CLICK TO DELETE";
      break;
    case PaletteTool::None:
    default:
      break;
    }

    if (uiHoverText.empty()) {
      switch (hudHitTest(mouseX, mouseY, windowWidth)) {
      case HudAction::TogglePause:
        uiHoverText = liveState.paused ? "PLAY: RESUME CITY SIMULATION"
                                       : "PAUSE: STOP CITY SIMULATION";
        break;
      case HudAction::Slow:
        uiHoverText = "1X SPEED: ONE TICK ABOUT EVERY 700 MS";
        break;
      case HudAction::Normal:
        uiHoverText = "2X SPEED: ONE TICK ABOUT EVERY 350 MS";
        break;
      case HudAction::Fast:
        uiHoverText = "3X SPEED: ONE TICK ABOUT EVERY 120 MS";
        break;
      case HudAction::Save:
        uiHoverText = "SAVE: WRITE THE CURRENT CITY TO THE DEFAULT SESSION";
        break;
      case HudAction::Load:
        uiHoverText = "LOAD: RESTORE THE DEFAULT SESSION";
        break;
      case HudAction::Transport:
        uiHoverText = "TRANSIT: ROUTE UTILIZATION, BUS FLEETS AND OPERATING COST";
        break;
      case HudAction::Alerts:
        uiHoverText = "ALERTS: MEASURED CITY PROBLEMS AND RELEVANT ACTIONS";
        break;
      case HudAction::Budget:
        uiHoverText = "BUDGET: INSPECT TREASURY FLOWS AND CHANGE CITY TAXES";
        break;
      case HudAction::ToggleDisasters:
        uiHoverText = "DISASTERS: TOGGLE DESTRUCTIVE FIRES EARTHQUAKES AND FLOODS";
        break;
      case HudAction::None:
      default:
        break;
      }
    }

    if (uiHoverText.empty() && !cleanUiMode && selectedDistrictId != 0 &&
        districts.getDistrictConst(selectedDistrictId) != nullptr) {
      switch (districtPanelHitTest(mouseX, mouseY)) {
      case DistrictPanelAction::CycleArchetype:
        uiHoverText =
            "ARCH: CYCLE GENERAL INDUSTRIAL TECH HUB FOR THIS DISTRICT";
        break;
      case DistrictPanelAction::ToggleCap:
        uiHoverText =
            districts.getDistrictConst(selectedDistrictId)->serviceBudgetCap < 0
                ? "STARVE: CAP SERVICE BUDGET SO THIS DISTRICT GROWS SLOWER"
                : "FUND: REMOVE THE SERVICE BUDGET CAP";
        break;
      case DistrictPanelAction::CycleHeight:
        uiHoverText = liveState.milestones.unlocks(catalog::heightCaps) ?
            "HEIGHT: CYCLE UNCAPPED 1X 2X 4X 8X 16X 32X 64X REDEVELOPMENT CAP" :
            catalog::lockedReason(liveState.milestones, catalog::heightCaps);
        break;
      case DistrictPanelAction::None:
      default:
        break;
      }
    }

    if (uiHoverText.empty() && showLegend) {
      OverlayMode hoveredOverlay = overlayMode;
      if (overlayHitTest(mouseX, mouseY, hoveredOverlay)) {
        switch (hoveredOverlay) {
        case OverlayMode::Zone:
          uiHoverText = "ZONE OVERLAY: ZONING BUILDINGS ROADS AND TERRAIN";
          break;
        case OverlayMode::LandValue:
          uiHoverText = "LAND VALUE OVERLAY: LOW TO HIGH PROPERTY VALUE";
          break;
        case OverlayMode::Pollution:
          uiHoverText = "POLLUTION OVERLAY: CLEAN TO POLLUTED LAND";
          break;
        case OverlayMode::ServiceCoverage:
          uiHoverText = "SERVICE OVERLAY: ROAD-REACHABLE CIVIC COVERAGE";
          break;
        case OverlayMode::TrafficCongestion:
          uiHoverText = "TRAFFIC OVERLAY: LOW TO HIGH ROAD CONGESTION";
          break;
        case OverlayMode::Demand:
          uiHoverText = "DEMAND OVERLAY: DEVELOPMENT PRESSURE ON ZONED LAND";
          break;
        case OverlayMode::Happiness:
          uiHoverText = "HAPPINESS OVERLAY: LOCAL QUALITY OF LIFE";
          break;
        case OverlayMode::Transit:
          uiHoverText = "TRANSIT: CYAN BUS GOLD RAIL WHITE STOP MARKERS";
          break;
        case OverlayMode::RouteHeatmap:
          uiHoverText = "ROUTE HEAT OVERLAY: MOST USED COMMUTE EDGES";
          break;
        default:
          break;
        }
      }
    }
    if (uiHoverText.empty() && serviceToolActive && surfaceMode() && servicePlan.valid) {
      uiHoverText = selectedService == ServiceType::Water
        ? "INTAKE CLEAN SOURCE " + std::to_string(static_cast<int>(100 * ServiceSystem::intakeCleanFraction(
            roads, liveState.budgetPolicy.fundedFacilities(facilities), servicePlan.facility.position))) + "% - KEEP AWAY FROM RAW OUTLETS"
        : (treatmentMode() ? "TREATED SEWAGE - NO INTAKE CONTAMINATION; REPLACES RAW OUTLETS"
                           : "RAW SEWAGE - NEARBY INTAKES LOSE CLEAN WATER SUPPLY");
    }
    if((roadToolActive || bulldozeToolActive) && !showBudgetPanel && !showTransportPanel && !showRegionalPanel && !showQuitDialog) {
      const auto bar=roadBar();
      drawFilledRect(renderer,bar.x,bar.y,bar.w,bar.h,{22,31,38},245);
      const std::array<std::string,5> labels{{roadToolActive ? std::string("A ")+roadClassName(selectedRoadClass) : "BULLDOZE",
        roadToolActive ? std::string("L ")+roadLayouts[roadLayout] : "SELECT AREA",
        roadToolActive ? (roadSnap ? "O SNAP ON" : "O FREEFORM") : "PAGE UP/DOWN",roadElevationName(roadElevation),"CANCEL"}};
      for(int i=0;i<5;++i) {
        drawRectOutline(renderer,bar.x+i*124,bar.y,124,25,{100,150,165},255);
        drawText(renderer,bar.x+i*124+5,bar.y+7,labels[static_cast<size_t>(i)],{210,230,235},1);
      }
      const std::string hint=bulldozeToolActive ? "REMOVE ONLY THE SELECTED ROAD LEVEL - PAGE UP/DOWN CHANGES LEVEL" : roadElevation!=0 ?
        (selectedRoadClass==RoadClass::Ramp && roadElevation==1 ? "CLICK HIGHWAY DECK AND GROUND - FLOW START TO END - MIN 12 SEGMENTS" :
         "GROUND APPROACHES AT BOTH ENDS - AT LEAST 12 SEGMENTS - PGUP/PGDN LEVEL") : roadLayout==0 ? "DRAG TO BUILD GRID ROADS" : roadLayout==3 ?
        "CLICK CENTER, THEN RADIUS - CLOCKWISE TRAFFIC" : roadLayout==2 ?
        "CLICK START, CONTROL POINT, END - RAMPS FLOW START TO END" : "CLICK START, THEN END - RAMPS FLOW START TO END";
      drawText(renderer,bar.x+6,bar.y+32,hint,{170,205,215},1);
    }
    drawUiTooltip(renderer, mouseX, mouseY, windowWidth, windowHeight,
                  uiHoverText);

    std::string placementWarning;
    if (toolDragging) {
      if(pipeToolActive && !pipePlan.valid) placementWarning=pipePlan.error;
      else if (roadToolActive && !roadPlan.valid) {
        placementWarning = roadPlan.error;
      } else if (zoneToolActive && !zonePlan.valid) {
        placementWarning = zonePlan.error;
      } else if (bulldozeToolActive && !bulldozePlan.valid) {
        placementWarning = bulldozePlan.error;
      } else if (districtToolActive && !districtPlan.valid) {
        placementWarning = districtPlan.error;
      }
    } else if (uiHoverText.empty() && serviceToolActive &&
               servicePlan.hasSite && !servicePlan.valid) {
      placementWarning = servicePlan.error;
    }
    drawPlacementWarning(renderer, mouseX, mouseY, windowWidth, windowHeight,
                         placementWarning);
    drawToast(renderer, windowWidth, toast, nowMs);

    if (nowMs - lastHudRefreshMs >= 250) {
      const std::string hudTitle = makeHudTitle(
          roads, store, population, liveState, tilePixels, viewX, viewY,
          overlayMode, liveState.routeFilter, roadToolActive, roadPlan,
          zoneToolActive, selectedZone, zonePlan, bulldozeToolActive,
          bulldozePlan, serviceToolActive, selectedService, servicePlan,
          districtToolActive, selectedArchetype, districtPlan, funds);
      host.title(hudTitle);
      lastHudRefreshMs = nowMs;
    }

    const auto bondViewForDraw = bondView();
    if (showBudgetPanel)
      drawBudgetPanel(renderer, windowWidth, windowHeight, liveState.budgetPolicy,
                      budgetPreview(), liveState.treasuryLedger, funds,
                      liveState.treasuryDebt, mouseX, mouseY, budgetServices,
                      liveState.budgetPolicy.serviceCosts(facilities), BudgetPolicy::coverage(liveState.serviceSummary, garbageCollected()), budgetTrends, liveState.history, budgetAlerts, liveState.alerts,budgetFocus,inspectedTrendTick,&facilities,&bondViewForDraw,&liveState.serviceSummary);
    if (showTransportPanel)
      drawTransportPanel(renderer,windowWidth,windowHeight,liveState.transitRoutes,selectedTransitRoute,
        liveState.transitReport,routePeak(selectedTransitRoute).first,
        liveState.transitRoutes.empty() ? 0 : static_cast<int>(std::count_if(
          liveState.transitRoutes[std::min(selectedTransitRoute,liveState.transitRoutes.size()-1)].stops.begin(),
          liveState.transitRoutes[std::min(selectedTransitRoute,liveState.transitRoutes.size()-1)].stops.end(),
          [&](Coord stop){return roads.getNode(stop)!=nullptr;})),transportFocus);
    if (showRegionalPanel) {
      uint64_t beds=0;
      for (const auto& entry:store.getBuildings())
        if (entry.second.hotelOpen) beds+=entry.second.hotelBeds;
      drawRegionalPanel(renderer,windowWidth,windowHeight,liveState.regionalConnections,
        selectedRegionalTerminal,liveState.regionalSettlement,liveState.tourism,beds,
        regional::regionalOperatingCost(liveState.regionalConnections),liveState.regionalLogisticsEnabled,regionalFocus,
        managedHotels(store,liveState.tourism.state),regionalHotelTab,selectedRegionalHotel,selectedRegionalAlert);
    }
    if (showUniquePanel) {
      if(monumentCatalog) drawMonumentCatalog(renderer,windowWidth,windowHeight,store,roads,selectedMonument);
      else drawUniqueCatalog(renderer,windowWidth,windowHeight,liveState.uniqueProgress,store,selectedUnique);
    }
    const auto settingsRect=settingsShortcut();
    drawFilledRect(renderer,settingsRect.x,settingsRect.y,settingsRect.w,settingsRect.h,{34,48,60},245);
    drawText(renderer,settingsRect.x+8,settingsRect.y+14,"F10 SETTINGS",{220,235,245},1);
    const auto savesRect=savesShortcut();
    drawFilledRect(renderer,savesRect.x,savesRect.y,savesRect.w,savesRect.h,{34,48,60},245);
    drawText(renderer,savesRect.x+8,savesRect.y+14,"F11 SAVES",{220,235,245},1);
    if(showSaveBrowser) drawSaveBrowser(renderer,windowWidth,windowHeight,saveBrowser,true);
    if(showSettings) drawSettings(renderer,windowWidth,windowHeight,pendingPreferences,settingsHelp,settingsStatus);
    if (showQuitDialog) {
      drawQuitDialog(renderer, windowWidth, windowHeight, mouseX, mouseY,
                     sessionDirty);
    }

    const bool presented =
        gpu.present(*renderer, bridge ? bridge->capturePath : "");
    if (presented) performance.present(liveState.tick, liveState.tickIntervalMs,
        population.getTotalPopulation(), windowWidth, windowHeight,
        liveState.paused || showQuitDialog || showSettings || showSaveBrowser);
    if (bridge && presented) {
      ++bridge->frame;
      bridge->complete(state());
    }
  }

  return 0;
}
