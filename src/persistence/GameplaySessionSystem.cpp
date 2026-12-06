#include "src/persistence/GameplaySessionSystem.hpp"
#include "src/gameplay/Monuments.hpp"
#include "src/persistence/CityHistoryJson.hpp"
#include "src/persistence/TransitReportJson.hpp"
#include "src/persistence/RegionalConnectionsJson.hpp"
#include "src/persistence/RegionalSettlementJson.hpp"
#include "src/persistence/RegionalReservations.hpp"
#include "src/persistence/TourismJson.hpp"
#include "src/persistence/CityAlertsJson.hpp"

#include <cmath>
#include <climits>
#include <algorithm>
#include <stdexcept>
#include <filesystem>
#include <thread>
#include "src/core/ThreadPool.hpp"
#include "src/systems/CitySimulator.hpp"
#include "src/systems/CitySimSupport.hpp"
#include "src/systems/PlayableCityTick.hpp"
#include <exception>
#include <fstream>
#include <limits>
#include <numeric>
#include <set>

#include <nlohmann/json.hpp>

#include "src/persistence/SaveLoadSystem.hpp"
#include "src/systems/DistrictSystem.hpp"

using nlohmann::json;

namespace {
constexpr int kGameplaySessionVersion = 1;

std::string snapshotPath(const json& root, const std::string& sessionPath) {
  const auto raw = root.value("citySnapshot", sessionPath + ".city.json");
  const std::filesystem::path path(raw);
  if (path.is_relative()) {
    const auto adjacent = std::filesystem::path(sessionPath).parent_path() / path;
    if (std::filesystem::exists(adjacent)) return adjacent.string();
  }
  return raw; // Legacy saves sometimes stored a path relative to the process.
}

std::string cityPathFor(const std::string& sessionPath) {
  return sessionPath + ".city.json";
}

bool fail(std::string* errorMessage, const std::string& message) {
  if (errorMessage != nullptr) {
    *errorMessage = message;
  }
  return false;
}

void validateUniqueProgress(const uniques::Progress& progress, const CitySnapshot& snapshot) {
  for (size_t i = 0; i < uniques::count; ++i)
    if (progress.values[i] > uniques::catalog[i].threshold)
      throw std::runtime_error("invalid unique building progress");
  for (const auto& building : snapshot.buildings) {
    if (building.uniqueKind && !progress.unlocked(building.uniqueKind))
      throw std::runtime_error("built unique building has not been unlocked");
    if(const auto* item=monuments::spec(building.monumentKind))
      for(auto required:item->prerequisites) if(!progress.unlocked(required))
        throw std::runtime_error("monument prerequisite achievement has not been earned");
  }
}

bool validateHotelCivicSites(const CitySnapshot& snapshot,
    const std::vector<Coord>& civicSites, std::string* error) {
  std::set<std::pair<int,int>> positions;
  for (const auto& building : snapshot.buildings)
    if (building.hotelBeds || building.isCivic()) positions.emplace(building.position.x,building.position.y);
  for (auto site : civicSites)
    if (positions.count({site.x,site.y}))
      return fail(error,"hotel overlaps a civic facility");
  return true;
}

bool validServiceType(int value) {
  return value >= static_cast<int>(ServiceType::Fire)
      && value <= static_cast<int>(ServiceType::Incinerator);
}

bool validTransitMode(int value) {
  return value == static_cast<int>(TransitMode::Bus)
      || value == static_cast<int>(TransitMode::Rail);
}

bool validDistrictArchetype(int value) {
  return value >= static_cast<int>(DistrictArchetype::General)
      && value <= static_cast<int>(DistrictArchetype::TechHub);
}

json serializeDistricts(const std::vector<GameplaySessionState::DistrictRecord>& districts) {
  json out = json::array();
  for (const auto& district : districts) {
    out.push_back({
      {"name", district.name},
      {"x1", district.x1},
      {"y1", district.y1},
      {"x2", district.x2},
      {"y2", district.y2},
      {"archetype", district.archetype},
      {"serviceBudgetCap", district.serviceBudgetCap},
      {"heightCap", district.heightCap}
    });
  }
  return out;
}

bool parseDistricts(
  const json& items,
  const CityMap& map,
  std::vector<GameplaySessionState::DistrictRecord>& out,
  std::string* errorMessage
) {
  for (const json& item : items) {
    GameplaySessionState::DistrictRecord district;
    district.name = item.value("name", std::string{});
    district.x1 = item.at("x1").get<int>();
    district.y1 = item.at("y1").get<int>();
    district.x2 = item.at("x2").get<int>();
    district.y2 = item.at("y2").get<int>();
    district.archetype = item.value("archetype", 0);
    district.serviceBudgetCap = item.value("serviceBudgetCap", int64_t{-1});
    if (item.contains("heightCap")) {
      const json& value = item.at("heightCap");
      if (!value.is_number_integer() || !DistrictSystem::isHeightCap(value.get<int>())) {
        return fail(errorMessage, "gameplay session contains an invalid district height cap");
      }
      district.heightCap = value.get<int>();
    }
    if (district.x1 > district.x2 || district.y1 > district.y2
        || !map.isValid({district.x1, district.y1})
        || !map.isValid({district.x2, district.y2})) {
      return fail(errorMessage, "gameplay session contains an invalid district");
    }
    if (!validDistrictArchetype(district.archetype)) {
      return fail(errorMessage, "gameplay session contains an invalid district archetype");
    }
    out.push_back(std::move(district));
  }
  return true;
}

json serializeTransitRoutes(const std::vector<TransitRoute>& routes) {
  json out = json::array();
  for (const TransitRoute& route : routes) {
    json stops = json::array();
    for (const Coord& stop : route.stops) {
      stops.push_back({{"x", stop.x}, {"y", stop.y}});
    }
    out.push_back({
      {"id", route.id},
      {"mode", static_cast<int>(route.mode)},
      {"vehicleCount", route.vehicleCount},
      {"capacityPerVehicle", route.capacityPerVehicle},
      {"stopCoverageRadius", route.stopCoverageRadius},
      {"stops", stops}
    });
  }
  return out;
}

bool parseTransitRoutes(
  const json& items,
  const CityMap& map,
  std::vector<TransitRoute>& out,
  std::string* errorMessage
) {
  if (!items.is_array() || items.size()>4096) return fail(errorMessage,"invalid transit route count");
  std::set<TransitRouteId> routeIds;
  for (const json& item : items) {
    for (const char* key : {"id","mode","vehicleCount","capacityPerVehicle","stopCoverageRadius"}) {
      if (item.contains(key) && (!item.at(key).is_number_integer() || item.at(key).get<double>()<0 ||
          item.at(key).get<double>()>(std::string(key)=="id" ? static_cast<double>(UINT32_MAX) : static_cast<double>(INT_MAX))))
        return fail(errorMessage,"invalid transit integer");
    }
    TransitRoute route;
    route.id = item.value("id", uint32_t{0});
    if (!routeIds.insert(route.id).second) return fail(errorMessage,"duplicate transit route ID");
    const int mode = item.value("mode", 0);
    if (!validTransitMode(mode)) {
      return fail(errorMessage, "gameplay session contains an invalid transit mode");
    }
    route.mode = static_cast<TransitMode>(mode);
    route.vehicleCount = item.value("vehicleCount", 2);
    route.capacityPerVehicle = item.value("capacityPerVehicle", 30);
    route.stopCoverageRadius = item.value("stopCoverageRadius", 4);
    if (route.vehicleCount < 0 || route.capacityPerVehicle < 0 || route.stopCoverageRadius < 0 ||
        static_cast<int64_t>(route.vehicleCount) * route.capacityPerVehicle > INT_MAX) {
      return fail(errorMessage, "gameplay session contains invalid transit parameters");
    }
    for (const json& stop : item.at("stops")) {
      const Coord coord{stop.at("x").get<int>(), stop.at("y").get<int>()};
      if (!map.isValid(coord)) {
        return fail(errorMessage, "gameplay session contains an invalid transit stop");
      }
      route.stops.push_back(coord);
    }
    out.push_back(std::move(route));
  }
  return true;
}
} // namespace

