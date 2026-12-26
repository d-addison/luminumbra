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
};

Grid Sample(const Generator& generator, JobSystem& jobs, int size_m, int step_m);
Survey Measure(const Grid& grid, JobSystem& jobs);
nlohmann::json
Activation(const Generator& generator, JobSystem& jobs, const Grid& grid, const Survey& survey);

} // namespace Luminumbra::World::Mountains
