#include <numeric>
#include "src/systems/UtilityNetworkSystem.hpp"
#include "src/systems/EnvironmentSystem.hpp"
#include <tuple>
#include "ServiceSystem.hpp"
#include "src/systems/WasteSystem.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <future>
#include <queue>
#include <string>
#include <unordered_map>

namespace {
uint64_t facilitySignature(const std::vector<ServiceFacility>& facilities) {
  // FNV-1a over fixed-width fields. Surface-discharge quality affects intake
  // capacity; legacy coverage does not depend on quality.
  uint64_t hash = 1469598103934665603ULL;
  auto mix = [&hash](uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
      hash *= 1099511628211ULL;
    }
  };
  mix(static_cast<uint32_t>(facilities.size()));
  for (const ServiceFacility& facility : facilities) {
    mix(static_cast<uint32_t>(facility.type));
    mix(static_cast<uint32_t>(facility.position.x));
    mix(static_cast<uint32_t>(facility.position.y));
    mix(static_cast<uint32_t>(facility.maxTravelDistance));
    if (facility.sewageTreatment) mix(0x54524541u);
    if (facility.clinic) mix(0x434c494eu);
    mix(static_cast<uint32_t>(std::hash<float>{}(facility.quality)));
    mix(static_cast<uint32_t>(facility.powerSource));
    mix(static_cast<uint32_t>(std::hash<float>{}(facility.powerCapacityMW)));
    mix(static_cast<uint32_t>(std::hash<float>{}(facility.emissionsKgPerMWh)));
    mix(static_cast<uint32_t>(std::hash<float>{}(facility.waterSupplyUnits)));
    if (facility.surfaceWater || facility.type == ServiceType::Incinerator
        || facility.type == ServiceType::Garbage || facility.type == ServiceType::Recycling) {
      mix(1u);
      mix(static_cast<uint32_t>(std::hash<float>{}(facility.quality)));
    }
  }
  return hash;
}

int typeIndex(ServiceType type) {
  return static_cast<int>(type);
}

std::string upper(const std::string& raw) {
  std::string normalized = raw;
  std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return normalized;
}


// Multi-source BFS: every seed is a facility of the same type and same
// maxTravelDistance. Covered tiles store min hops to the nearest seed.
// Autonomous placement uses one radius for all facilities of a type, so this
// collapses N single-source BFSes into one O(V+E) pass per (type, radius).
std::unordered_map<Coord, int, Vec2Hash> buildMultiSourceDistanceField(
  const RoadNetwork& roads,
  const std::vector<Coord>& sources,
  int maxDistance
) {
  std::unordered_map<Coord, int, Vec2Hash> distance;
  if (maxDistance < 0 || sources.empty()) {
    return distance;
  }

  if(roads.hasSeparatedRoads()) return roads.distanceField(sources,maxDistance);

  distance.reserve(static_cast<size_t>(std::max(16, maxDistance * maxDistance * 2))
                   * std::max<size_t>(1, sources.size() / 2));

  std::queue<Coord> frontier;
  for (const Coord& start : sources) {
    if (distance.find(start) != distance.end()) {
      continue;
    }
    distance[start] = 0;
    frontier.push(start);
  }

  while (!frontier.empty()) {
    const Coord current = frontier.front();
    frontier.pop();

    const int currentDistance = distance[current];
    if (currentDistance >= maxDistance) {
      continue;
    }

    const RoadNetwork::Node* node = roads.getNode(current);
    if (node == nullptr) {
      continue;
    }

    for (const RoadNodeId& neighborId : node->adjacent) {
      const Coord next = neighborId.coord;
      if (distance.find(next) != distance.end()) {
        continue;
      }

      const int nextDistance = currentDistance + 1;
      if (nextDistance > maxDistance) {
        continue;
      }

      distance[next] = nextDistance;
      frontier.push(next);
    }
  }

  return distance;
}
} // namespace

bool ServiceSystem::parseServiceType(const std::string& raw, ServiceType& outType) {
  const std::string normalized = upper(raw);

  if (normalized == "FIRE") {
    outType = ServiceType::Fire;
    return true;
  }
  if (normalized == "POLICE") {
    outType = ServiceType::Police;
    return true;
  }
  if (normalized == "HEALTH" || normalized == "HOSPITAL") {
    outType = ServiceType::Health;
    return true;
  }
  if (normalized == "EDUCATION" || normalized == "SCHOOL") {
    outType = ServiceType::Education;
    return true;
  }
  if (normalized == "POWER" || normalized == "POWERPLANT") {
    outType = ServiceType::Power;
    return true;
  }
  if (normalized == "WATER" || normalized == "WATERTOWER") {
    outType = ServiceType::Water;
    return true;
  }
  if (normalized == "SANITATION" || normalized == "SEWAGE" || normalized == "WASTEWATER") {
    outType = ServiceType::Sanitation;
    return true;
  }
  if (normalized == "GARBAGE" || normalized == "LANDFILL" || normalized == "WASTE") {
    outType = ServiceType::Garbage;
    return true;
  }
  if (normalized == "RECYCLING" || normalized == "RECYCLE") {
    outType = ServiceType::Recycling;
    return true;
  }
  if (normalized == "CEMETERY" || normalized == "BURIAL") {
    outType = ServiceType::Cemetery;
    return true;
  }
  if (normalized == "INCINERATOR" || normalized == "WASTE_TO_ENERGY") {
    outType = ServiceType::Incinerator;
    return true;
  }
  if (normalized == "CREMATORIUM" || normalized == "CREMATION") {
    outType = ServiceType::Crematorium;
    return true;
  }

  return false;
}