bool GameplaySessionSystem::readMapDimensions(
  const std::string& sessionPath,
  int& width,
  int& height,
  std::string* errorMessage
) {
  try {
    std::ifstream in(sessionPath);
    if (!in.is_open()) {
      return fail(errorMessage, "unable to open gameplay session file");
    }
    json root;
    in >> root;
    if (root.value("version", -1) != kGameplaySessionVersion) {
      return fail(errorMessage, "unsupported gameplay session version");
    }
    const std::string cityPath = snapshotPath(root, sessionPath);
    CitySnapshot snapshot;
    SnapshotLoadDiagnostics diagnostics;
    if (!SaveLoadSystem::loadSnapshotFromFile(cityPath, snapshot, &diagnostics)) {
      return fail(errorMessage, diagnostics.errorMessage.empty()
        ? "unable to inspect core city snapshot" : diagnostics.errorMessage);
    }
    width = snapshot.width;
    height = snapshot.height;
    return true;
  } catch (const std::exception& e) {
    return fail(errorMessage, std::string("invalid gameplay session: ") + e.what());
  }
}

bool GameplaySessionSystem::save(
  const std::string& sessionPath,
  const CityMap& map,
  const RoadNetwork& roads,
  const EntityStore& store,
  const PopulationStore& population,
  const GameplaySessionState& session,
  std::string* errorMessage
) {
  try {
    if (!PopulationMilestones::validThreshold(session.milestones.highestReached))
      throw std::runtime_error("invalid population milestone");
    if (!session.nextRegionalConnectionId || session.nextRegionalConnectionId>static_cast<uint64_t>(UINT32_MAX)+1)
      throw std::runtime_error("Invalid next regional connection ID");
    parseRegionalConnections(regionalConnectionsJson(session.regionalConnections),map);
    parseRegionalSettlement(regionalSettlementJson(session.regionalSettlement),session.tick);
    std::vector<Coord> civicSites;
    for (const auto& facility:session.facilities)
      for (int dy=0;dy<facilityFootprintSpan(facility);++dy)
        for (int dx=0;dx<facilityFootprintSpan(facility);++dx)
          civicSites.push_back({facility.position.x+dx,facility.position.y+dy});
    const auto snapshot = SaveLoadSystem::captureSnapshot(map,roads,store,population);
    auto progress = session.uniqueProgress;
    progress.observeCurrent(session.funds, population.getTotalPopulation(),
      static_cast<uint32_t>(population.getTotalPopulation() * std::clamp(session.laggedEducationCoverage, 0.f, 1.f)));
    validateUniqueProgress(progress, snapshot);
    parseTourism(tourismJson(session.tourism,session.tick),session.tick,snapshot,&session.transitReport);
    validateTourismAccounting(session.tourism,session.treasuryLedger);
    if (!validateHotelCivicSites(snapshot,civicSites,errorMessage) ||
        !validateRegionalReservations(snapshot,session.regionalConnections,civicSites,errorMessage)) return false;
  } catch (const std::exception& e) {
    return fail(errorMessage,std::string("invalid regional configuration: ")+e.what());
  }
  if (!SaveLoadSystem::saveToFile(cityPathFor(sessionPath), map, roads, store, population)) {
    return fail(errorMessage, "unable to save core city snapshot");
  }

  json facilities = json::array();
  for (const ServiceFacility& facility : session.facilities) {
    if (facility.clinic && facility.type != ServiceType::Health)
      return fail(errorMessage, "clinic requires Health");
    if (facility.sewageTreatment && (!facility.surfaceWater || facility.type != ServiceType::Sanitation))
      return fail(errorMessage, "invalid sewage treatment facility");
    if (facility.landfillCapacity <= 0 || facility.landfillCapacity > ServiceFacility::kLandfillCapacity
        || facility.landfillRemaining < 0 || facility.landfillRemaining > facility.landfillCapacity
        || facility.landfillLastFill < -facility.landfillCapacity || facility.landfillLastFill > facility.landfillCapacity)
      return fail(errorMessage, "invalid landfill volume or fill rate");
    facilities.push_back({
      {"type", static_cast<int>(facility.type)},
      {"x", facility.position.x},
      {"y", facility.position.y},
      {"maxTravelDistance", facility.maxTravelDistance},
      {"quality", facility.quality},
      {"powerSource", static_cast<int>(facility.powerSource)},
      {"powerCapacityMW", facility.powerCapacityMW},
      {"emissionsKgPerMWh", facility.emissionsKgPerMWh},
      {"waterSupplyUnits", facility.waterSupplyUnits},
      {"landfillCapacity", facility.landfillCapacity},
      {"landfillRemaining", facility.landfillRemaining},
      {"landfillLastFill", facility.landfillLastFill}
    });
    if (facility.surfaceWater) facilities.back()["surfaceWater"] = true;
    if (facility.sewageTreatment) facilities.back()["sewageTreatment"] = true;
    if (facility.clinic) {
      facilities.back()["clinic"] = true;
    }
  }

  json burning = json::array();
  for (const auto& tile : session.disasters.burningTiles)
    burning.push_back({{"x", tile.position.x}, {"y", tile.position.y},
                       {"ticksRemaining", tile.ticksRemaining}});
  const auto& events = session.disasters;
  json disasterState = {{"enabled", session.enableDisasters},
                        {"burningTiles", burning},
                        {"buildingsLostToFire", events.buildingsLostToFire},
                        {"buildingsLostToDisaster", events.buildingsLostToDisaster},
                        {"newIgnitions", events.fire.newIgnitions},
                        {"fireBuildingsDestroyed", events.fire.buildingsDestroyed},
                        {"fireExtinguished", events.fire.extinguished},
                        {"earthquakeOccurred", events.disaster.earthquakeOccurred},
                        {"floodOccurred", events.disaster.floodOccurred},
                        {"disasterBuildingsDestroyed", events.disaster.buildingsDestroyed}};
  const auto& ledger = session.treasuryLedger;
  const auto& flow = ledger.flow;
  json ledgerJson = {{"valid", ledger.valid}, {"tick", ledger.tick},
    {"revenue", ledger.breakdown.revenue}, {"expenses", ledger.breakdown.expenses},
    {"exportVolume", ledger.breakdown.exportVolume}, {"exportUnitPrice", ledger.breakdown.exportUnitPrice},
    {"tourismFees",ledger.breakdown.tourismFees},{"tourismServices",ledger.breakdown.tourismServices},
    {"totalRevenue", ledger.breakdown.totalRevenue},
    {"totalExpenses", ledger.breakdown.totalExpenses},
    {"fundsBefore", ledger.fundsBefore}, {"fundsAfter", ledger.fundsAfter},
    {"debtBefore", ledger.debtBefore}, {"net", flow.net},
    {"shortfall", flow.shortfall}, {"debtIssued", flow.debtIssued},
    {"debtRepaid", flow.debtRepaid}, {"interestCharged", flow.interestCharged},
    {"outstandingDebt", flow.outstandingDebt}};
  if (ledger.bond.any())
    ledgerJson["bond"] = {{"installment", ledger.bond.installment},
      {"interest", ledger.bond.interest}, {"paid", ledger.bond.paid},
      {"missed", ledger.bond.missed}, {"remainingBefore", ledger.bond.remainingBefore},
      {"remainingAfter", ledger.bond.remainingAfter}};
  auto milestones = session.milestones;
  milestones.observe(population.getTotalPopulation());
  auto progress = session.uniqueProgress;
  progress.observeCurrent(session.funds, population.getTotalPopulation(),
    static_cast<uint32_t>(population.getTotalPopulation() * std::clamp(session.laggedEducationCoverage, 0.f, 1.f)));
  json root = {{"version", kGameplaySessionVersion},
               {"budgetTaxPercent", session.budgetPolicy.taxPercent},
               {"budgetServicePercent", session.budgetPolicy.servicePercent},
               {"treasuryLedger", ledgerJson},
               {"cityHistory", cityHistoryJson(session.history)},
               {"cityAlerts", cityAlertsJson(session.alerts)},
               {"transitReport", transitReportJson(session.transitReport)},
               {"simulationSeed", session.simulationSeed},
               {"disasters", disasterState},
               {"citySnapshot", std::filesystem::absolute(cityPathFor(sessionPath)).string()},
               {"funds", session.funds},
               {"tick", session.tick},
               {"populationMilestone", milestones.highestReached},
               {"uniqueProgress", progress.values},
               {"paused", session.paused},
               {"tickIntervalMs", session.tickIntervalMs},
               {"treasuryRevenue", session.treasuryRevenue},
               {"treasuryExpenses", session.treasuryExpenses},
               {"treasuryNet", session.treasuryNet},
               {"treasuryDebt", session.treasuryDebt},
               {"treasuryInterestRemainder", session.treasuryInterestRemainder},
               {"populationTarget", session.populationTarget},
               {"laggedEducationCoverage", session.laggedEducationCoverage},
               {"migrationConditions",
                {{"congestion", session.migrationConditions.congestion},
                 {"pollution", session.migrationConditions.pollution},
                 {"serviceSatisfaction",
                  session.migrationConditions.serviceSatisfaction},
                 {"crimeRate", session.migrationConditions.crimeRate},
                 {"illnessRate", session.migrationConditions.illnessRate},
                 {"utilityAvailability",
                  session.migrationConditions.utilityAvailability}}},
               {"populationChange",
                {{"arrivals", session.populationChange.arrivals},
                 {"departures", session.populationChange.departures},
                 {"deaths", session.populationChange.deaths},
                 {"net", session.populationChange.net},
                 {"desirability", session.populationChange.desirability}}},
               {"fractionalDeaths", session.fractionalDeaths},
               {"awaitingDisposition", session.awaitingDisposition},
               {"autonomousGrowth", session.autonomousGrowth},
               {"autonomousExtent", session.autonomousExtent},
               {"emptyZonedCount", session.emptyZonedCount},
               {"transitRoutes", serializeTransitRoutes(session.transitRoutes)},
               {"regionalConnections", regionalConnectionsJson(session.regionalConnections)},
               {"regionalSettlement", regionalSettlementJson(session.regionalSettlement)},
               {"tourism",tourismJson(session.tourism,session.tick)},
               {"regionalLogisticsEnabled",session.regionalLogisticsEnabled},
               {"nextRegionalConnectionId",[&]() {
                 uint64_t next=std::max<uint64_t>(1,session.nextRegionalConnectionId);
                 for (const auto& c:session.regionalConnections) next=std::max(next,static_cast<uint64_t>(c.id)+1);
                 return next;
               }()},
               {"districts", serializeDistricts(session.districts)},
               {"demand",
                {{"residential", session.demand.residential},
                 {"commercial", session.demand.commercial},
                 {"industrial", session.demand.industrial},
                 {"office", session.demand.office}}},
               {"facilities", facilities}};

  // Absent means no bond, so no-bond saves match earlier versions.
  if (session.bond.active())
    root["bond"] = {{"principal", session.bond.principal}, {"term", session.bond.term},
      {"ticksElapsed", session.bond.ticksElapsed},
      {"interestRemainder", session.bond.interestRemainder}};
  root["growthModifiers"] = json::array();
  for (const auto &modifier : session.growthModifiers) {
    root["growthModifiers"].push_back({{"x1", modifier.minCorner.x},
                                       {"y1", modifier.minCorner.y},
                                       {"x2", modifier.maxCorner.x},
                                       {"y2", modifier.maxCorner.y},
                                       {"multiplier", modifier.multiplier}});
  }
  std::ofstream out(sessionPath);
  if (!out.is_open()) {
    return fail(errorMessage, "unable to open gameplay session file for writing");
  }
  out << root.dump(2);
  return out.good() || (out.flush(), out.good());
}

