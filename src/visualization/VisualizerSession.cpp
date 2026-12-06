#include "src/visualization/SaveBrowser.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "src/visualization/DrawList.hpp"

#include "src/entities/EntityStore.hpp"
#include "src/entities/PopulationStore.hpp"
#include "src/gameplay/BulldozeTool.hpp"
#include "src/gameplay/RoadTool.hpp"
#include "src/gameplay/ServiceTool.hpp"
#include "src/gameplay/TreasurySystem.hpp"
#include "src/gameplay/ZoneTool.hpp"
#include "src/networks/RoadNetwork.hpp"
#include "src/persistence/GameplaySessionSystem.hpp"
#include "src/core/ThreadPool.hpp"
#include "src/systems/CitySimSupport.hpp"
#include "src/systems/CitySimulator.hpp"
#include "src/systems/PlayableCityTick.hpp"
#include "src/systems/EconomySystem.hpp"
#include "src/systems/DeathcareSystem.hpp"
#include "src/systems/GrowthSystem.hpp"
#include "src/systems/PopulationSystem.hpp"
#include "src/systems/ServiceSystem.hpp"
#include "src/systems/TrafficSystem.hpp"
#include "src/systems/WasteSystem.hpp"
#include "src/visualization/IsometricProjection.hpp"
#include "src/world/CityMap.hpp"
#include "src/world/TerrainGenerator.hpp"
#include "src/world/Zoning.hpp"

#include "src/visualization/VisualizerSession.hpp"
#include "src/playtest/PlaytestBridge.hpp"
#include "src/visualization/VisualizerOverlay.hpp"
#include "src/visualization/VisualizerRender.hpp"
#include "src/visualization/VisualizerHud.hpp"

#include "src/visualization/WindowHost.hpp"
#include "src/visualization/VulkanRenderer.hpp"