const char* ServiceSystem::serviceTypeToString(ServiceType type, bool surfaceWater, bool sewageTreatment, bool clinic) {
  if (type == ServiceType::Health && clinic) return "Clinic";
  if (sewageTreatment && surfaceWater && type == ServiceType::Sanitation) return "Shore Treatment";
  if (surfaceWater && type == ServiceType::Water) return "Water Intake";
  if (surfaceWater && type == ServiceType::Sanitation) return "Sewage Outlet";
  switch (type) {
    case ServiceType::Fire:
      return "Fire";
    case ServiceType::Police:
      return "Police";
    case ServiceType::Health:
      return "Health";
    case ServiceType::Education:
      return "Education";
    case ServiceType::Power:
      return "Power";
    case ServiceType::Water:
      return "Water";
    case ServiceType::Sanitation:
      return "Sanitation";
    case ServiceType::Garbage:
      return "Garbage";
    case ServiceType::Recycling:
      return "Recycling";
    case ServiceType::Cemetery:
      return "Cemetery";
    case ServiceType::Crematorium:
      return "Crematorium";
    case ServiceType::Incinerator:
      return "Incinerator";
    default:
      return "Unknown";
  }
}

bool ServiceSystem::parsePowerSourceType(const std::string& raw, PowerSourceType& outType) {
  const std::string normalized = upper(raw);
  if (normalized == "GENERIC") outType = PowerSourceType::Generic;
  else if (normalized == "COAL") outType = PowerSourceType::Coal;
  else if (normalized == "GAS" || normalized == "NATURAL_GAS" || normalized == "NATURAL-GAS") outType = PowerSourceType::NaturalGas;
  else if (normalized == "NUCLEAR") outType = PowerSourceType::Nuclear;
  else if (normalized == "SOLAR") outType = PowerSourceType::Solar;
  else if (normalized == "WIND") outType = PowerSourceType::Wind;
  else if (normalized == "HYDRO" || normalized == "HYDROELECTRIC") outType = PowerSourceType::Hydro;
  else if (normalized == "SUBSTATION") outType = PowerSourceType::Substation;
  else return false;
  return true;
}

const char* ServiceSystem::powerSourceTypeToString(PowerSourceType type) {
  switch (type) {
    case PowerSourceType::Generic: return "Generic";
    case PowerSourceType::Coal: return "Coal";
    case PowerSourceType::NaturalGas: return "Natural Gas";
    case PowerSourceType::Nuclear: return "Nuclear";
    case PowerSourceType::Solar: return "Solar";
    case PowerSourceType::Wind: return "Wind";
    case PowerSourceType::Hydro: return "Hydro";
    case PowerSourceType::Substation: return "Substation";
    default: return "Unknown";
  }
}

float ServiceSystem::defaultPowerEmissions(PowerSourceType type) {
  switch (type) {
    case PowerSourceType::Coal: return 1000.0f;
    case PowerSourceType::NaturalGas: return 450.0f;
    case PowerSourceType::Generic: return 400.0f;
    case PowerSourceType::Nuclear: return 12.0f;
    case PowerSourceType::Solar: return 45.0f;
    case PowerSourceType::Wind: return 11.0f;
    case PowerSourceType::Hydro: return 24.0f;
    default: return 0.0f;
  }
}