namespace {
bool loadSession(
  const json& root,
  const std::string& sessionPath,
  CityMap& map,
  RoadNetwork& roads,
  EntityStore& store,
  PopulationStore& population,
  GameplaySessionState& session,
  const CitySnapshot* inspectedSnapshot,
  std::string* errorMessage
) {
  try {
    GameplaySessionState loaded;
    loaded.simulationSeed = root.value("simulationSeed", uint32_t{98765});
    if (root.contains("disasters")) {
      const auto& item = root.at("disasters");
      auto& events = loaded.disasters;
      loaded.enableDisasters = item.value("enabled", false);
      const auto count = [&](const char* key) {
        const int64_t value = item.value(key, int64_t{0});
        if (value < 0 || value > std::numeric_limits<uint32_t>::max())
          throw std::runtime_error("invalid disaster loss count");
        return static_cast<uint32_t>(value);
      };
      events.buildingsLostToFire = count("buildingsLostToFire");
      events.buildingsLostToDisaster = count("buildingsLostToDisaster");
      events.fire.newIgnitions = count("newIgnitions");
      events.fire.buildingsDestroyed = count("fireBuildingsDestroyed");
      events.fire.extinguished = item.contains("fireExtinguished") ? count("fireExtinguished") : 0;
      events.disaster.buildingsDestroyed = count("disasterBuildingsDestroyed");
      events.disaster.earthquakeOccurred = item.value("earthquakeOccurred", false);
      events.disaster.floodOccurred = item.value("floodOccurred", false);
      std::set<std::pair<int, int>> positions;
      for (const auto& tile : item.at("burningTiles")) {
        const Coord c{tile.at("x").get<int>(), tile.at("y").get<int>()};
        const int remaining = tile.at("ticksRemaining").get<int>();
        if (!map.isValid(c) || remaining <= 0 ||
            !positions.emplace(c.x, c.y).second)
          return fail(errorMessage, "gameplay session has invalid burning tiles");
        events.burningTiles.push_back({c, remaining});
      }
      events.fire.activeFires = static_cast<uint32_t>(events.burningTiles.size());
      if (events.fire.buildingsDestroyed > events.buildingsLostToFire ||
          events.disaster.buildingsDestroyed > events.buildingsLostToDisaster ||
          (!loaded.enableDisasters && !events.burningTiles.empty()))
        return fail(errorMessage, "gameplay session has inconsistent disasters");
    }
    loaded.funds = root.at("funds").get<int64_t>();
    if (root.contains("uniqueProgress")) {
      const auto& values = root.at("uniqueProgress");
      if (!values.is_array() || values.size() != uniques::count)
        return fail(errorMessage, "invalid unique progress array");
      for (size_t i = 0; i < uniques::count; ++i) {
        if (!values[i].is_number_integer() || values[i].get<int64_t>() < 0 ||
            values[i].get<uint64_t>() > uniques::catalog[i].threshold)
          return fail(errorMessage, "invalid unique progress value");
        loaded.uniqueProgress.values[i] = values[i].get<uint64_t>();
      }
    }
    if (root.contains("populationMilestone")) {
      const auto& value = root.at("populationMilestone");
      if (!value.is_number_integer() || value.get<int64_t>() < 0 ||
          value.get<uint64_t>() > 10000 ||
          !PopulationMilestones::validThreshold(value.get<uint32_t>()))
        return fail(errorMessage, "invalid population milestone");
      loaded.milestones.highestReached = value.get<uint32_t>();
    }
    loaded.tick = root.at("tick").get<uint32_t>();
    if (root.contains("transitReport")) loaded.transitReport = parseTransitReport(root.at("transitReport"),loaded.tick);
    if (root.contains("cityAlerts")) loaded.alerts = parseCityAlerts(root.at("cityAlerts"), loaded.tick);
    if (root.contains("cityHistory")) loaded.history = parseCityHistory(root.at("cityHistory"), loaded.tick);
    if (root.contains("budgetTaxPercent")) {
      const auto& values = root.at("budgetTaxPercent");
      if (!values.is_array() || values.size() != 5)
        return fail(errorMessage, "gameplay session has invalid tax policy");
      for (size_t i = 0; i < 5; ++i) {
        if (!values[i].is_number_integer())
          return fail(errorMessage, "gameplay session has invalid tax policy");
        const auto value = values[i].get<int64_t>();
        if (value < 0 || value > 20)
          return fail(errorMessage, "gameplay session has invalid tax policy");
        loaded.budgetPolicy.taxPercent[i] = static_cast<int>(value);
      }
    }
    if (root.contains("budgetServicePercent")) {
      const auto& values = root.at("budgetServicePercent");
      if (!values.is_array() || (values.size() != kServiceTypeCount && values.size() != 11))
        return fail(errorMessage, "gameplay session has invalid service funding");
      for (size_t i = 0; i < values.size(); ++i) {
        if (!values[i].is_number_integer())
          return fail(errorMessage, "gameplay session has invalid service funding");
        const auto value = values[i].get<int64_t>();
        if (value < 0 || value > 100)
          return fail(errorMessage, "gameplay session has invalid service funding");
        loaded.budgetPolicy.servicePercent[i] = static_cast<int>(value);
      }
    }
    if (root.contains("treasuryLedger")) {
      const auto& item = root.at("treasuryLedger");
      auto& ledger = loaded.treasuryLedger;
      ledger.valid = item.at("valid").get<bool>();
      if (ledger.valid) {
        const int64_t tick = item.at("tick").get<int64_t>();
        if (tick < 0 || tick > loaded.tick)
          return fail(errorMessage, "gameplay session has invalid ledger tick");
        ledger.tick = static_cast<uint32_t>(tick);
        if (!item.at("revenue").is_array() || item.at("revenue").size() != 6 ||
            !item.at("expenses").is_array() || item.at("expenses").size() != 5)
          return fail(errorMessage, "gameplay session has invalid ledger categories");
        for (const auto& values : {item.at("revenue"), item.at("expenses")})
          for (const auto& value : values)
            if (!value.is_number_integer())
              return fail(errorMessage, "gameplay session has invalid ledger category amount");
        ledger.breakdown.revenue = item.at("revenue").get<std::array<int64_t, 6>>();
        ledger.breakdown.exportVolume = item.value("exportVolume", int64_t{0});
        ledger.breakdown.exportUnitPrice = item.value("exportUnitPrice", 0.0);
        if (ledger.breakdown.exportVolume < 0 || !std::isfinite(ledger.breakdown.exportUnitPrice) ||
            ledger.breakdown.exportUnitPrice < 0.0) throw std::runtime_error("Invalid treasury ledger export measurement");
        ledger.breakdown.expenses = item.at("expenses").get<std::array<int64_t, 5>>();
        for (const char* name:{"tourismFees","tourismServices"})
          if (item.contains(name) && (!item.at(name).is_number_integer() ||
              item.at(name).get<double>()<0 || item.at(name).get<double>()>10000))
            return fail(errorMessage,"invalid tourism treasury category");
        ledger.breakdown.tourismFees=item.value("tourismFees",int64_t{0});
        ledger.breakdown.tourismServices=item.value("tourismServices",int64_t{0});
        ledger.breakdown.totalRevenue = item.at("totalRevenue").get<int64_t>();
        ledger.breakdown.totalExpenses = item.at("totalExpenses").get<int64_t>();
        ledger.fundsBefore = item.at("fundsBefore").get<int64_t>();
        ledger.fundsAfter = item.at("fundsAfter").get<int64_t>();
        ledger.debtBefore = item.at("debtBefore").get<int64_t>();
        ledger.flow.revenue = ledger.breakdown.totalRevenue;
        ledger.flow.expenses = ledger.breakdown.totalExpenses;
        ledger.flow.net = item.at("net").get<int64_t>();
        ledger.flow.shortfall = item.at("shortfall").get<int64_t>();
        ledger.flow.debtIssued = item.at("debtIssued").get<int64_t>();
        ledger.flow.debtRepaid = item.at("debtRepaid").get<int64_t>();
        ledger.flow.interestCharged = item.at("interestCharged").get<int64_t>();
        ledger.flow.outstandingDebt = item.at("outstandingDebt").get<int64_t>();
        if (item.contains("bond")) {
          const auto& b = item.at("bond");
          if (!b.is_object())
            return fail(errorMessage, "gameplay session has invalid ledger bond");
          for (const char* name : {"installment", "interest", "paid", "missed", "remainingBefore", "remainingAfter"})
            if (!b.contains(name) || !b.at(name).is_number_integer() || b.at(name).get<int64_t>() < 0)
              return fail(errorMessage, "gameplay session has invalid ledger bond");
          auto& bond = ledger.bond;
          bond.installment = b.at("installment").get<int64_t>();
          bond.interest = b.at("interest").get<int64_t>();
          bond.paid = b.at("paid").get<int64_t>();
          bond.missed = b.at("missed").get<int64_t>();
          bond.remainingBefore = b.at("remainingBefore").get<int64_t>();
          bond.remainingAfter = b.at("remainingAfter").get<int64_t>();
          if (bond.remainingBefore <= 0 || bond.paid + bond.missed != bond.installment + bond.interest ||
              bond.remainingAfter != bond.remainingBefore - bond.installment)
            return fail(errorMessage, "gameplay session has invalid ledger bond");
        }
        bool valid = true;
        for (auto value : ledger.breakdown.revenue) valid = valid && value >= 0;
        for (auto value : ledger.breakdown.expenses) valid = valid && value >= 0;
        const auto& flow = ledger.flow;
        for (auto value : {ledger.fundsBefore, ledger.fundsAfter, ledger.debtBefore,
                          flow.revenue, flow.expenses, flow.shortfall,
                          flow.debtIssued, flow.debtRepaid, flow.interestCharged,
                          flow.outstandingDebt}) valid = valid && value >= 0;
        valid = valid && std::accumulate(ledger.breakdown.revenue.begin(),
          ledger.breakdown.revenue.end(), 0.L)+ledger.breakdown.tourismFees == flow.revenue;
        valid = valid && std::accumulate(ledger.breakdown.expenses.begin(),
          ledger.breakdown.expenses.end(), 0.L)+ledger.breakdown.tourismServices == flow.expenses;
        valid = valid && flow.net == ledger.fundsAfter - ledger.fundsBefore;
        valid = valid && flow.shortfall == flow.debtIssued;
        valid = valid && static_cast<long double>(ledger.fundsBefore) - ledger.bond.paid + flow.revenue -
          flow.expenses + flow.debtIssued - flow.debtRepaid == ledger.fundsAfter;
        valid = valid && static_cast<long double>(ledger.debtBefore) + ledger.bond.missed + flow.debtIssued +
          flow.interestCharged - flow.debtRepaid == flow.outstandingDebt;
        if (!valid) return fail(errorMessage, "gameplay session has inconsistent treasury ledger");
      }
    }
    loaded.paused = root.at("paused").get<bool>();
    loaded.tickIntervalMs = root.at("tickIntervalMs").get<uint32_t>();
    loaded.treasuryRevenue = root.value("treasuryRevenue", int64_t{0});
    loaded.treasuryExpenses = root.value("treasuryExpenses", int64_t{0});
    loaded.treasuryNet = root.value("treasuryNet", int64_t{0});
    loaded.treasuryDebt = root.value("treasuryDebt", int64_t{0});
    loaded.treasuryInterestRemainder = root.value("treasuryInterestRemainder", 0.0);
    loaded.populationTarget = root.value("populationTarget", uint32_t{480});
    loaded.laggedEducationCoverage =
        root.value("laggedEducationCoverage", 0.0f);
    if (root.contains("migrationConditions")) {
      const auto &c = root.at("migrationConditions");
      loaded.migrationConditions = {c.at("congestion").get<float>(),
                                    c.at("pollution").get<float>(),
                                    c.at("serviceSatisfaction").get<float>(),
                                    c.at("crimeRate").get<float>(),
                                    c.at("illnessRate").get<float>(),
                                    c.at("utilityAvailability").get<float>()};
    }
    if (root.contains("populationChange")) {
      const auto &c = root.at("populationChange");
      loaded.populationChange = {
          c.at("arrivals").get<uint32_t>(), c.at("departures").get<uint32_t>(),
          c.at("deaths").get<uint32_t>(), c.at("net").get<int64_t>(),
          c.at("desirability").get<float>()};
      const auto &change = loaded.populationChange;
      if (change.net != static_cast<int64_t>(change.arrivals) -
                            change.departures - change.deaths)
        return fail(errorMessage,
                    "gameplay session has inconsistent population change");
    }
    const auto &c = loaded.migrationConditions;
    for (float value :
         {loaded.laggedEducationCoverage, c.congestion, c.pollution,
          c.serviceSatisfaction, c.crimeRate, c.illnessRate,
          c.utilityAvailability, loaded.populationChange.desirability}) {
      if (!std::isfinite(value) || value < 0.0f || value > 1.0f)
        return fail(errorMessage,
                    "gameplay session has invalid migration conditions");
    }
    if (root.contains("growthModifiers")) {
      for (const auto &item : root.at("growthModifiers")) {
        GrowthChanceModifier modifier;
        modifier.minCorner = {item.at("x1").get<int>(),
                              item.at("y1").get<int>()};
        modifier.maxCorner = {item.at("x2").get<int>(),
                              item.at("y2").get<int>()};
        modifier.multiplier = item.at("multiplier").get<float>();
        if (!map.isValid(modifier.minCorner) ||
            !map.isValid(modifier.maxCorner) ||
            modifier.minCorner.x > modifier.maxCorner.x ||
            modifier.minCorner.y > modifier.maxCorner.y ||
            !std::isfinite(modifier.multiplier) || modifier.multiplier < 0.0f)
          return fail(errorMessage,
                      "gameplay session has invalid growth modifiers");
        loaded.growthModifiers.push_back(modifier);
      }
    }
    loaded.fractionalDeaths = root.value("fractionalDeaths", 0.0);
    loaded.awaitingDisposition = root.value("awaitingDisposition", uint32_t{0});
    loaded.autonomousGrowth = root.value("autonomousGrowth", false);
    loaded.autonomousExtent = root.value("autonomousExtent", 0);
    loaded.emptyZonedCount = root.value("emptyZonedCount", int64_t{0});
    if (loaded.funds < 0 || loaded.tickIntervalMs < 16 || loaded.tickIntervalMs > 5000) {
      return fail(errorMessage, "gameplay session has invalid funds or speed");
    }
    if (root.contains("bond")) {
      const auto& b = root.at("bond");
      if (!b.is_object() || !b.contains("principal") || !b.contains("term") ||
          !b.contains("ticksElapsed") || !b.contains("interestRemainder") ||
          !b.at("principal").is_number_integer() || !b.at("term").is_number_integer() ||
          !b.at("ticksElapsed").is_number_integer() || !b.at("interestRemainder").is_number() ||
          b.at("term").get<int64_t>() < 0 || b.at("ticksElapsed").get<int64_t>() < 0 ||
          b.at("term").get<int64_t>() > UINT32_MAX || b.at("ticksElapsed").get<int64_t>() > UINT32_MAX)
        return fail(errorMessage, "gameplay session has invalid bond");
      loaded.bond.principal = b.at("principal").get<int64_t>();
      loaded.bond.term = static_cast<uint32_t>(b.at("term").get<int64_t>());
      loaded.bond.ticksElapsed = static_cast<uint32_t>(b.at("ticksElapsed").get<int64_t>());
      loaded.bond.interestRemainder = b.at("interestRemainder").get<double>();
      if (!loaded.bond.active() || !TreasurySystem::validBond(loaded.bond))
        return fail(errorMessage, "gameplay session has invalid bond");
    }
    if (loaded.treasuryDebt < 0 || (!std::isfinite(loaded.treasuryInterestRemainder) || loaded.treasuryInterestRemainder < 0.0 || loaded.treasuryInterestRemainder >= 1.0)) {
      return fail(errorMessage, "gameplay session has invalid treasury debt");
    }
    if (loaded.autonomousExtent < 0 || loaded.emptyZonedCount < 0) {
      return fail(errorMessage, "gameplay session has invalid autonomousExtent or emptyZonedCount");
    }
    const json& demand = root.at("demand");
    loaded.demand = {
      demand.at("residential").get<float>(), demand.at("commercial").get<float>(),
      demand.at("industrial").get<float>(), demand.at("office").get<float>()
    };

    for (const json& item : root.at("facilities")) {
      const int type = item.at("type").get<int>();
      const Coord position{item.at("x").get<int>(), item.at("y").get<int>()};
      if (!validServiceType(type) || !map.isValid(position)) {
        return fail(errorMessage, "gameplay session contains an invalid facility");
      }
      ServiceFacility facility;
      facility.type = static_cast<ServiceType>(type);
      facility.position = position;
      facility.maxTravelDistance = item.at("maxTravelDistance").get<int>();
      facility.quality = item.at("quality").get<float>();
      const int source = item.value("powerSource", 0);
      if (source < static_cast<int>(PowerSourceType::Generic) || source > static_cast<int>(PowerSourceType::Substation))
        return fail(errorMessage, "invalid power source");
      facility.powerSource = static_cast<PowerSourceType>(source);
      facility.powerCapacityMW = item.value("powerCapacityMW", 100.0f);
      facility.emissionsKgPerMWh = item.value("emissionsKgPerMWh", 400.0f);
      facility.waterSupplyUnits = item.value("waterSupplyUnits", 100.0f);
      facility.surfaceWater = item.value("surfaceWater", false);
      facility.sewageTreatment = item.value("sewageTreatment", false);
      facility.clinic = item.value("clinic", false);
      if (facility.clinic && facility.type != ServiceType::Health)
        throw std::runtime_error("clinic requires Health");
      if (facility.sewageTreatment && (!facility.surfaceWater || facility.type != ServiceType::Sanitation))
        return fail(errorMessage, "invalid sewage treatment facility");
      // Saves before M46 have no capacity: those sites held 80,000. Keep
      // their used volume and give them the new free space.
      const bool legacyVolume = !item.contains("landfillCapacity");
      const int64_t capacity = legacyVolume ? ServiceFacility::kLegacyLandfillCapacity
                                            : ServiceFacility::kLandfillCapacity;
      for (const char* key : {"landfillCapacity", "landfillRemaining", "landfillLastFill"}) {
        if (!item.contains(key)) continue;
        const auto& value = item.at(key);
        if (!value.is_number_integer() || value.get<double>() < static_cast<double>(-capacity) ||
            value.get<double>() > static_cast<double>(capacity))
          return fail(errorMessage, "invalid landfill volume or fill rate");
      }
      if (!legacyVolume && item.at("landfillCapacity").get<int64_t>() != ServiceFacility::kLandfillCapacity)
        return fail(errorMessage, "invalid landfill capacity");
      facility.landfillRemaining = item.value("landfillRemaining", capacity);
      facility.landfillLastFill = item.value("landfillLastFill", int64_t{0});
      if (facility.landfillRemaining < 0)
        return fail(errorMessage, "invalid landfill remaining volume");
      if (legacyVolume)
        facility.landfillRemaining += ServiceFacility::kLandfillCapacity - ServiceFacility::kLegacyLandfillCapacity;
      facility.landfillCapacity = ServiceFacility::kLandfillCapacity;
      if (facility.surfaceWater && facility.type != ServiceType::Water && facility.type != ServiceType::Sanitation)
        return fail(errorMessage,"invalid surface-water facility type");
      loaded.facilities.push_back(facility);
    }

    if (root.contains("transitRoutes")) {
      if (!parseTransitRoutes(root.at("transitRoutes"), map, loaded.transitRoutes, errorMessage)) {
        return false;
      }
    }

    if (root.contains("regionalLogisticsEnabled")) {
      if (!root.at("regionalLogisticsEnabled").is_boolean())
        throw std::runtime_error("Invalid regional logistics mode");
      loaded.regionalLogisticsEnabled=root.at("regionalLogisticsEnabled").get<bool>();
    }
    if (root.contains("regionalConnections"))
      loaded.regionalConnections=parseRegionalConnections(root.at("regionalConnections"),map);
    if (root.contains("nextRegionalConnectionId")) {
      const auto& value=root.at("nextRegionalConnectionId");
      if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>()<1) ||
          value.get<uint64_t>()<1 || value.get<uint64_t>()>static_cast<uint64_t>(UINT32_MAX)+1)
        throw std::runtime_error("Invalid next regional connection ID");
      loaded.nextRegionalConnectionId=value.get<uint64_t>();
    }
    for (const auto& connection:loaded.regionalConnections)
      loaded.nextRegionalConnectionId=std::max(loaded.nextRegionalConnectionId,static_cast<uint64_t>(connection.id)+1);
    if (root.contains("regionalSettlement"))
      loaded.regionalSettlement=parseRegionalSettlement(root.at("regionalSettlement"),loaded.tick);