namespace visualizer {

namespace {

PlayableCityTickState captureTickState(LiveSimulationState& liveState) {
  PlayableCityTickState tickState;
  tickState.tick = liveState.tick;
  tickState.budgetPolicy = liveState.budgetPolicy;
  tickState.treasuryLedger = liveState.treasuryLedger;
  tickState.history = liveState.history;
  tickState.milestones = liveState.milestones;
  tickState.uniqueProgress = liveState.uniqueProgress;
  tickState.alerts = liveState.alerts;
  tickState.regionalConnections = liveState.regionalConnections;
  tickState.regionalSettlement = liveState.regionalSettlement;
  tickState.tourism = liveState.tourism;
  tickState.regionalLogisticsEnabled = liveState.regionalLogisticsEnabled;
  tickState.transitReport = liveState.transitReport;
  tickState.populationTarget = liveState.populationTarget;
  tickState.migrationConditions = liveState.migrationConditions;
  tickState.populationChange = liveState.populationChange;
  tickState.deathcareState = liveState.deathcareState;
  tickState.demand = liveState.demand;
  tickState.trafficSummary = liveState.trafficSummary;
  tickState.freightRouteCache = std::move(liveState.freightRouteCache);
  tickState.serviceSummary = liveState.serviceSummary;
  tickState.serviceCache = std::move(liveState.serviceCache);
  tickState.waste = liveState.waste;
  tickState.deathcare = liveState.deathcare;
  tickState.economy = liveState.economy;
  tickState.illnessRate = liveState.illnessRate;
  tickState.crimeRate = liveState.crimeRate;
  tickState.laggedEducationCoverage = liveState.laggedEducationCoverage;
  tickState.disasters = std::move(liveState.disasters);
  tickState.treasuryRevenue = liveState.treasuryRevenue;
  tickState.treasuryExpenses = liveState.treasuryExpenses;
  tickState.treasuryNet = liveState.treasuryNet;
  tickState.treasuryShortfall = liveState.treasuryShortfall;
  tickState.treasuryDebt = liveState.treasuryDebt;
  tickState.treasuryDebtIssued = liveState.treasuryDebtIssued;
  tickState.treasuryDebtRepaid = liveState.treasuryDebtRepaid;
  tickState.treasuryInterestCharged = liveState.treasuryInterestCharged;
  tickState.treasuryInterestRemainder = liveState.treasuryInterestRemainder;
  tickState.bond = liveState.bond;
  tickState.lowFunds = liveState.lowFunds;
  tickState.bankrupt = liveState.bankrupt;
  tickState.transitRoutes = std::move(liveState.transitRoutes);
  tickState.transitCache = std::move(liveState.transitCache);
  tickState.transitSummary = liveState.transitSummary;
  tickState.districtGrowthModifiers = liveState.districtGrowthModifiers;
  return tickState;
}

void restoreTickState(LiveSimulationState& liveState, PlayableCityTickState& tickState) {
  liveState.tick = tickState.tick;
  liveState.budgetPolicy = tickState.budgetPolicy;
  liveState.treasuryLedger = tickState.treasuryLedger;
  liveState.history = tickState.history;
  liveState.milestones = tickState.milestones;
  liveState.uniqueProgress = tickState.uniqueProgress;
  liveState.alerts = tickState.alerts;
  liveState.regionalConnections = tickState.regionalConnections;
  liveState.regionalSettlement = tickState.regionalSettlement;
  liveState.tourism = tickState.tourism;
  liveState.regionalLogisticsEnabled = tickState.regionalLogisticsEnabled;
  liveState.transitReport = tickState.transitReport;
  liveState.populationTarget = tickState.populationTarget;
  liveState.migrationConditions = tickState.migrationConditions;
  liveState.populationChange = tickState.populationChange;
  liveState.deathcareState = tickState.deathcareState;
  liveState.demand = tickState.demand;
  liveState.trafficSummary = tickState.trafficSummary;
  liveState.freightRouteCache = std::move(tickState.freightRouteCache);
  liveState.serviceSummary = tickState.serviceSummary;
  liveState.serviceCache = std::move(tickState.serviceCache);
  liveState.waste = tickState.waste;
  liveState.deathcare = tickState.deathcare;
  liveState.economy = tickState.economy;
  liveState.illnessRate = tickState.illnessRate;
  liveState.crimeRate = tickState.crimeRate;
  liveState.laggedEducationCoverage = tickState.laggedEducationCoverage;
  liveState.disasters = std::move(tickState.disasters);
  liveState.treasuryRevenue = tickState.treasuryRevenue;
  liveState.treasuryExpenses = tickState.treasuryExpenses;
  liveState.treasuryNet = tickState.treasuryNet;
  liveState.treasuryShortfall = tickState.treasuryShortfall;
  liveState.treasuryDebt = tickState.treasuryDebt;
  liveState.treasuryDebtIssued = tickState.treasuryDebtIssued;
  liveState.treasuryDebtRepaid = tickState.treasuryDebtRepaid;
  liveState.treasuryInterestCharged = tickState.treasuryInterestCharged;
  liveState.treasuryInterestRemainder = tickState.treasuryInterestRemainder;
  liveState.bond = tickState.bond;
  liveState.lowFunds = tickState.lowFunds;
  liveState.bankrupt = tickState.bankrupt;
  liveState.transitRoutes = std::move(tickState.transitRoutes);
  liveState.transitCache = std::move(tickState.transitCache);
  liveState.transitSummary = tickState.transitSummary;
  liveState.districtGrowthModifiers = std::move(tickState.districtGrowthModifiers);
}

}  // namespace

void projectTreasuryHud(LiveSimulationState& liveState, const std::vector<ServiceFacility>& facilities) {
  const auto serviceOperatingCosts = liveState.budgetPolicy.serviceCost(facilities) + TransitSystem::operatingCost(liveState.transitRoutes) + regional::regionalOperatingCost(liveState.regionalConnections);
  liveState.treasuryExpenses = static_cast<int64_t>(std::llround(
    static_cast<double>(liveState.economy.totalExpenses) * 0.01)) + serviceOperatingCosts + liveState.tourism.accounting.services;
}

void updatePlayableUtilityConnectivity(
  CityMap& map,
  const RoadNetwork& roads,
  const EntityStore& store,
  const std::vector<ServiceFacility>& facilities
) {
  updateUtilityConnectivityFromFacilities(map, roads, store, facilities);
}

void refreshLiveDerivedState(CityMap &map, RoadNetwork &roads,
                             EntityStore &store, PopulationStore &population,
                             const std::vector<ServiceFacility> &facilities,
                             LiveSimulationState &liveState, uint32_t seed,
                             bool reallocPopulation, bool runTraffic,
                             bool preserveCheckpoint) {
  PlayableCityTickState tickState = captureTickState(liveState);
  DerivedCityRefreshOptions options;
  options.reallocPopulation = reallocPopulation;
  options.preserveCheckpoint = preserveCheckpoint;
  options.runTraffic = runTraffic;
  options.enableTransit = true;
  options.placeTransit = false;
  options.updateLandValues = true;
  options.seed = seed + liveState.simulationSeed - 98765u;
  options.transitStopCoverageRadius = std::max(8, liveState.autonomousGridSpacing * 3);
  refreshDerivedCityState(map, roads, store, population, facilities, tickState, options);
  restoreTickState(liveState, tickState);
  projectTreasuryHud(liveState, facilities);
}

void runAutonomousGrowthStep(
  CityMap& map,
  RoadNetwork& roads,
  EntityStore& store,
  PopulationStore& population,
  std::vector<ServiceFacility>& facilities,
  const DistrictSystem& districts,
  LiveSimulationState& liveState
) {
  liveState.demand = (store.getBuildingCount() > 0 || population.getTotalPopulation() > 0)
    ? CitySimulator::evaluateDemand(store, population)
    : Zoning::calculateDemand(1000u + liveState.tick * 17u);

  static thread_local ThreadPool pool(std::max(1u, std::thread::hardware_concurrency() > 0
    ? std::thread::hardware_concurrency() - 1 : 2u));

  city_sim::ConstructionOptions constructionOpts;
  constructionOpts.gridSpacing = liveState.autonomousGridSpacing;
  constructionOpts.placeFacilities = true;
  constructionOpts.includeUtilities = true;
  constructionOpts.includeWasteDeathcare = true;
  constructionOpts.districts = &districts;
  // Transit is placed inside playableCityTick; skip a second placement here.
  city_sim::expandConstruction(
    map, roads, store, population, facilities, liveState.transitRoutes,
    liveState.construction, pool, liveState.demand, constructionOpts
  );
}

void runSimulationTick(
  CityMap& map,
  RoadNetwork& roads,
  EntityStore& store,
  PopulationStore& population,
  std::vector<ServiceFacility>& facilities,
  DistrictSystem& districts,
  LiveSimulationState& liveState,
  int64_t& funds
) {
  if (liveState.autonomousGrowth) {
    runAutonomousGrowthStep(map, roads, store, population, facilities, districts, liveState);
  }

  PlayableCityTickState tickState = captureTickState(liveState);

  PlayableCityTickOptions options;
  options.enableDisasters = liveState.enableDisasters;
  options.growthChance = 0.18f;
  options.requireUtilities = true;
  options.treasuryTickScale = 0.01;
  options.baseSeed = 1000u + liveState.simulationSeed - 98765u;
  options.enableTransit = true;
  options.transitCapacityMultiplier = 1.0f;
  options.transitStopCoverageRadius = std::max(8, liveState.autonomousGridSpacing * 3);
  options.districts = &districts;

  playableCityTick(map, roads, store, population, facilities, tickState, funds, options);

  if (liveState.autonomousGrowth) {
    city_sim::applyEmptyZonedDelta(
      liveState.construction,
      static_cast<int64_t>(tickState.buildingsDemolished)
        - static_cast<int64_t>(tickState.buildingsSpawned));
  }

  restoreTickState(liveState, tickState);
  refreshRouteHeat(store, population, roads, liveState, 1000u + ((liveState.tick - 1) * 31u) + 3u);
}

void captureSessionDistricts(const DistrictSystem& districts, GameplaySessionState& session) {
  session.districts.clear();
  for (const District& district : districts.getDistricts()) {
    GameplaySessionState::DistrictRecord record;
    record.name = district.name;
    record.x1 = district.minCorner.x;
    record.y1 = district.minCorner.y;
    record.x2 = district.maxCorner.x;
    record.y2 = district.maxCorner.y;
    record.archetype = static_cast<int>(district.archetype);
    record.serviceBudgetCap = district.serviceBudgetCap;
    record.heightCap = district.heightCap;
    session.districts.push_back(std::move(record));
  }
}

void applySessionDistricts(DistrictSystem& districts, const GameplaySessionState& session) {
  districts.clearDistricts();
  for (const auto& record : session.districts) {
    DistrictArchetype archetype = DistrictArchetype::General;
    if (record.archetype == static_cast<int>(DistrictArchetype::Industrial)) {
      archetype = DistrictArchetype::Industrial;
    } else if (record.archetype == static_cast<int>(DistrictArchetype::TechHub)) {
      archetype = DistrictArchetype::TechHub;
    }
    const std::string name = record.name.empty() ? "DISTRICT" : record.name;
    const DistrictId id = districts.createDistrict(
      name, {record.x1, record.y1}, {record.x2, record.y2});
    if (id != 0) {
      districts.setDistrictArchetype(id, archetype);
      districts.setDistrictServiceBudgetCap(id, record.serviceBudgetCap);
      districts.setDistrictHeightCap(id, record.heightCap);
    }
  }
}

[[maybe_unused]] bool seedScenario(CityMap& map, RoadNetwork& roads, EntityStore& store, PopulationStore& population) {
  const glm::ivec2 dims = map.getDimensions();
  if (dims.x < 8 || dims.y < 8) {
    return false;
  }

  Zoning::applyZoneRect(map, {2, 2}, {dims.x / 2 - 1, dims.y - 3}, ZoneType::Residential);
  Zoning::applyZoneRect(map, {dims.x / 2 + 1, 2}, {dims.x - 3, dims.y / 2}, ZoneType::Commercial);
  Zoning::applyZoneRect(map, {dims.x / 2 + 1, dims.y / 2 + 1}, {dims.x - 3, dims.y - 3}, ZoneType::Industrial);

  const int midY = dims.y / 2;
  for (int x = 2; x < dims.x - 2; ++x) {
    map.getTile({x, midY}).type = 0;
    map.getTile({x + 1, midY}).type = 0;
    roads.buildRoad({x, midY}, {x + 1, midY});
  }

  const int midX = dims.x / 2;
  for (int y = 2; y < dims.y - 2; ++y) {
    map.getTile({midX, y}).type = 0;
    map.getTile({midX, y + 1}).type = 0;
    roads.buildRoad({midX, y}, {midX, y + 1});
  }

  roads.updateConnectivity({midX, midY});

  constexpr uint32_t seed = 42;
  for (int i = 0; i < 12; ++i) {
    const ZoneDemand demand = Zoning::calculateDemand(seed + static_cast<uint32_t>(i));
    GrowthSystem::runStep(map, store, demand, seed + static_cast<uint32_t>(i), 0.45f);
  }

  // Seed guaranteed commute-capable buildings directly on the road spine for live traffic overlays.
  const int maxOffset = std::max(2, std::min(midX, midY) - 2);
  const int resOffset = std::min(8, maxOffset);
  const int comOffset = std::min(10, maxOffset);
  const int indOffset = std::min(16, maxOffset);
  const std::array<Coord, 6> buildingSites = {{
    {midX, midY - resOffset}, {midX, midY + resOffset},
    {midX - comOffset, midY}, {midX + comOffset, midY},
    {midX - indOffset, midY}, {midX + indOffset, midY}
  }};
  for (const Coord site : buildingSites) {
    map.getTile(site).type = 0;
  }
  const EntityId resA = store.createBuilding(BuildingType::Residential, buildingSites[0], 90);
  const EntityId resB = store.createBuilding(BuildingType::Residential, buildingSites[1], 75);
  const EntityId comA = store.createBuilding(BuildingType::Commercial, buildingSites[2], 80);
  const EntityId comB = store.createBuilding(BuildingType::Commercial, buildingSites[3], 60);
  const EntityId indA = store.createBuilding(BuildingType::Industrial, buildingSites[4], 70);
  const EntityId indB = store.createBuilding(BuildingType::Industrial, buildingSites[5], 85);

  const std::array<EntityId, 6> buildingIds = {resA, resB, comA, comB, indA, indB};
  for (size_t i = 0; i < buildingSites.size(); ++i) {
    map.getTile(buildingSites[i]).buildingId = buildingIds[i];
  }

  // Add deterministic land value and pollution gradients so overlays show meaningful variation.
  for (int y = 0; y < dims.y; ++y) {
    for (int x = 0; x < dims.x; ++x) {
      const float distX = static_cast<float>(std::abs(x - midX));
      const float distY = static_cast<float>(std::abs(y - midY));
      map.landValue({x, y}) = std::max(40.0f, 190.0f - (distX * 2.0f) - (distY * 1.25f));

      if (x > midX && y > midY) {
        map.pollution({x, y}) = std::min(1.0f, 0.1f + ((distX + distY) / 64.0f));
      } else {
        map.pollution({x, y}) = std::max(0.0f, 0.05f - ((distX + distY) / 128.0f));
      }
    }
  }

  PopulationSystem::allocate(store, population, 480, seed + 99u);
  TrafficSystem::simulateCommutes(store, population, roads, seed + 211u);

  return true;
}

[[maybe_unused]] std::vector<ServiceFacility> seedServiceFacilities(const CityMap& map) {
  const glm::ivec2 dims = map.getDimensions();
  const int midX = dims.x / 2;
  const int midY = dims.y / 2;

  std::vector<ServiceFacility> facilities;
  facilities.push_back(ServiceFacility{ServiceType::Fire, {midX - 6, midY}, 16, 1.0f});
  facilities.push_back(ServiceFacility{ServiceType::Police, {midX + 6, midY}, 14, 1.0f});
  facilities.push_back(ServiceFacility{ServiceType::Health, {midX, midY - 10}, 18, 1.0f});
  facilities.push_back(ServiceFacility{ServiceType::Education, {midX, midY + 10}, 20, 1.0f});
  return facilities;
}

bool pointInRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h;
}