float ServiceSystem::intakeCleanFraction(
    const RoadNetwork &roads, const std::vector<ServiceFacility> &facilities,
    Coord intake) {
  const auto &map = roads.getCityMap();
  if(map.environment().initialized) return EnvironmentSystem::cleanFraction(map,intake);
  const Coord directions[] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
  std::unordered_map<Coord, float, Vec2Hash> discharge;
  for (const auto &facility : facilities) {
    Coord anchor;
    if (!facility.surfaceWater || facility.sewageTreatment || facility.type != ServiceType::Sanitation ||
        facility.quality <= 0 ||
        !roads.resolveRoadAnchor(facility.position, anchor))
      continue;
    for (const auto delta : directions) {
      const auto pos =
          Coord{facility.position.x + delta.x, facility.position.y + delta.y};
      if (map.isValid(pos) && map.getTile(pos).type == 2)
        discharge[pos] =
            std::max(discharge[pos], std::clamp(facility.quality, 0.f, 1.f));
    }
  }
  bool shoreline = false;
  std::queue<std::pair<Coord, int>> frontier;
  std::unordered_map<Coord, int, Vec2Hash> visited;
  for (const auto delta : directions) {
    const auto pos = Coord{intake.x + delta.x, intake.y + delta.y};
    if (map.isValid(pos) && map.getTile(pos).type == 2) {
      shoreline = true;
      visited[pos] = 0;
      frontier.push({pos, 0});
    }
  }
  if (!shoreline)
    return 0.f;
  if (discharge.empty())
    return 1.f;
  float exposure = 0.f;
  while (!frontier.empty()) {
    const auto [pos, distance] = frontier.front();
    frontier.pop();
    const auto source = discharge.find(pos);
    if (source != discharge.end())
      exposure = std::max(exposure, source->second * (1.f - distance / 13.f));
    if (distance == 12)
      continue;
    for (const auto delta : directions) {
      const auto next = Coord{pos.x + delta.x, pos.y + delta.y};
      if (!map.isValid(next) || map.getTile(next).type != 2 ||
          visited.count(next))
        continue;
      visited[next] = distance + 1;
      frontier.push({next, distance + 1});
    }
  }
  return 1.f - 0.9f * exposure;
}

void ServiceSystem::buildCache(
  const RoadNetwork& roads,
  const std::vector<ServiceFacility>& facilities,
  ServiceCoverageCache& cache,
  bool boundedDepartments
) {
  cache.boundedDepartments = boundedDepartments;
  cache.citywideHealth=cache.citywideEducation=false;
  cache.departmentSites.clear();
  cache.departmentFactors.clear();
  cache.departments = {};
  cache.entries.clear();
  cache.wasteFacilities.clear();
  cache.utilityFacilities=facilities;
  cache.usesPipeNetworks=roads.getCityMap().pipeNetworksEnabled();
  cache.powerGenerationCapacityMW = 0.0f;
  cache.powerWeightedEmissions = 0.0f;
  cache.waterSupplyUnits = 0.0f;
  cache.schoolSeats = 0.0f;
  cache.hospitalBeds = 0.0f;
  cache.clinicVisitCapacity = 0.0f;
  cache.entries.reserve(facilities.size());

  // Group road-anchored facilities by (type, maxTravelDistance). Equal-radius
  // groups (the common autonomous-placement case) share one multi-source BFS.
  struct GroupKey {
    ServiceType type = ServiceType::Fire;
    int maxTravelDistance = 0;
    bool clinic = false;
    bool operator==(const GroupKey& o) const {
      return type == o.type && maxTravelDistance == o.maxTravelDistance && clinic == o.clinic;
    }
  };
  struct GroupKeyHash {
    size_t operator()(const GroupKey& k) const {
      return hashCombine(hashCombine(static_cast<size_t>(k.type), static_cast<size_t>(k.maxTravelDistance)), static_cast<size_t>(k.clinic));
    }
  };

  std::unordered_map<GroupKey, std::vector<Coord>, GroupKeyHash> groups;
  groups.reserve(facilities.size());

  const auto& environmentMap=roads.getCityMap();
  const auto waterCapacities=environmentMap.environment().initialized ?
    EnvironmentSystem::waterCapacities(environmentMap,facilities) : std::vector<float>{};
  size_t facilityIndex=0;
  for (const ServiceFacility& facility : facilities) {
    const auto currentIndex=facilityIndex++;
    if (facility.type == ServiceType::Education)
      cache.schoolSeats += 800.0f * std::clamp(facility.quality, 0.0f, 1.0f);
    if (facility.type == ServiceType::Health) {
      if (facility.clinic) cache.clinicVisitCapacity += 200.0f * std::clamp(facility.quality, 0.0f, 1.0f);
      else cache.hospitalBeds += 400.0f * std::clamp(facility.quality, 0.0f, 1.0f);
    }
    // Generation exists independently of road-based distribution coverage.
    // A disconnected plant still contributes to the city's installed source
    // mix, while buildings only receive Power coverage through the graph.
    if (facility.type == ServiceType::Power) {
      const float capacity = std::max(0.0f, facility.powerCapacityMW)*
        (facility.powerSource==PowerSourceType::Wind ? EnvironmentSystem::windPowerFactor(environmentMap,facility.position) : 1.f);
      cache.powerGenerationCapacityMW += capacity;
      cache.powerWeightedEmissions += capacity * std::max(0.0f, facility.emissionsKgPerMWh);
    } else if (facility.type == ServiceType::Water) {
      const float clean = facility.surfaceWater
        ? intakeCleanFraction(roads, facilities, facility.position) : 1.f;
      cache.waterSupplyUnits += waterCapacities.empty() ? std::max(0.0f, facility.waterSupplyUnits)*clean : waterCapacities[currentIndex];
    }
    if (facility.type == ServiceType::Garbage || facility.type == ServiceType::Recycling)
      cache.wasteFacilities.push_back(facility);
    Coord anchor;
    if (!roads.resolveRoadAnchor(facility.position, anchor)) {
      continue;
    }
    if (boundedDepartments && departmentIndex(facility.type) >= 0) {
      cache.departmentSites.push_back({facility.type, facility.position,
        departmentCapacity(facility.type) * std::clamp(facility.quality, 0.f, 1.f)*
          (facility.type==ServiceType::Sanitation && facility.surfaceWater ? EnvironmentSystem::drainageFactor(environmentMap,facility.position) : 1.f),
        buildMultiSourceDistanceField(roads, {anchor}, facility.maxTravelDistance)});
    }
    groups[{facility.type, facility.maxTravelDistance, facility.clinic}].push_back(anchor);
    if (facility.type == ServiceType::Incinerator) cache.wasteFacilities.push_back(facility);
    if (facility.type == ServiceType::Incinerator) {
      groups[{ServiceType::Power, facility.maxTravelDistance}].push_back(anchor);
    }
  }

  for (auto& [key, sources] : groups) {
    auto distField = buildMultiSourceDistanceField(roads, sources, key.maxTravelDistance);
    if (!distField.empty()) {
      cache.entries.push_back(
          {key.type, std::move(distField), key.maxTravelDistance, key.clinic});
    }
  }

  cache.builtForFacilityCount = facilities.size();
  cache.builtForFacilitySignature = facilitySignature(facilities);
  cache.builtForEnvironmentTick=environmentMap.environment().initialized ? environmentMap.environment().tick+1 : 0;
  cache.builtForTopologyVersion = roads.getTopologyVersion();
  cache.cachedStoreMutationVersion = static_cast<uint64_t>(-1);

  // Merge all entries' fields into one nearest-any-facility lookup, done
  // once per rebuild instead of once per query. Also merge Power/Water
  // entries into their own type-restricted lookups (see the header comment
  // on nearestPowerDistance/nearestWaterDistance).
  auto mergeInto = [](std::unordered_map<Coord, int, Vec2Hash>& target,
                      const std::unordered_map<Coord, int, Vec2Hash>& source) {
    for (const auto& [coord, dist] : source) {
      auto it = target.find(coord);
      if (it == target.end()) {
        target.emplace(coord, dist);
      } else if (dist < it->second) {
        it->second = dist;
      }
    }
  };

  cache.nearestAnyDistance.clear();
  cache.nearestPowerDistance.clear();
  cache.nearestWaterDistance.clear();
  cache.coverageMask.clear();
  for (const ServiceCoverageCache::Entry& entry : cache.entries) {
    mergeInto(cache.nearestAnyDistance, entry.distanceField);
    if (entry.type == ServiceType::Power) {
      mergeInto(cache.nearestPowerDistance, entry.distanceField);
    } else if (entry.type == ServiceType::Water) {
      mergeInto(cache.nearestWaterDistance, entry.distanceField);
    }
    const ServiceCoverageMask bit =
      static_cast<ServiceCoverageMask>(1u << typeIndex(entry.type));
    for (const auto& [coord, dist] : entry.distanceField) {
      (void)dist;
      cache.coverageMask[coord] |= bit;
    }
  }
}