    if (root.contains("districts")) {
      if (!parseDistricts(root.at("districts"), map, loaded.districts, errorMessage)) {
        return false;
      }
    }

    CitySnapshot decodedSnapshot;
    if (!inspectedSnapshot) {
      SnapshotLoadDiagnostics diagnostics;
      if (!SaveLoadSystem::loadSnapshotFromFile(snapshotPath(root, sessionPath), decodedSnapshot, &diagnostics)) {
        return fail(errorMessage, diagnostics.errorMessage.empty()
          ? "unable to load core city snapshot" : diagnostics.errorMessage);
      }
    }
    const CitySnapshot& snapshot = inspectedSnapshot ? *inspectedSnapshot : decodedSnapshot;
    for (const auto& facility : loaded.facilities) {
      if (!facility.surfaceWater) continue;
      bool land = false, shore = false;
      for (const auto& tile : snapshot.tiles) {
        const int distance = std::abs(tile.x-facility.position.x) + std::abs(tile.y-facility.position.y);
        if (!distance) land = tile.type != 2 && !tile.hasRoad && !tile.buildingId;
        if (distance == 1 && tile.type == 2) shore = true;
      }
      if (!land || !shore) return fail(errorMessage,"surface-water facility requires an empty shoreline site");
    }
    loaded.tourism.state.tick=loaded.tick;
    if (root.contains("tourism")) loaded.tourism=parseTourism(root.at("tourism"),loaded.tick,snapshot,&loaded.transitReport);
    validateTourismAccounting(loaded.tourism,loaded.treasuryLedger);
    std::vector<Coord> civicSites;
    for (const auto& facility:loaded.facilities)
      for (int dy=0;dy<facilityFootprintSpan(facility);++dy)
        for (int dx=0;dx<facilityFootprintSpan(facility);++dx)
          civicSites.push_back({facility.position.x+dx,facility.position.y+dy});
    if (!validateHotelCivicSites(snapshot,civicSites,errorMessage) ||
        !validateRegionalReservations(snapshot,loaded.regionalConnections,civicSites,errorMessage)) return false;
    uint32_t residentsForUniques = 0;
    for (const auto& group : snapshot.populationGroups) residentsForUniques += group.size;
    loaded.uniqueProgress.observeCurrent(loaded.funds, residentsForUniques,
      static_cast<uint32_t>(residentsForUniques * std::clamp(loaded.laggedEducationCoverage, 0.f, 1.f)));
    validateUniqueProgress(loaded.uniqueProgress, snapshot);
    if (!SaveLoadSystem::applySnapshot(snapshot,map,roads,store,population,errorMessage)) return false;
    loaded.milestones.observe(population.getTotalPopulation());
    rebuildRegionalReservations(map,loaded.regionalConnections);
    session = std::move(loaded);
    return true;
  } catch (const std::exception& e) {
    return fail(errorMessage, std::string("invalid gameplay session: ") + e.what());
  }
}

} // namespace

