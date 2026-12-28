#pragma once

#include "systems/SHIELD_WorldSystem.h"
#include "world/LandmarkSight.h"

#include <cstddef>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace Luminumbra::World::Mountains {

using Generator = Systems::SHIELD_WorldSystem;
inline constexpr std::size_t kWorkers = 4;

using LandmarkSight::Cell;
using LandmarkSight::Grid;
using LandmarkSight::Window;

struct Survey {
    nlohmann::json report;
    std::vector<std::size_t> peaks;
    std::vector<unsigned char> walkable; // dry cells whose slope the player can climb
};

Grid Sample(const Generator& generator, JobSystem& jobs, int size_m, int step_m);
Survey Measure(const Grid& grid, JobSystem& jobs, const Window& window = {});
// Saddles between summits that stand at least 40 m above them, counted on all dry
// land and on walkable ground only, per mountain range.
nlohmann::json Passes(const Grid& grid, const std::vector<unsigned char>& walkable);
// For every walkable start on a fixed lattice: is a summit at least 100 m above the
// start in line of sight and a five to ten minute walk away along walkable ground (the
// default Window: the body step's walking speed times 300 and 600 s, 1200 to 2400 m)?
nlohmann::json Landmarks(const Grid& grid, const Survey& survey, const Window& window = {});
// Where the player starts: nearest walkable ground to `spawn`, how far in a straight line
// the walkable component around it carries the player (`reach_m`; `path_reach_m` is the
// longest path inside it), and whether `reach_m` is under a kilometre (or half the map when
// it is smaller). `measured` is false and `trapped` null when the map does not hold the
// spawn. `landmark` is the landmark rule of Landmarks() applied to the real start.
nlohmann::json
Spawn(const Vec3& spawn, const Grid& grid, const Survey& survey, const Window& window = {});

// What one survey measured that a --require flag can judge, and the limits it is judged by.
// Judging lives here so a test can drive it with maps that fail on purpose.
struct Verdict {
    double landmark_share = 0; // over the starts of the lattice, not the real start
    double walkable_share = 0;
    std::size_t ridge_lines = 0; // ridge lines over 1500 m on the map
    bool every_ridge_line_passable = true;
    bool spawn_measured = false; // the map holds the spawn
    bool spawn_trapped = false;
    bool start_has_landmark = false; // the real start, not the lattice
};
struct Requirements {
    double landmark_share = 0;
    double walkable_share = 0;
    bool passes = false;
    bool spawn = false;
    bool start_landmark = false;
};
Verdict Judge(const nlohmann::json& report);
// One message per requirement the verdict misses; empty when all are met.
std::vector<std::string> Failures(const Verdict& verdict, const Requirements& required);

nlohmann::json
Activation(const Generator& generator, JobSystem& jobs, const Grid& grid, const Survey& survey);

} // namespace Luminumbra::World::Mountains