void ServiceSystem::refreshWasteStorage(const std::vector<ServiceFacility>& facilities,
  ServiceCoverageCache& cache) {
  // Volume changes do not invalidate road-distance fields.
  for (auto& cached : cache.wasteFacilities) {
    if (cached.type != ServiceType::Garbage) continue;
    const auto current = std::find_if(facilities.begin(), facilities.end(), [&](const auto& f) {
      return f.type == cached.type && f.position == cached.position;
    });
    if (current != facilities.end()) {
      cached.landfillRemaining = current->landfillRemaining;
      cached.landfillLastFill = current->landfillLastFill;
    }
  }
  // Closed collection departments retain their physical stock. Incinerators
  // may burn it, but zero quality prevents new deposits at an unfunded site.
  for (const auto& facility : facilities) {
    if (facility.type != ServiceType::Garbage) continue;
    const auto found = std::find_if(cache.wasteFacilities.begin(), cache.wasteFacilities.end(),
      [&](const auto& f) { return f.type == facility.type && f.position == facility.position; });
    if (found == cache.wasteFacilities.end()) {
      auto stored = facility;
      stored.quality = 0.f;
      cache.wasteFacilities.push_back(stored);
    }
  }
}

bool ServiceSystem::isCacheValid(
  const RoadNetwork& roads,
  const std::vector<ServiceFacility>& facilities,
  const ServiceCoverageCache& cache
) {
  return cache.usesPipeNetworks==roads.getCityMap().pipeNetworksEnabled() && cache.builtForFacilityCount == facilities.size()
      && cache.builtForFacilitySignature == facilitySignature(facilities)
      && cache.builtForTopologyVersion == roads.getTopologyVersion()
      && cache.builtForEnvironmentTick==(roads.getCityMap().environment().initialized ? roads.getCityMap().environment().tick+1 : 0);
}

