#pragma once

#include "src/networks/RoadNetwork.hpp"
#include "src/world/TerrainGenerator.hpp"

namespace starter_highway {
inline Coord gateway(const CityMap& map) { return {0, map.getDimensions().y / 2}; }
inline Coord junction(const CityMap& map) {
  return {map.getDimensions().x / 2, gateway(map).y};
}
inline TerrainBuildArea corridor(const CityMap& map) { return {gateway(map), junction(map)}; }

inline void build(RoadNetwork& roads) {
  const auto& map = roads.getCityMap();
  const Coord end = junction(map);
  for (int x = 0; x < end.x; ++x) {
    const Coord from{x, end.y}, to{x + 1, end.y};
    roads.buildRoad(from, to);
    roads.setRoadClass(from, to, x + 2 < end.x ? RoadClass::Highway : RoadClass::Arterial);
  }
  roads.updateConnectivity(gateway(map));
}

inline bool needsFirstStreet(const CityMap& map, const RoadNetwork& roads) {
  const Coord entry = gateway(map);
  const Coord next{1, entry.y};
  return roads.getRoadCount() == static_cast<size_t>(junction(map).x) &&
         roads.hasRoad(entry, next) && roads.getRoadClass(entry, next) == RoadClass::Highway;
}
}