bool GameplaySessionSystem::load(
  const std::string& sessionPath,
  CityMap& map,
  RoadNetwork& roads,
  EntityStore& store,
  PopulationStore& population,
  GameplaySessionState& session,
  std::string* errorMessage
) {
  try {
    std::ifstream in(sessionPath);
    if (!in.is_open()) {
      return fail(errorMessage, "unable to open gameplay session file");
    }
    json root;
    in >> root;
    if (root.value("version", -1) != kGameplaySessionVersion) {
      return fail(errorMessage, "unsupported gameplay session version");
    }

    return loadSession(root,sessionPath,map,roads,store,population,session,nullptr,errorMessage);
  } catch (const std::exception& e) {
    return fail(errorMessage, std::string("invalid gameplay session: ") + e.what());
  }
}

bool GameplaySessionSystem::validateManagedSave(
  const std::string& sessionPath, std::string* errorMessage
) {
  // Restoring the temporary city must leave the live city's allocator intact.
  struct PreserveAllocator {
    uint64_t next = EntityIdUtils::nextEntityId();
    ~PreserveAllocator() { EntityIdUtils::restoreNextEntityId(next); }
  } preserveAllocator;
  try {
    std::ifstream in(sessionPath);
    if (!in.is_open()) {
      return fail(errorMessage, "unable to open gameplay session file");
    }
    json root;
    in >> root;
    if (root.value("version", -1) != kGameplaySessionVersion) {
      return fail(errorMessage, "unsupported gameplay session version");
    }

    const auto corePath = std::filesystem::path(cityPathFor(sessionPath));
    if (root.value("citySnapshot", std::string{}) != corePath.filename().string() ||
        !std::filesystem::is_regular_file(corePath)) {
      return fail(errorMessage, "Incomplete save generation or invalid core reference");
    }
    CitySnapshot snapshot;
    SnapshotLoadDiagnostics diagnostics;
    if (!SaveLoadSystem::loadSnapshotFromFile(corePath.string(), snapshot, &diagnostics)) {
      return fail(errorMessage, diagnostics.errorMessage.empty()
        ? "unable to load core city snapshot" : diagnostics.errorMessage);
    }
    CityMap map({snapshot.width,snapshot.height});
    RoadNetwork roads(map);
    EntityStore store;
    PopulationStore population;
    GameplaySessionState session;
    return loadSession(root,sessionPath,map,roads,store,population,session,&snapshot,errorMessage);
  } catch (const std::exception& e) {
    return fail(errorMessage, std::string("invalid gameplay session: ") + e.what());
  }
}