bool ServiceSystem::isResultCacheValid(
  const EntityStore& store,
  const ServiceCoverageCache& cache
) {
  // O(1): EntityStore advances mutationVersion on every structural edit
  // (create/remove/clear/upsert). A full building-position fingerprint was
  // previously rehashed on every validity check and dominated large cities
  // even on pure cache hits.
  return !cache.usesPipeNetworks && !cache.boundedDepartments && cache.cachedStoreMutationVersion == store.getMutationVersion()
    && std::none_of(cache.wasteFacilities.begin(), cache.wasteFacilities.end(),
      [](const ServiceFacility& f) { return f.type == ServiceType::Incinerator; });
}

void ServiceSystem::storeCachedResult(
  const EntityStore& store,
  const ServiceCoverageSummary& result,
  ServiceCoverageCache& cache
) {
  cache.cachedStoreMutationVersion = store.getMutationVersion();
  cache.cachedResult = result;
}

ServiceCoverageSummary ServiceSystem::evaluateCoverage(
  const EntityStore& store,
  const RoadNetwork& roads,
  const std::vector<ServiceFacility>& facilities
) {
  ServiceCoverageCache cache;
  buildCache(roads, facilities, cache);
  return evaluateFromCache(store, roads, cache);
}

ServiceCoverageSummary ServiceSystem::evaluateFromCache(
  const EntityStore& store,
  const RoadNetwork& roads,
  const ServiceCoverageCache& cache,
  ThreadPool* pool
) {
  return evaluateFromCache(store, roads, cache, pool, true);
}

float ServiceSystem::powerGenerationFromCache(
  const EntityStore& store, const RoadNetwork& roads, const ServiceCoverageCache& cache
) {
  // Waste-to-energy depends on waste coverage and stock, not pipe flow.
  return evaluateFromCache(store, roads, cache, nullptr, false).powerGenerationMW;
}

