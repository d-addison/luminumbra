#pragma once

#include "systems/SHIELD_WorldSystem.h"

#include <cstddef>
#include <nlohmann/json.hpp>
#include <vector>

namespace Luminumbra::World::Mountains {

using Generator = Systems::SHIELD_WorldSystem;
inline constexpr std::size_t kWorkers = 4;

struct Cell {
    float height = 0;
    float water = SEA_LEVEL;
    Generator::WaterSource source = Generator::WaterSource::Sea;

    bool dry() const {
        return height > water;
    }
    bool operator==(const Cell&) const = default;
};

struct Grid {
    std::size_t side = 0;
    float step = 0;
    std::vector<Cell> cells;

    float coordinate(std::size_t axis) const {
        return (static_cast<float>(axis) - 0.5f * static_cast<float>(side - 1)) * step;
    }
    Vec3 point(std::size_t i) const {
        return {coordinate(i % side), cells[i].height, coordinate(i / side)};
    }
};

struct Survey {
    nlohmann::json report;
    std::vector<std::size_t> peaks;
    std::vector<unsigned char> walkable; // dry cells whose slope the player can climb
};

Grid Sample(const Generator& generator, JobSystem& jobs, int size_m, int step_m);
Survey Measure(const Grid& grid, JobSystem& jobs);
// Saddles between summits that stand at least 40 m above them, counted on all dry
// land and on walkable ground only, per mountain range.
nlohmann::json Passes(const Grid& grid, const std::vector<unsigned char>& walkable);
// For every walkable start on a fixed lattice: is a summit at least 100 m above the
// start in line of sight and 400 to 900 m away along walkable ground?
nlohmann::json Landmarks(const Grid& grid, const Survey& survey);
// Where the player starts: nearest walkable ground to `spawn`, the path length the
// walkable component around it reaches (breadth first, grid steps), and whether that
// is under a kilometre (or half the map when it is smaller). `trapped` is null when the
// map does not hold the spawn.
nlohmann::json Spawn(const Vec3& spawn, const Grid& grid, const Survey& survey);
nlohmann::json
Activation(const Generator& generator, JobSystem& jobs, const Grid& grid, const Survey& survey);

} // namespace Luminumbra::World::Mountains
