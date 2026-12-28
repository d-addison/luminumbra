#pragma once

#include "../systems/SHIELD_WorldSystem.h"

#include <cstddef>

namespace Luminumbra::World {

// Where the player begins in a world whose preset opts in (generation_params.start): the first
// candidate outward from the origin that
//   - passes ViableSpawn (dry, within the slope limit, a 5x5 patch, not inside solid ground),
//   - has walkable ground that carries the player a kilometre away in a straight line,
//   - has a summit at least `min_relief_m` above it in line of sight whose walk is within the
//     time window (the body step's walking speed times min_walk_s and max_walk_s).
// The rules for sight, reach and walking are the ones the survey tool measures with
// (LandmarkSight.h), so a start this search accepts is judged by the same code.
//
// A pure function of seed and settings: the same on every machine, thread count and host or
// guest. Work is bounded: a height window of at most (2 * kMaxWindowCells + 1)^2 samples and at
// most `max_candidates` candidates. Nothing here runs per frame.
struct StartChoice {
    Vec3 position{}; // feet, on the terrain
    // Every rule is met at `position`. When false the search ended at its cap (or no candidate
    // had a landmark) and `position` is the best-scoring candidate; when also `fallback`, there was
    // no viable candidate at all and `position` is the ring-search start.
    bool met = false;
    bool fallback = false;
    bool capped = false;   // a cap (candidates or walked cells) ended the search
    bool recorded = false; // a saved world's start, pinned (RecordStart); nothing else is set
    bool trapped = false;  // the walkable ground around `position` is a closed pocket
    int candidates = 0;    // judged
    int rank = 0;          // 0 to kMaxRank: how many of the rules the chosen candidate meets
    float reach_m = 0;     // straight-line distance the walkable ground carries the player
    float path_m = 0;      // walk to the landmark
    float relief_m = 0;    // landmark height above the start
    Vec3 summit{};         // the landmark, valid when path_m > 0
};

inline constexpr int kStartMaxRank = 6;
// The window covers the candidates plus the far end of the walk. Settings that ask for more are
// clamped to it, never refused.
inline constexpr int kStartMaxWindowCells = 260;
inline constexpr float kStartCellM = 16.0f;
inline constexpr float kStartCandidatePitchM = 64.0f;
inline constexpr float kStartReachM = 1000.0f;
// Hard bound on the work a legal preset can ask for: the walks of all candidates together touch at
// most this many cells (the default rule touches about 70k per candidate), on top of one height
// window of at most 521 x 521 samples.
inline constexpr std::size_t kStartMaxWalkedCells = 8'000'000;

// How candidates are compared when none meets every rule.
struct StartScore {
    bool trapped = false;
    int rank = 0;
    float reach_m = 0;
};
// True when `candidate` replaces `best`. Not trapped comes before every other rule; ties keep the
// earlier (nearer the origin) candidate.
bool Outranks(const StartScore& candidate, const StartScore& best);

// Always returns a start; never fails world creation. Computed once per world (CachedStart).
// Requires an enabled rule; the caller dispatches (see TerrainSpawn).
StartChoice ChooseStart(const Systems::SHIELD_WorldSystem& world);

// The same search without the world's memo, for tests and the survey probe. `workers` (1 to 4;
// 0 = by hardware) only changes how the height window is sampled, never the result.
StartChoice SearchStart(const Systems::SHIELD_WorldSystem& world, std::size_t workers = 0);

} // namespace Luminumbra::World