ServiceCoverageSummary ServiceSystem::evaluateFromCache(
  const EntityStore& store,
  const RoadNetwork& roads,
  const ServiceCoverageCache& cache,
  ThreadPool* pool,
  bool evaluatePipes
) {
  ServiceCoverageSummary summary;
  summary.citywideHealth=cache.citywideHealth;
  summary.citywideEducation=cache.citywideEducation;
  if(cache.citywideHealth) summary.healthCoverage=1.f;
  if(cache.citywideEducation) summary.educationCoverage=1.f;
  summary.boundedDepartments = cache.boundedDepartments;
  summary.departments = cache.departments;
  summary.totalBuildings = store.countOfType(BuildingType::Residential) +
    store.countOfType(BuildingType::Commercial) + store.countOfType(BuildingType::Industrial) +
    store.countOfType(BuildingType::Office);
  summary.schoolSeats = cache.schoolSeats;
  summary.hospitalBeds = cache.hospitalBeds;
  summary.clinicVisitCapacity = cache.clinicVisitCapacity;
  summary.powerGenerationMW = cache.powerGenerationCapacityMW;
  summary.powerEmissionsKgPerMWh = summary.powerGenerationMW > 0.0f
    ? cache.powerWeightedEmissions / summary.powerGenerationMW
    : 0.0f;
  if (summary.totalBuildings == 0) {
    const auto waste = WasteSystem::evaluate(store, cache.wasteFacilities, summary);
    summary.powerGenerationMW += waste.powerGenerationMW;
    if (summary.powerGenerationMW > 0.f)
      summary.powerEmissionsKgPerMWh = (cache.powerWeightedEmissions
        + waste.powerGenerationMW * waste.emissionsKgPerMWh) / summary.powerGenerationMW;
    summary.satisfaction = 0.5f;
    return summary;
  }

  // Collect building pointers from type indices (no full hash-map walk).
  std::vector<const Building*> buildings;
  buildings.reserve(summary.totalBuildings);
  static constexpr BuildingType kTypes[] = {
    BuildingType::Residential, BuildingType::Commercial,
    BuildingType::Industrial, BuildingType::Office
  };
  for (BuildingType type : kTypes) {
    for (EntityId id : store.idsByBuildingType(type)) {
      if (const Building* b = store.getBuilding(id)) {
        buildings.push_back(b);
      }
    }
  }

  // "Serviced" (and the count feeding it) deliberately covers only the
  // original four types (Fire/Police/Health/Education) - utilities are
  // tracked in the same byType array for symmetry but excluded from `any`,
  // so manually placing a utility facility (e.g. via --place-facility
  // POWER or SANITATION) can never change servicedBuildings/overallCoverage for a caller
  // who isn't otherwise using utilities.
  // Civic types occupy the low 4 bits of ServiceCoverageMask (Fire..Education).
  constexpr ServiceCoverageMask kCivicCoverageMask = 0x0Fu;

  struct Partial {
    uint32_t serviced = 0;
    std::array<float, kServiceTypeCount> byType{};
    float powerDemandMW = 0.0f;
    float waterDemand = 0.0f;
  };

  // Evaluate a contiguous slice of the buildings vector. One coverageMask
  // lookup per building replaces scanning every facility distance field.
  auto evalSlice = [&](size_t begin, size_t end) {
    Partial p;
    for (size_t i = begin; i < end; ++i) {
      const Building* building = buildings[i];
      const float demand = utilityDemandFor(*building);
      p.powerDemandMW += demand;
      p.waterDemand += demand;

      Coord anchor{-1,-1};
      (void)roads.resolveRoadAnchor(building->position, anchor);
      const ServiceCoverageMask bits = coverageMaskAt(cache,anchor);
      if(!bits) continue;
      bool anyCivic = false;
      for (size_t t = 0; t < kServiceTypeCount; ++t) {
        if ((bits & static_cast<ServiceCoverageMask>(1u << t)) != 0) {
          const float factor = departmentFactorAt(cache, static_cast<ServiceType>(t), building->position);
          p.byType[t] += factor;
          if ((static_cast<ServiceCoverageMask>(1u << t) & kCivicCoverageMask) && factor > 0.f) anyCivic = true;
        }
      }
      if (anyCivic) ++p.serviced;
    }
    return p;
  };

  const size_t n = buildings.size();
  // Work is O(buildings) now (one mask lookup each); fan out once the set is
  // large enough to amortize pool submission.
  const size_t nChunks = (pool != nullptr && n >= 2048)
    ? std::min(static_cast<size_t>(pool->threadCount()), (n + 255) / 256)
    : 1;

  std::array<float, kServiceTypeCount> coveredByType{};

  if (nChunks <= 1) {
    const Partial p = evalSlice(0, n);
    summary.servicedBuildings = p.serviced;
    coveredByType = p.byType;
    summary.powerDemandMW = p.powerDemandMW;
    summary.waterDemand = p.waterDemand;
  } else {
    std::vector<std::future<Partial>> futures;
    futures.reserve(nChunks);
    const size_t chunkSize = (n + nChunks - 1) / nChunks;
    for (size_t c = 0; c < nChunks; ++c) {
      const size_t begin = c * chunkSize;
      const size_t end = std::min(begin + chunkSize, n);
      if (begin >= end) break;
      futures.push_back(pool->submit([=, &evalSlice]() { return evalSlice(begin, end); }));
    }
    for (auto& f : futures) {
      const Partial p = f.get();
      summary.servicedBuildings += p.serviced;
      summary.powerDemandMW += p.powerDemandMW;
      summary.waterDemand += p.waterDemand;
      for (size_t t = 0; t < kServiceTypeCount; ++t) coveredByType[t] += p.byType[t];
    }
  }

  const auto& utilityMap=roads.getCityMap();
  const bool usePipes = evaluatePipes && utilityMap.pipeNetworksEnabled();
  UtilityNetworkResult pipeResult;
  if(usePipes) {
    pipeResult=UtilityNetworkSystem::evaluate(utilityMap,store,cache.utilityFacilities);
    coveredByType[typeIndex(ServiceType::Water)]=0;coveredByType[typeIndex(ServiceType::Sanitation)]=0;
    for(const auto* building:buildings) {
      if(!utilityMap.isValid(building->position)) continue;
      const auto i=static_cast<size_t>(building->position.y)*utilityMap.getDimensions().x+building->position.x;
      coveredByType[typeIndex(ServiceType::Water)]+=pipeResult.waterConnected[i]?1.f:0.f;
      coveredByType[typeIndex(ServiceType::Sanitation)]+=pipeResult.sewerConnected[i]?1.f:0.f;
    }
  }
  const float denom = static_cast<float>(summary.totalBuildings);
  summary.fireCoverage      = coveredByType[typeIndex(ServiceType::Fire)]      / denom;
  summary.policeCoverage    = coveredByType[typeIndex(ServiceType::Police)]    / denom;
  summary.healthCoverage    = coveredByType[typeIndex(ServiceType::Health)]    / denom;
  if (cache.clinicVisitCapacity > 0.f) {
    double residents=0, clinicReach=0, hospitalReach=0;
    for (const auto id : store.idsByBuildingType(BuildingType::Residential)) {
      const auto& b=*store.getBuilding(id);
      const double people=std::max(0,b.occupancy);
      Coord anchor{-1,-1}; roads.resolveRoadAnchor(b.position,anchor);
      residents+=people;
      clinicReach+=people*(healthcareStrength(cache,anchor,true)>0.f ? 1.0 : 0.0);
      hospitalReach+=people*healthcareStrength(cache,anchor,false);
    }
    if (residents>0) {
      summary.clinicCoverage=static_cast<float>(clinicReach/residents);
      summary.hospitalCoverage=static_cast<float>(hospitalReach/residents);
    }
  }
  summary.educationCoverage = coveredByType[typeIndex(ServiceType::Education)] / denom;
  if(cache.citywideHealth) summary.healthCoverage=1.f;
  if(cache.citywideEducation) summary.educationCoverage=1.f;
  if(cache.citywideHealth || cache.citywideEducation) summary.servicedBuildings=summary.totalBuildings;
  summary.powerCoverage     = coveredByType[typeIndex(ServiceType::Power)]     / denom;
  summary.waterCoverage     = coveredByType[typeIndex(ServiceType::Water)]     / denom;
  summary.sanitationCoverage = coveredByType[typeIndex(ServiceType::Sanitation)] / denom;
  summary.garbageCoverage    = coveredByType[typeIndex(ServiceType::Garbage)] / denom;
  summary.recyclingCoverage  = coveredByType[typeIndex(ServiceType::Recycling)] / denom;
  summary.cemeteryCoverage   = coveredByType[typeIndex(ServiceType::Cemetery)] / denom;
  summary.crematoriumCoverage = coveredByType[typeIndex(ServiceType::Crematorium)] / denom;
  summary.incineratorCoverage = coveredByType[typeIndex(ServiceType::Incinerator)] / denom;
  const auto waste = std::any_of(cache.wasteFacilities.begin(), cache.wasteFacilities.end(),
    [](const ServiceFacility& f) { return f.type == ServiceType::Incinerator; })
    ? WasteSystem::evaluate(store, cache.wasteFacilities, summary) : WasteSummary{};
  const float weightedEmissions = cache.powerWeightedEmissions
    + waste.powerGenerationMW * waste.emissionsKgPerMWh;
  summary.powerGenerationMW += waste.powerGenerationMW;
  summary.powerEmissionsKgPerMWh = summary.powerGenerationMW > 0.f
    ? weightedEmissions / summary.powerGenerationMW : 0.f;
  summary.powerSupplyRatio = summary.powerDemandMW > 0.0f
    ? std::min(1.0f, summary.powerGenerationMW / summary.powerDemandMW)
    : 1.0f;
  summary.waterSupply = cache.waterSupplyUnits;
  summary.waterSupplyRatio = summary.waterDemand > 0.0f
    ? std::min(1.0f, summary.waterSupply / summary.waterDemand)
    : 1.0f;
  if(usePipes) {
    const double delivered=std::accumulate(pipeResult.sourceUsed.begin(),pipeResult.sourceUsed.end(),0.);
    summary.waterSupplyRatio=summary.waterDemand>0 ? float(std::min(1.,delivered/summary.waterDemand)) : 1.f;
  }
  // Deliberately unchanged: only the original four types feed
  // overallCoverage/satisfaction (see the Partial/hit comment above).
  summary.overallCoverage   = (summary.fireCoverage + summary.policeCoverage +
                                summary.healthCoverage + summary.educationCoverage) / 4.0f;
  summary.satisfaction = std::clamp(0.25f + summary.overallCoverage * 0.75f, 0.0f, 1.0f);
  return summary;
}

