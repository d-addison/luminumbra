#pragma once

#include "../body/BodyStep.h"
#include "../systems/SHIELD_WorldSystem.h"

#include <cstddef>
#include <limits>
#include <vector>

// The rule "a great landmark in sight, a short walk away", on a height grid. The survey tool
// measures it over a whole map; the start search (LandmarkStart.h) applies the same functions
// to a window around each candidate start. One version, so the two cannot drift apart.
namespace Luminumbra::World::LandmarkSight {

// How far a player walks in the time window: the default locomotion speed of the body step.
inline constexpr float kWalkSpeedMS =
    static_cast<float>(::luminumbra::body::kWalkSpeedMmS) / 1000.0f;
inline constexpr float kWalkMinSeconds = 300.0f; // five minutes
inline constexpr float kWalkMaxSeconds = 600.0f; // ten minutes
inline constexpr float kEyeHeight = 1.7f;
inline constexpr float kUnreached = std::numeric_limits<float>::max();

// A landmark stands at least `min_relief_m` above the start and is reached on foot by a path
// whose length is within [near_m, far_m]. Heights are not capped: nothing here limits a giant.
struct Window {
    float min_relief_m = 100.0f;
    float near_m = kWalkSpeedMS * kWalkMinSeconds;
    float far_m = kWalkSpeedMS * kWalkMaxSeconds;
    bool operator==(const Window&) const = default;
};

struct Cell {
    float height = 0;
    float water = SEA_LEVEL;
    Systems::SHIELD_WorldSystem::WaterSource source = Systems::SHIELD_WorldSystem::WaterSource::Sea;

    bool dry() const {
        return height > water;
    }
    bool operator==(const Cell&) const = default;
};

struct Grid {
    std::size_t side = 0;
    float step = 0;
    std::vector<Cell> cells;
    // The middle cell is the origin, so a survey at 16 m and the start search sample the same
    // vertices (multiples of 16 m) and judge a start from the same heights.

    float coordinate(std::size_t axis) const {
        return (static_cast<float>(axis) - 0.5f * static_cast<float>(side - 1)) * step;
    }
    Vec3 point(std::size_t i) const {
        return {coordinate(i % side), cells[i].height, coordinate(i / side)};
    }
};

// The face under a cell, like TerrainSlopeDegrees: the steepest adjacent face on each axis, so a
// narrow crest cannot cancel out under central differences. `allowed` is the slope rule of the
// body step; whether the cell is also dry is the caller's to ask.
struct Face {
    bool allowed = false;
    float degrees = 0;
};
Face FaceAt(const Grid& grid, std::size_t i);

// Shortest walkable path lengths from one cell out to `limit` metres, leaving them in
// `distance` (reset through `touched`). Eight-neighbour moves keep the length within a few
// percent of the true path.
void Walk(const Grid& grid,
          const std::vector<unsigned char>& walkable,
          std::size_t from,
          float limit,
          std::vector<float>& distance,
          std::vector<std::size_t>& touched);

// How far, in a straight line, the cells that Walk() touched carry the player from `from`.
float StraightReach(const Grid& grid, std::size_t from, const std::vector<std::size_t>& touched);

// Collapse connected level summits to a single representative, including terraced peaks. A higher
// neighbour anywhere on the plateau disqualifies it. Highest first; `limit` keeps only that many.
std::vector<std::size_t> Summits(const Grid& grid, std::size_t limit);

// Terrain height at a fractional cell position, bilinear between the four corners.
float HeightAt(const Grid& grid, float x, float z);

// Nothing between eye and summit rises above the sight line.
bool InSight(const Grid& grid, std::size_t from, std::size_t to);

// The summit a start sees best, by the window. `distance` holds Walk() results from `from`.
struct Landmark {
    bool found = false;
    std::size_t summit = 0;
    float path = 0;
    float relief = 0;
    // Why a start without one has none: how many summits of enough relief stand within reach
    // of the walk, how many of them the walk reaches, how many at a path length in the window
    // (the rest are too close or too far), and how many of those are in sight.
    std::size_t tall = 0, reached = 0, in_window = 0, in_sight = 0;
};
Landmark BestLandmark(const Grid& grid,
                      const std::vector<std::size_t>& summits,
                      const std::vector<float>& distance,
                      std::size_t from,
                      const Window& window);

} // namespace Luminumbra::World::LandmarkSight