PlayableCityTickState GameplaySessionSystem::advance(
  CityMap& map, RoadNetwork& roads, EntityStore& store,
  PopulationStore& population, GameplaySessionState& session
) {
  PlayableCityTickState state;
  state.tick = session.tick;
  state.budgetPolicy = session.budgetPolicy;
  state.treasuryLedger = session.treasuryLedger;
  state.history = session.history;
  state.milestones = session.milestones;
  state.uniqueProgress = session.uniqueProgress;
  state.alerts = session.alerts;
  state.regionalConnections = session.regionalConnections;
  state.regionalSettlement = session.regionalSettlement;
  state.tourism = session.tourism;
  state.regionalLogisticsEnabled = session.regionalLogisticsEnabled;
  state.transitReport = session.transitReport;
  state.populationTarget = session.populationTarget;
  state.migrationConditions = session.migrationConditions;
  state.populationChange = session.populationChange;
  state.demand = session.demand;
  state.treasuryRevenue = session.treasuryRevenue;
  state.treasuryExpenses = session.treasuryExpenses;
  state.treasuryNet = session.treasuryNet;
  state.treasuryDebt = session.treasuryDebt;
  state.treasuryInterestRemainder = session.treasuryInterestRemainder;
  state.bond = session.bond;
  state.laggedEducationCoverage = session.laggedEducationCoverage;
  state.transitRoutes = session.transitRoutes;
  state.disasters = session.disasters;
  state.deathcareState = {session.fractionalDeaths, session.awaitingDisposition};
  state.districtGrowthModifiers = session.growthModifiers;
  DistrictSystem districts;
  for (const auto& record : session.districts) {
    const auto id = districts.createDistrict(record.name.empty() ? "DISTRICT" : record.name,
                                             {record.x1, record.y1}, {record.x2, record.y2});
    districts.setDistrictArchetype(id, static_cast<DistrictArchetype>(record.archetype));
    districts.setDistrictServiceBudgetCap(id, record.serviceBudgetCap);
    districts.setDistrictHeightCap(id, record.heightCap);
  }
  city_sim::ConstructionState construction;
  construction.extent = session.autonomousExtent;
  construction.emptyZonedCount = session.emptyZonedCount;
  if (session.autonomousGrowth) {
    state.demand = (store.getBuildingCount() > 0 || population.getTotalPopulation() > 0)
      ? CitySimulator::evaluateDemand(store, population)
      : Zoning::calculateDemand(1000u + state.tick * 17u);
    static thread_local ThreadPool pool(std::max(1u,
      std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() - 1 : 2u));
    city_sim::ConstructionOptions constructionOptions;
    constructionOptions.placeFacilities = true;
    constructionOptions.includeUtilities = true;
    constructionOptions.includeWasteDeathcare = true;
    constructionOptions.districts = &districts;
    city_sim::expandConstruction(map, roads, store, population, session.facilities,
                                 state.transitRoutes, construction, pool,
                                 state.demand, constructionOptions);
  }
  PlayableCityTickOptions options;
  options.baseSeed = 1000u + session.simulationSeed - 98765u;
  options.enableDisasters = session.enableDisasters;
  options.districts = &districts;
  playableCityTick(map, roads, store, population, session.facilities,
                   state, session.funds, options);
  if (session.autonomousGrowth)
    city_sim::applyEmptyZonedDelta(construction,
      static_cast<int64_t>(state.buildingsDemolished) - state.buildingsSpawned);
  session.autonomousExtent = construction.extent;
  session.emptyZonedCount = construction.emptyZonedCount;
  session.tick = state.tick;
  session.budgetPolicy = state.budgetPolicy;
  session.treasuryLedger = state.treasuryLedger;
  session.history = state.history;
  session.milestones = state.milestones;
  session.uniqueProgress = state.uniqueProgress;
  session.alerts = state.alerts;
  session.regionalConnections = state.regionalConnections;
  session.regionalSettlement = state.regionalSettlement;
  session.tourism = state.tourism;
  session.regionalLogisticsEnabled = state.regionalLogisticsEnabled;
  session.transitReport = state.transitReport;
  session.populationTarget = state.populationTarget;
  session.migrationConditions = state.migrationConditions;
  session.populationChange = state.populationChange;
  session.demand = state.demand;
  session.treasuryRevenue = state.treasuryRevenue;
  session.treasuryExpenses = state.treasuryExpenses;
  session.treasuryNet = state.treasuryNet;
  session.treasuryDebt = state.treasuryDebt;
  session.treasuryInterestRemainder = state.treasuryInterestRemainder;
  session.bond = state.bond;
  session.laggedEducationCoverage = state.laggedEducationCoverage;
  session.transitRoutes = state.transitRoutes;
  session.disasters = state.disasters;
  session.fractionalDeaths = state.deathcareState.fractionalDeaths;
  session.awaitingDisposition = state.deathcareState.awaitingDisposition;
  session.growthModifiers = state.districtGrowthModifiers;
  return state;
}