void ServiceSystem::applyToMetrics(const ServiceCoverageSummary& summary, CityMetrics& metrics) {
  metrics.serviceCoverage = summary.overallCoverage;
  metrics.serviceSatisfaction = summary.satisfaction;

  const float happinessDelta = (summary.satisfaction - 0.5f) * 0.25f;
  metrics.happiness = std::clamp(metrics.happiness + happinessDelta, 0.0f, 1.0f);
}

void ServiceSystem::applyCivicCapacity(ServiceCoverageSummary& summary,
  uint32_t housedPopulation, float illnessRate) {
  summary.schoolDemand = static_cast<float>(housedPopulation) * 0.2f;
  if(summary.citywideEducation) summary.schoolSeats=std::max(summary.schoolSeats,summary.schoolDemand);
  const float seatRatio = summary.schoolDemand > 0.f
    ? summary.schoolSeats / summary.schoolDemand : 1.f;
  summary.effectiveEducationCoverage = summary.schoolSeats > 0.f
    ? std::min(summary.educationCoverage, seatRatio) : 0.f;
  if(summary.citywideEducation) summary.effectiveEducationCoverage=1.f;
  summary.schoolSeatsUsed = summary.schoolDemand * summary.effectiveEducationCoverage;
  summary.patientDemand = illnessRate > 0.f
    ? std::max(1.f, static_cast<float>(housedPopulation) * illnessRate * kPatientShare) : 0.f;
  summary.criticalPatientDemand=summary.patientDemand*kCriticalPatientShare;
  summary.outpatientDemand=summary.patientDemand-summary.criticalPatientDemand;
  summary.clinicVisitsUsed=std::min(summary.clinicVisitCapacity,summary.outpatientDemand*summary.clinicCoverage);
  // Only noncritical visits may be diverted; serious cases always need beds.
  summary.patientDemand-=summary.clinicVisitsUsed;
  if(summary.citywideHealth) summary.hospitalBeds=std::max(summary.hospitalBeds,summary.patientDemand);
  summary.hospitalCapacityFactor = summary.patientDemand > 0.f
    ? std::min(1.f, summary.hospitalBeds / summary.patientDemand) : 1.f;
  summary.hospitalBedsUsed = std::min(summary.hospitalBeds, summary.patientDemand);
}

