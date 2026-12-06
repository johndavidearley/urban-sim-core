#include "src/systems/EnvironmentSystem.hpp"
#include "src/world/TerrainGenerator.hpp"

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <functional>
#include <queue>
#include <cstdlib>
#include <vector>

#include "src/core/Random.hpp"

TerrainStats TerrainGenerator::generate(CityMap& map, uint32_t seed, const TerrainParams& params) {
  TerrainStats stats;

  const glm::ivec2 dims = map.getDimensions();
  const int width = dims.x;
  const int height = dims.y;
  const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
  if (count == 0) {
    return stats;
  }

  DeterministicRandom rng(seed);

  // 1. Seed a per-tile random height field.
  std::vector<int> field(count);
  for (size_t i = 0; i < count; ++i) {
    field[i] = static_cast<int>(rng.integer(0, 255));
  }

  // 2. Box-blur so low/high regions form coherent basins and ridges rather
  //    than salt-and-pepper noise.
  std::vector<int> blurred(count);
  for (int pass = 0; pass < std::max(0, params.smoothingPasses); ++pass) {
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        int sum = 0;
        int n = 0;
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            const int nx = x + dx;
            const int ny = y + dy;
            if (nx < 0 || ny < 0 || nx >= width || ny >= height) {
              continue;
            }
            sum += field[static_cast<size_t>(ny) * width + nx];
            ++n;
          }
        }
        blurred[static_cast<size_t>(y) * width + x] = sum / n;
      }
    }
    field.swap(blurred);
  }

  // 3. Order tiles by height (index as a deterministic tiebreaker) so we can
  //    take exact-count lowest tiles as water and highest as terrain.
  std::vector<size_t> order(count);
  std::iota(order.begin(), order.end(), size_t{0});
  std::sort(order.begin(), order.end(), [&field](size_t a, size_t b) {
    if (field[a] != field[b]) {
      return field[a] < field[b];
    }
    return a < b;
  });

  const float waterFrac = std::clamp(params.waterFraction, 0.0f, 1.0f);
  const float terrainFrac = std::clamp(params.terrainFraction, 0.0f, 1.0f);
  size_t waterCount = static_cast<size_t>(waterFrac * static_cast<float>(count));
  size_t terrainCount = static_cast<size_t>(terrainFrac * static_cast<float>(count));
  // 4. Reset to empty, then stamp the water (lowest) and terrain (highest) bands.
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      map.getTile({x, y}).type = 0;
    }
  }

  auto coordOf = [width](size_t index) -> Coord {
    return Coord{static_cast<int>(index % static_cast<size_t>(width)),
                 static_cast<int>(index / static_cast<size_t>(width))};
  };
  const auto reserved = [&](Coord pos) {
    return (params.buildArea && params.buildArea->contains(pos)) ||
           (params.roadCorridor && params.roadCorridor->contains(pos));
  };

  // A continuous meandering river feeds a broad lake. Grow its shoreline
  // from a connected frontier, rather than selecting disconnected low pixels.
  std::vector<bool> water(count, false);
  size_t placed = 0;
  auto stamp = [&](int x, int y) {
    const size_t index = static_cast<size_t>(y) * width + x;
    if (!water[index] && placed < waterCount && !reserved({x, y})) {
      water[index] = true;
      ++placed;
    }
  };
  const int radius = std::max(0, width / 64);
  int riverMin = std::min(width - 1, width * 2 / 3);
  const int riverMax = std::min(width - 1, width * 9 / 10);
  if (params.buildArea && params.buildArea->max.x < riverMax - radius)
    riverMin = std::max(riverMin, params.buildArea->max.x + radius + 1);
  int riverX = std::clamp(width * 3 / 4, riverMin, riverMax);
  const int lakeX = riverX;
  const int lakeY = height / 2;
  for (int y = 0; y < height && placed < waterCount; ++y) {
    const int previousX = riverX;
    riverX = std::clamp(riverX + static_cast<int>(rng.integer(0, 2)) - 1,
                        riverMin, riverMax);
    stamp(previousX, y); // join adjacent rows even on narrow maps
    for (int x = std::max(0, riverX - radius);
         x <= std::min(width - 1, riverX + radius); ++x) stamp(x, y);
  }
  using Candidate = std::pair<int, size_t>;
  std::priority_queue<Candidate, std::vector<Candidate>, std::greater<Candidate>> frontier;
  std::vector<bool> queued(count, false);
  auto enqueue = [&](int x, int y) {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    const size_t index = static_cast<size_t>(y) * width + x;
    if (water[index] || queued[index] || reserved({x, y})) return;
    queued[index] = true;
    const int score = field[index] + 5 * (std::abs(x - lakeX) + std::abs(y - lakeY));
    frontier.push({score, index});
  };
  auto neighbors = [&](Coord pos) {
    enqueue(pos.x - 1, pos.y); enqueue(pos.x + 1, pos.y);
    enqueue(pos.x, pos.y - 1); enqueue(pos.x, pos.y + 1);
  };
  for (size_t i = 0; i < count; ++i) if (water[i]) neighbors(coordOf(i));
  while (placed < waterCount && !frontier.empty()) {
    const auto index = frontier.top().second;
    frontier.pop();
    const auto pos = coordOf(index);
    stamp(pos.x, pos.y);
    neighbors(pos);
  }
  for (size_t i = 0; i < count; ++i)
    if (water[i]) map.getTile(coordOf(i)).type = 2;
  size_t hills = 0;
  for (auto it = order.rbegin(); it != order.rend() && hills < terrainCount; ++it) {
    if (water[*it] || reserved(coordOf(*it))) continue;
    map.getTile(coordOf(*it)).type = 1;
    ++hills;
  }

  map.environment()={};
  EnvironmentSystem::initialize(map,seed);
  const auto range=std::minmax_element(field.begin(),field.end());
  const float span=float(std::max(1,*range.second-*range.first));
  for(size_t i=0;i<count;++i) {
    const auto p=coordOf(i);auto& cell=map.environment(p);
    const float variation=float(field[i]-*range.first)/span;
    if(map.getTile(p).type==2) {
      cell.bedMeters+=(variation-.5f)*.04f;cell.terrainMeters=cell.bedMeters+2.f;
    } else if (!reserved(p)) {
      cell.terrainMeters += (map.getTile(p).type == 1 ? 18.f : 1.f) * variation;
    }
  }
  EntityStore empty;EnvironmentSystem::updateWind(map,empty);

  stats.waterTiles = static_cast<uint32_t>(placed);
  stats.terrainTiles = static_cast<uint32_t>(hills);
  stats.buildableTiles = static_cast<uint32_t>(count - placed - hills);
  return stats;
}