StartScreenResult runStartScreen(WindowHost& host, VulkanRenderer& gpu, DrawList* renderer, int windowWidth, int windowHeight, PlaytestBridge* bridge) {
  (void)windowHeight;
  StartScreenResult result;
  const std::array<int, 3> sizes = {32, 64, 96};
  int mouseX = 0;
  int mouseY = 0;
  bool choosing = true;
  bool startFramePresented = false;
  bool showSaves=false;
  SaveBrowser browser;
  GameSaveStore saves(bridge?std::filesystem::current_path()/"player-saves":GameSaveStore::defaultRoot());
  while (choosing) {
    if (bridge) {
      if (bridge->disconnected()) { result.quit=true; break; }
      bridge->begin(host, [&](const std::string& command, const Json& args) -> Json {
        if (command == "status" || command == "diagnostics") return {{"capabilities",playtestCapabilities()}};
        if (command == "inspect") {
          const auto section=args.value("section","summary");
          if(section!="summary" && section!="ui") throw std::runtime_error("City inspection requires gameplay");
          Json controls=Json::array();
          auto rect=[&](const std::string& name,int x,int y,int w,int h) {controls.push_back({{"name",name},{"x",x},{"y",y},{"width",w},{"height",h}});};
          Json saveRows=Json::array();
          for(const auto& row:browser.rows) saveRows.push_back({{"name",row.name},{"backup",row.backup},{"tick",row.tick},{"width",row.width},{"height",row.height},{"valid",row.valid}});
          if(showSaves) {
            for(int i:{0,1,3,4,7}) {
              const char* names[]={"saves_close","saves_load","saves_save","saves_previous","saves_next","saves_clear","saves_name","saves_refresh"};
              const auto r=SaveBrowser::control(i,windowWidth,windowHeight);rect(names[i],r.x,r.y,r.w,r.h);
            }
            for(int i=0;i<SaveBrowser::pageSize && browser.page*SaveBrowser::pageSize+i<int(browser.rows.size());++i) {
              const auto r=SaveBrowser::control(100+i,windowWidth,windowHeight);rect("saves_row_"+std::to_string(i),r.x,r.y,r.w,r.h);
            }
            return {{"controls",controls},{"save_browser",true},{"save_rows",saveRows},{"save_browser_page",browser.page},{"save_browser_status",browser.status}};
          }
          rect("saves",windowWidth/2-110,565,220,32);
          rect("new",windowWidth/2-220,500,200,54);rect("load",windowWidth/2+20,500,200,54);
          rect("terrain",windowWidth/2-130,444,260,38);
          for(int i=0;i<3;++i) rect("size_"+std::to_string(sizes[static_cast<size_t>(i)]),windowWidth/2-190+i*130,380,110,44);
          return {{"controls",controls},{"selected_map_size",result.mapSize},{"terrain",result.generateTerrain}};
        }
        if (command == "stop") { result.quit=true; choosing=false; return Json::object(); }
        if(showSaves && command=="city") throw std::runtime_error("Close save browser before gameplay commands");
        if (command == "city" && (args.at("action") == "new" || args.at("action") == "load")) {
          const int size=args.value("size",64);
          if(size!=32 && size!=64 && size!=96) throw std::runtime_error("Map size must be 32, 64, or 96");
          result.mapSize=size;
          result.generateTerrain=args.value("terrain",false);
          result.starterHighway=args.value("starter_highway",false);
          result.loadSession=args.at("action")=="load";
          choosing=false;
          return Json::object();
        }
        throw std::runtime_error("Command requires gameplay; use city new/load or start-screen input");
      });
    }
    host.dimensions(windowWidth, windowHeight);
    renderer->frameTimeMs = bridge && bridge->deterministic ? bridge->animationTime() : host.timeMs();
    Rect newButton{windowWidth / 2 - 220, 500, 200, 54};
    Rect loadButton{windowWidth / 2 + 20, 500, 200, 54};
    InputEvent event;
    while (host.pollEvent(event)) {
      host.dimensions(windowWidth, windowHeight);
      newButton = {windowWidth / 2 - 220, 500, 200, 54};
      loadButton = {windowWidth / 2 + 20, 500, 200, 54};
      if (event.type == EventType::MouseMotion) {
        mouseX = event.motion.x;
        mouseY = event.motion.y;
      } else if (event.type == EventType::MouseDown) {
        mouseX = event.button.x;
        mouseY = event.button.y;
      }
      if(!showSaves && ((event.type==EventType::KeyDown && event.key.sym==Key::F11) ||
         (event.type==EventType::MouseDown && event.button.button==MouseButton::Left &&
          pointInRect(event.button.x,event.button.y,{windowWidth/2-110,565,220,32})))) {
        browser.refresh(saves);browser.status="Choose a city or backup to load.";showSaves=true;continue;
      }
      if(showSaves && event.type!=EventType::Quit) {
        const int action=browser.input(event,windowWidth,windowHeight,false);
        if(action==0) showSaves=false;
        if(action==7) {browser.refresh(saves);browser.status="Choose a city or backup to load.";}
        if(action==1 && browser.selected>=0 && browser.selected<int(browser.rows.size())) {
          const auto row=browser.rows[size_t(browser.selected)];
          const auto path=saves.resolve(row.name,row.backup);
          if(path.empty() || row.width!=row.height) browser.status="Cannot load this generation. Choose a valid backup.";
          else {
            result.selectedSession=path;result.selectedSaveName=SaveBrowser::folded(row.name)=="autosave"?"City":row.name;
            result.loadSession=true;choosing=false;break;
          }
        }
        continue;
      }
      if (event.type == EventType::Quit) {
        result.quit = true;
        choosing = false;
      } else if (event.type == EventType::KeyDown) {
        if (event.key.sym == Key::Escape) {
          result.quit = true;
          choosing = false;
        } else if (event.key.sym == Key::Enter || event.key.sym == Key::N) {
          choosing = false;
        } else if (event.key.sym == Key::L) {
          result.loadSession = true;
          choosing = false;
        } else if (event.key.sym == Key::T) {
          result.generateTerrain = !result.generateTerrain;
        }
      } else if (event.type == EventType::MouseDown && event.button.button == MouseButton::Left) {
        if (pointInRect(event.button.x, event.button.y, newButton)) {
          choosing = false;
        } else if (pointInRect(event.button.x, event.button.y, loadButton)) {
          result.loadSession = true;
          choosing = false;
        }
        for (size_t i = 0; i < sizes.size(); ++i) {
          const Rect rect{windowWidth / 2 - 190 + static_cast<int>(i) * 130, 380, 110, 44};
          if (pointInRect(event.button.x, event.button.y, rect)) {
            result.mapSize = sizes[i];
          }
        }
        const Rect terrainButton{windowWidth / 2 - 130, 444, 260, 38};
        if (pointInRect(event.button.x, event.button.y, terrainButton)) {
          result.generateTerrain = !result.generateTerrain;
        }
      }
      // Leave later queued input for gameplay once a start action is selected.
      if (!choosing) break;
    }

    host.dimensions(windowWidth, windowHeight);
    newButton = {windowWidth / 2 - 220, 500, 200, 54};
    loadButton = {windowWidth / 2 + 20, 500, 200, 54};
    if (!choosing) break;
    if (!host.drawable()) { if(bridge) bridge->complete(bridge->metadata(host,gpu,"start_screen",0)); host.waitEvents(); continue; }
    setDrawColor(renderer, 20, 23, 29, 255);
    clearFrame(renderer);
    drawText(renderer, (windowWidth - textWidth("URBAN SIM CORE",4)) / 2, 130, "URBAN SIM CORE", {120, 205, 255}, 4);
    drawText(renderer, (windowWidth - textWidth("CITY BUILDER",3)) / 2, 185, "CITY BUILDER", {235, 238, 242}, 3);
    drawText(renderer, (windowWidth - textWidth("MAP SIZE",2)) / 2, 330, "MAP SIZE", {205, 212, 225}, 2);

    for (size_t i = 0; i < sizes.size(); ++i) {
      const Rect rect{windowWidth / 2 - 190 + static_cast<int>(i) * 130, 380, 110, 44};
      const bool active = result.mapSize == sizes[i];
      const bool hovered = pointInRect(mouseX, mouseY, rect);
      drawFilledRect(renderer, rect.x, rect.y, rect.w, rect.h,
                     active ? RGB{55, 90, 70} : (hovered ? RGB{52, 58, 70} : RGB{36, 40, 48}), 255);
      drawRectOutline(renderer, rect.x, rect.y, rect.w, rect.h,
                      active ? RGB{255, 225, 110}
                             : (hovered ? RGB{185, 205, 235} : RGB{125, 135, 150}), 255);
      drawText(renderer, rect.x + (rect.w - textWidth(std::to_string(sizes[i]),2)) / 2, rect.y + 15, std::to_string(sizes[i]), {235, 238, 242}, 2);
    }

    const Rect terrainButton{windowWidth / 2 - 130, 444, 260, 38};
    const bool terrainHovered = pointInRect(mouseX, mouseY, terrainButton);
    drawFilledRect(renderer, terrainButton.x, terrainButton.y, terrainButton.w, terrainButton.h,
                   result.generateTerrain ? RGB{55, 90, 70}
                                          : (terrainHovered ? RGB{52, 58, 70} : RGB{36, 40, 48}), 255);
    drawRectOutline(renderer, terrainButton.x, terrainButton.y, terrainButton.w, terrainButton.h,
                    result.generateTerrain ? RGB{255, 225, 110}
                                           : (terrainHovered ? RGB{185, 205, 235} : RGB{125, 135, 150}), 255);
    const std::string terrainLabel = result.generateTerrain ? "LAKES / RIVER ON" : "FLAT MAP - NO WATER";
    drawText(renderer, terrainButton.x + (terrainButton.w - textWidth(terrainLabel,2)) / 2, terrainButton.y + 13,
             terrainLabel, {235, 238, 242}, 2);

    const bool newHovered = pointInRect(mouseX, mouseY, newButton);
    const bool loadHovered = pointInRect(mouseX, mouseY, loadButton);
    drawFilledRect(renderer, newButton.x, newButton.y, newButton.w, newButton.h,
                   newHovered ? RGB{58, 105, 80} : RGB{45, 82, 62}, 255);
    drawRectOutline(renderer, newButton.x, newButton.y, newButton.w, newButton.h,
                    newHovered ? RGB{210, 245, 220} : RGB{150, 225, 175}, 255);
    drawText(renderer, newButton.x + (newButton.w - textWidth("NEW CITY",2)) / 2, newButton.y + 20, "NEW CITY", {235, 245, 238}, 2);
    drawFilledRect(renderer, loadButton.x, loadButton.y, loadButton.w, loadButton.h,
                   loadHovered ? RGB{58, 80, 112} : RGB{45, 62, 88}, 255);
    drawRectOutline(renderer, loadButton.x, loadButton.y, loadButton.w, loadButton.h,
                    loadHovered ? RGB{205, 225, 255} : RGB{145, 190, 245}, 255);
    drawText(renderer, loadButton.x + (loadButton.w - textWidth("QUICK LOAD",2)) / 2, loadButton.y + 20, "QUICK LOAD", {235, 240, 250}, 2);
    drawFilledRect(renderer,windowWidth/2-110,565,220,32,{45,62,88});
    drawText(renderer,windowWidth/2-88,575,"F11 SAVED CITIES",{225,240,250},1);
    drawText(renderer, (windowWidth - textWidth("ENTER NEW   L QUICK LOAD   T TERRAIN",1)) / 2, 612, "ENTER NEW   L QUICK LOAD   T TERRAIN", {150, 160, 175}, 1);
    if(showSaves) drawSaveBrowser(renderer,windowWidth,windowHeight,browser,false);
    const bool presented = gpu.present(*renderer, bridge ? bridge->capturePath : "");
    if (presented && !startFramePresented) {
      host.title("UrbanSimCore Visualizer (Start Screen)");
      startFramePresented = true;
    }
    if(bridge && presented) { ++bridge->frame; bridge->complete(bridge->metadata(host,gpu,"start_screen",0)); }

  }
  if(bridge && result.quit) bridge->complete(bridge->metadata(host,gpu,"stopped",0));
  return result;
}

}  // namespace visualizer