float ServiceSystem::healthcareStrength(const ServiceCoverageCache& cache, Coord anchor, bool clinic) {
  if (!clinic && cache.citywideHealth) return 1.f;
  float result=0;
  for (const auto& entry:cache.entries) {
    if (entry.type!=ServiceType::Health || entry.clinic!=clinic) continue;
    const auto found=entry.distanceField.find(anchor);
    if(found!=entry.distanceField.end()) result=std::max(result,std::clamp(1.f-
      static_cast<float>(found->second)/(static_cast<float>(std::max(0,entry.maxTravelDistance))+1.f),0.f,1.f));
  }
  return result;
}

float ServiceSystem::coverageStrength(const ServiceCoverageCache &cache, ServiceType type,
               Coord anchor) {
  if((type==ServiceType::Health && cache.citywideHealth) ||
     (type==ServiceType::Education && cache.citywideEducation)) return 1.f;
  float result = 0.0f;
  for (const auto &entry : cache.entries) {
    if (entry.type != type)
      continue;
    const auto it = entry.distanceField.find(anchor);
    if (it == entry.distanceField.end())
      continue;
    const float strength =
        1.0f -
        static_cast<float>(it->second) /
            (static_cast<float>(std::max(0, entry.maxTravelDistance)) + 1.0f);
    result = std::max(result, std::clamp(strength, 0.0f, 1.0f));
  }
  return result;
}


float ServiceSystem::departmentFactorAt(const ServiceCoverageCache& cache, ServiceType type, Coord position) {
  const int index = departmentIndex(type);
  if (!cache.boundedDepartments || index < 0) return 1.f;
  const auto found = cache.departmentFactors.find(position);
  // Empty buildings/new zones consume no occupants and keep their reach.
  return found == cache.departmentFactors.end() ? 1.f : found->second[static_cast<size_t>(index)];
}

void ServiceSystem::allocateDepartmentCapacity(const EntityStore& store, const RoadNetwork& roads,
    ServiceCoverageCache& cache) {
  cache.departmentFactors.clear();
  cache.departments = {};
  if (!cache.boundedDepartments) return;
  cache.residentOccupants=0;
  std::sort(cache.departmentSites.begin(), cache.departmentSites.end(), [](const auto& a, const auto& b) {
    return std::tie(a.type,a.position.x,a.position.y,a.capacity) < std::tie(b.type,b.position.x,b.position.y,b.capacity);
  });
  struct Occupants { EntityId id; Coord position, anchor; bool anchored; double demand; };
  std::vector<Occupants> buildings;
  for (const auto& [id, building] : store.getBuildings()) {
    if (building.occupancy <= 0) continue;
    if(building.type==BuildingType::Residential)
      cache.residentOccupants+=static_cast<uint64_t>(building.occupancy);
    Coord anchor{};
    buildings.push_back({id,building.position,anchor,false,static_cast<double>(building.occupancy)});
    auto& b = buildings.back();
    b.anchored = roads.resolveRoadAnchor(b.position,b.anchor);
  }
  std::sort(buildings.begin(),buildings.end(),[](const auto& a,const auto& b){return a.id < b.id;});
  for (const auto& b : buildings) {
    cache.departmentFactors.emplace(b.position,std::array<float,3>{});
    for (auto& summary : cache.departments) summary.demand += b.demand;
  }
  struct Candidate { int distance; size_t building, site; };
  for (size_t type = 0; type < cache.departments.size(); ++type) {
    auto& summary = cache.departments[type];
    std::vector<Candidate> candidates;
    std::vector<double> available(cache.departmentSites.size(),0.0), remaining;
    remaining.reserve(buildings.size());
    for (const auto& b : buildings) remaining.push_back(b.demand);
    std::vector<bool> reachable(buildings.size(),false);
    for (size_t site = 0; site < cache.departmentSites.size(); ++site) {
      const auto& facility = cache.departmentSites[site];
      if (departmentIndex(facility.type) != static_cast<int>(type)) continue;
      summary.capacity += facility.capacity;
      available[site] = facility.capacity;
      for (size_t building = 0; building < buildings.size(); ++building) {
        const auto& b = buildings[building];
        if (!b.anchored) continue;
        const auto found = facility.distances.find(b.anchor);
        if (found != facility.distances.end()) {
          candidates.push_back({found->second,building,site});
          reachable[building] = true;
        }
      }
    }
    std::sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b) {
      return std::tie(a.distance,a.building,a.site) < std::tie(b.distance,b.building,b.site);
    });
    for (const auto& candidate : candidates) {
      auto& demand = remaining[candidate.building];
      auto& capacity = available[candidate.site];
      const double served = std::min(demand,capacity);
      demand -= served; capacity -= served;
    }
    for (size_t i = 0; i < buildings.size(); ++i) {
      if (reachable[i]) summary.reachable += buildings[i].demand;
      summary.unserved += remaining[i];
      const double served = buildings[i].demand - remaining[i];
      summary.served += served;
      cache.departmentFactors.at(buildings[i].position)[type] = static_cast<float>(served / buildings[i].demand);
    }
  }
}
