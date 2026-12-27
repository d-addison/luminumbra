#include "LandmarkStart.h"

#include "LandmarkSight.h"
#include "TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

namespace Luminumbra::World {
namespace {

// Heights and water of a square window of the 16 m lattice (multiples of 16 m), centred on the
// origin, which is where a survey map at 16 m puts its vertices too. Whole tiles go to workers;
// each cell is a pure function of the world, so the result does not depend on how many workers
// there are.
LandmarkSight::Grid SampleWindow(const Systems::SHIELD_WorldSystem& world,
                                 std::size_t half,
                                 std::size_t requested_workers) {
    const std::size_t side = 2 * half + 1;
    LandmarkSight::Grid grid{side, kStartCellM, std::vector<LandmarkSight::Cell>(side * side)};
    constexpr std::size_t tile = 32;
    const std::size_t tiles = (side + tile - 1) / tile;
    const std::size_t workers = std::clamp<std::size_t>(
        requested_workers == 0 ? std::thread::hardware_concurrency() : requested_workers, 1, 4);
    std::vector<std::exception_ptr> errors(workers);
    const auto work = [&](std::size_t lane) {
        try {
            const auto scope = world.acquire_worldgen_sample_scope();
            std::array<float, tile * tile> xs{}, zs{}, heights{};
            std::array<std::size_t, tile * tile> indices{};
            for (std::size_t block = lane; block < tiles * tiles; block += workers) {
                const std::size_t x0 = block % tiles * tile;
                const std::size_t z0 = block / tiles * tile;
                std::size_t count = 0;
                for (std::size_t z = z0; z < std::min(side, z0 + tile); ++z) {
                    for (std::size_t x = x0; x < std::min(side, x0 + tile); ++x) {
                        indices[count] = z * side + x;
                        xs[count] = grid.coordinate(x);
                        zs[count] = grid.coordinate(z);
                        ++count;
                    }
                }
                world.ComputeShapedHeightsAtPositions(
                    xs.data(), zs.data(), count, heights.data(), true);
                for (std::size_t j = 0; j < count; ++j) {
                    const auto water = world.GeneratedWaterAt(xs[j], zs[j]);
                    grid.cells[indices[j]] = {heights[j], water.level, water.source};
                }
            }
        } catch (...) {
            errors[lane] = std::current_exception();
        }
    };
    std::vector<std::thread> threads;
    std::vector<std::size_t> inline_lanes; // lanes whose thread could not start run here instead
    for (std::size_t lane = 1; lane < workers; ++lane) {
        try {
            threads.emplace_back(work, lane);
        } catch (const std::system_error&) {
            inline_lanes.push_back(lane);
        }
    }
    work(0);
    for (const auto lane : inline_lanes)
        work(lane);
    for (auto& thread : threads)
        thread.join();
    for (const auto& error : errors) {
        if (error)
            std::rethrow_exception(error);
    }
    return grid;
}

} // namespace

bool Outranks(const StartScore& candidate, const StartScore& best) {
    // A player who cannot walk away from the start is worse off than one who sees no landmark, so
    // that is compared before anything else. Among closed pockets the larger one wins.
    if (candidate.trapped != best.trapped)
        return !candidate.trapped;
    if (candidate.trapped && candidate.reach_m != best.reach_m)
        return candidate.reach_m > best.reach_m;
    return candidate.rank > best.rank;
}

StartChoice SearchStart(const Systems::SHIELD_WorldSystem& world, std::size_t workers) {
    using namespace LandmarkSight;
    const Systems::StartLandmarkRule rule = world.get_params().start;
    const Window window{std::max(rule.min_relief_m, 1.0f),
                        kWalkSpeedMS * std::max(rule.min_walk_s, 0.0f),
                        kWalkSpeedMS * std::max(rule.max_walk_s, rule.min_walk_s + 1.0f)};
    const int rings = std::clamp(
        static_cast<int>(std::floor(rule.search_radius_m / kStartCandidatePitchM)), 0, 64);
    const int max_candidates = std::clamp(rule.max_candidates, 1, 256);
    constexpr int kPitchCells = static_cast<int>(kStartCandidatePitchM / kStartCellM);
    const int reach_cells = static_cast<int>(std::ceil(window.far_m / kStartCellM)) + 4;
    const std::size_t half =
        static_cast<std::size_t>(std::min(rings * kPitchCells + reach_cells, kStartMaxWindowCells));

    const auto grid = SampleWindow(world, half, workers);
    std::vector<unsigned char> walkable(grid.cells.size());
    for (std::size_t i = 0; i < walkable.size(); ++i)
        walkable[i] = static_cast<unsigned char>(grid.cells[i].dry() && FaceAt(grid, i).allowed);
    const auto summits = Summits(grid, std::numeric_limits<std::size_t>::max());
    const float required = std::min(kStartReachM, 0.5f * window.far_m);

    std::vector<float> distance(grid.cells.size(), kUnreached);
    std::vector<std::size_t> touched;
    StartChoice best;
    StartScore best_score;
    bool any = false;
    std::size_t walked = 0; // cells the walks touched, over all candidates
    const auto center = static_cast<long>(half);
    const auto side = static_cast<long>(grid.side);
    bool done = false;
    for (int r = 0; r <= rings && !done; ++r) {
        for (int j = -r; j <= r && !done; ++j) {
            for (int i = -r; i <= r && !done; ++i) {
                if (std::max(std::abs(i), std::abs(j)) != r)
                    continue;
                const long column = center + static_cast<long>(i) * kPitchCells;
                const long row = center + static_cast<long>(j) * kPitchCells;
                if (column < 0 || row < 0 || column >= side || row >= side)
                    continue;
                const auto from = static_cast<std::size_t>(row * side + column);
                const float x = grid.coordinate(static_cast<std::size_t>(column));
                const float z = grid.coordinate(static_cast<std::size_t>(row));
                if (!walkable[from] || !ViableSpawn(world, x, z))
                    continue;
                if (best.candidates >= max_candidates || walked >= kStartMaxWalkedCells) {
                    best.capped = true;
                    done = true;
                    continue;
                }
                ++best.candidates;
                touched.clear();
                Walk(grid, walkable, from, window.far_m, distance, touched);
                walked += touched.size();
                const float reach = StraightReach(grid, from, touched);
                const auto landmark = BestLandmark(grid, summits, distance, from, window);
                for (const auto cell : touched)
                    distance[cell] = kUnreached;
                const bool trapped = reach < required;
                const int rank = 1 + !trapped + (landmark.tall > 0) + (landmark.reached > 0) +
                                 (landmark.in_window > 0) + landmark.found;
                const StartScore score{trapped, rank, reach};
                if (any && !Outranks(score, best_score))
                    continue;
                any = true;
                best_score = score;
                best.trapped = trapped;
                best.position = {x, world.GetTerrainHeightAt(x, z), z};
                best.rank = rank;
                best.reach_m = reach;
                best.path_m = landmark.found ? landmark.path : 0.0f;
                best.relief_m = landmark.found ? landmark.relief : 0.0f;
                best.summit = landmark.found ? grid.point(landmark.summit) : Vec3{};
                best.met = landmark.found && !trapped;
                done = best.met;
            }
        }
    }
    if (!any) {
        best.fallback = true;
        best.position = LegacyTerrainSpawn(world);
        // Say honestly whether the ring-search start is a closed pocket, when it lies in the
        // window.
        const float half_m = grid.coordinate(grid.side - 1);
        if (std::abs(best.position.x) <= half_m && std::abs(best.position.z) <= half_m) {
            const auto column = static_cast<std::size_t>(std::lround(
                best.position.x / kStartCellM + 0.5 * static_cast<double>(grid.side - 1)));
            const auto row = static_cast<std::size_t>(std::lround(
                best.position.z / kStartCellM + 0.5 * static_cast<double>(grid.side - 1)));
            const auto from = row * grid.side + column;
            if (walkable[from]) {
                touched.clear();
                Walk(grid, walkable, from, window.far_m, distance, touched);
                best.reach_m = StraightReach(grid, from, touched);
                best.trapped = best.reach_m < required;
            } else {
                best.trapped = true;
            }
        }
    }
    return best;
}

StartChoice ChooseStart(const Systems::SHIELD_WorldSystem& world) {
    return *world.CachedStart(
        [&] { return std::make_shared<const StartChoice>(SearchStart(world)); });
}

} // namespace Luminumbra::World
