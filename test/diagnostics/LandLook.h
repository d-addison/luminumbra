#pragma once

// What a walker sees and can reach in a window of generated land: relief, calm ground, open
// sight lines, one great landmark within a short walk, and one watercourse that runs on. The
// measures work on a plain grid, so they can be tried on made-up land without a world.
// LandLookWorld.h fills the grid from a generator.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::World::Look {

enum class Wet : std::uint8_t {
    None,
    Sea,
    Lake,
    River
};

struct Cell {
    float height = 0;
    float slope = 0; // degrees, from one metre differences
    float level = 0; // water surface, read only where wet
    Wet wet = Wet::None;
};

struct Grid {
    int side = 0;
    float pitch = 8;
    float origin_x = 0; // world position of cell (0, 0)
    float origin_z = 0;
    int start_x = 0; // the cell where the walker stands
    int start_z = 0;
    std::vector<Cell> cells;

    const Cell& at(int x, int z) const {
        return cells[static_cast<std::size_t>(z) * static_cast<std::size_t>(side) +
                     static_cast<std::size_t>(x)];
    }
    Cell& at(int x, int z) {
        return cells[static_cast<std::size_t>(z) * static_cast<std::size_t>(side) +
                     static_cast<std::size_t>(x)];
    }
    float world_x(int x) const {
        return origin_x + static_cast<float>(x) * pitch;
    }
    float world_z(int z) const {
        return origin_z + static_cast<float>(z) * pitch;
    }
};

// Constants of the measures. The owner's numbers (a landmark of at least 100 m of relief, a
// walk of 400 to 900 m) are the defaults, and the limits file repeats them.
struct Params {
    float rise_window_m = 300; // a cell rises over the lowest ground this far around it
    float calm_degrees = 15;
    float walk_degrees = 50; // kPlayerMaxSlopeDegrees
    float landmark_rise_m = 100;
    int landmark_min_cells = 16; // a landmark is a body, not a needle
    float approach_m = 48;       // a walk ends this close to the foot of a landmark
    float path_min_m = 400;
    float path_max_m = 900;
    float eye_m = 1.7f;
    float sight_range_m = 300;
    int sight_azimuths = 36;
    int river_gap_cells = 1;   // river cells this near one another are one watercourse
    float fall_drop_m = 3;     // a step of the water surface between neighbours is a fall
    float fall_cluster_m = 24; // steps this close are one fall
    float source_reach_m = 24; // a lake this close to the high end of a course is its source
};

// The constants of a limits file's "measure" block; a name left out keeps its default above.
Params ParamsFrom(const nlohmann::json& measure);

// One window of land. The row holds every metric the limits file may name, plus the start and
// the landmark for the picture poses.
nlohmann::json Measure(const Grid& grid, const Params& params);

// Every limit a row breaks, as "metric min 0.4 got 0.2". Empty when the row meets all of them.
// A limit is {"min": a} and/or {"max": b}; a boolean metric counts as 0 or 1.
std::vector<std::string> Violations(const nlohmann::json& row, const nlohmann::json& limits);

// What a list of rows breaks: every row must meet "limits", and for each entry of
// "share_limits" at least its "share" of the rows must meet that entry.
std::vector<std::string> RowsViolate(const std::vector<nlohmann::json>& rows,
                                     const nlohmann::json& preset_limits);

} // namespace Luminumbra::World::Look
