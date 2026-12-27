#include "diagnostics/MountainSurvey.h"
#include "fixtures/TerrainFixtureParams.h"
#include "world/LandmarkStart.h"
#include "world/TerrainPresetLoader.h"
#include "world/TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World::Mountains;

// The geometry of these tests is a small flat map and a cone a few hundred metres off, which
// is the 400 to 900 m window the survey used before it took the walking speed from the code.
constexpr Window kShortWalk{100.0f, 400.0f, 900.0f};

world::TerrainPresetLoadResult Candidate(const char* name) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    const auto dir = root / "test/fixtures/worldgen/mountains";
    return world::LoadTerrainPreset(dir / name, root / "data");
}

TEST(MountainSurvey, CandidatePresetsLoad) {
    constexpr auto files =
        std::to_array<const char*>({"cautious.json", "balanced.json", "bold.json"});
    float previous = 0;
    for (const auto* file : files) {
        SCOPED_TRACE(file);
        const auto loaded = Candidate(file);
        ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        EXPECT_TRUE(loaded.warnings.empty()) << testing::PrintToString(loaded.warnings);
        EXPECT_GT(loaded.params.peaks_amplitude, previous);
        EXPECT_TRUE(loaded.params.biomes_enabled);
        EXPECT_TRUE(loaded.params.hydro_enabled);
        previous = loaded.params.peaks_amplitude;
    }
}

TEST(MountainSurvey, CreaseCandidatesLoadWithTheTermsOn) {
    for (const char* file : {"ridgeline.json", "massif.json", "stepped.json"}) {
        SCOPED_TRACE(file);
        const auto loaded = Candidate(file);
        ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        EXPECT_TRUE(loaded.warnings.empty()) << testing::PrintToString(loaded.warnings);
        EXPECT_GT(loaded.params.ridge_amplitude, 0.0f);
        EXPECT_GT(loaded.params.gorge_depth, 0.0f);
        EXPECT_TRUE(loaded.params.biomes_enabled);
        EXPECT_TRUE(loaded.params.hydro_enabled);
    }
}

TEST(MountainSurvey, RepeatsWithFreshGenerators) {
    const auto loaded = Candidate("balanced.json");
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto sample = [&] {
        const auto generator = std::make_unique<Generator>(&jobs, nullptr, loaded.params, 424242);
        auto grid = Sample(*generator, jobs, 640, 16);
        const auto p = grid.point(0);
        EXPECT_FLOAT_EQ(p.y, generator->GetTerrainHeightAt(p.x, p.z));
        EXPECT_FLOAT_EQ(grid.cells.front().water, generator->WaterLevelAt(p.x, p.z));
        auto survey = Measure(grid, jobs);
        const auto demand = Activation(*generator, jobs, grid, survey);
        const auto actual = generator->GetInitialChunkLoadList(grid.point(grid.cells.size() / 2));
        EXPECT_EQ(demand.at("centre").at("initial_chunks"), actual.size());
        survey.report["activation"] = demand;
        return std::pair{std::move(grid.cells), std::move(survey.report)};
    };
    const auto [first, a] = sample();
    const auto [second, b] = sample();
    EXPECT_EQ(first, second);
    EXPECT_EQ(a, b);
    EXPECT_EQ(a.at("samples"), 41 * 41);
    const auto& heights = a.at("height_m");
    EXPECT_LT(heights.at("min").get<float>(), heights.at("max").get<float>());
}

TEST(MountainSurvey, TwoRidgesAndOneCrossing) {
    // The 400 m step blocks both adjoining columns. The other flank is
    // about 48 degrees, walkable with the layered terrain controller.
    // The longest crossing uses four forward and two lateral edges.
    constexpr auto row = std::to_array<float>({410, 10, 10, 10, 290});
    Grid grid{row.size(), 250.0f, {}};
    for (std::size_t z = 0; z < grid.side; ++z) {
        for (const auto height : row) {
            grid.cells.push_back({height});
        }
    }
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto survey = Measure(grid, jobs);
    const auto& report = survey.report;
    EXPECT_EQ(report.at("height_m").at("p50"), 10);
    EXPECT_EQ(report.at("height_m").at("p95"), 410);
    EXPECT_EQ(report.at("relief_m").at("count"), 1);
    EXPECT_EQ(report.at("relief_m").at("p50"), 400);
    EXPECT_EQ(report.at("slope_share").at("up_to_15"), 0.2);
    EXPECT_EQ(report.at("slope_share").at("over_30_to_limit"), 0.4);
    EXPECT_EQ(report.at("slope_share").at("above_limit"), 0.4);
    const auto& bins = report.at("slope_histogram").at("share");
    ASSERT_EQ(bins.size(), 18u);
    EXPECT_NEAR(bins.at(0).get<double>(), 0.2, 1e-9);  // the flat valley column
    EXPECT_NEAR(bins.at(9).get<double>(), 0.4, 1e-9);  // 48 degree flank
    EXPECT_NEAR(bins.at(11).get<double>(), 0.4, 1e-9); // 58 degree step
    EXPECT_EQ(report.at("ranges").at("count"), 2);
    EXPECT_EQ(report.at("ranges").at("longest_span_m"), 1000);
    EXPECT_EQ(report.at("ranges").at("separated_by_inland_valley"), true);
    EXPECT_EQ(report.at("crossing").at("length_m"), 1500);
    EXPECT_EQ(report.at("crossing").at("starts"), 25);
    EXPECT_EQ(report.at("crossing").at("starts_reaching"), 15);
    ASSERT_EQ(survey.peaks.size(), 2u);
    EXPECT_EQ(survey.peaks.front(), 0u);

    for (std::size_t z = 0; z < grid.side; ++z) {
        grid.cells[z * grid.side + 2].height = -1;
    }
    const auto islands = Measure(grid, jobs).report;
    EXPECT_EQ(islands.at("ranges").at("count"), 2);
    EXPECT_EQ(islands.at("ranges").at("separated_by_inland_valley"), false);
}

TEST(MountainSurvey, WaterBlocksBothDirections) {
    Grid grid{3, 16.0f, std::vector<Cell>(9, Cell{10.0f})};
    grid.cells[1] = {10, 12, Generator::WaterSource::Lake};
    grid.cells[7] = grid.cells[1];
    grid.cells[3] = {10, 12, Generator::WaterSource::Sea};
    grid.cells[5] = grid.cells[3];
    grid.cells[4] = {10, 12, Generator::WaterSource::River};
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto report = Measure(grid, jobs).report;
    EXPECT_EQ(report.at("cover_share").at("land"), 4.0 / 9);
    EXPECT_EQ(report.at("cover_share").at("lake"), 2.0 / 9);
    EXPECT_EQ(report.at("cover_share").at("sea"), 2.0 / 9);
    EXPECT_EQ(report.at("cover_share").at("river"), 1.0 / 9);
    EXPECT_EQ(report.at("crossing").at("exists"), false);
    EXPECT_EQ(report.at("crossing").at("starts_reaching"), 0);
}

TEST(MountainSurvey, ActivationUsesCentreAndCornerSpans) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.surface_sampling_revision = Systems::kClimateTerrainRevision;
    params.height_offset = 8;
    params.base_amplitude = 0;
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto generator = std::make_unique<Generator>(&jobs, nullptr, params, 424242);
    auto grid = Sample(*generator, jobs, 32, 8);
    const auto flat = generator->GetInitialChunkLoadList(grid.point(12));
    ASSERT_EQ(flat.size(), 1875u);

    // Dropping the shared corner into chunk -1 adds four. Raising one
    // footprint centre into chunk 2 adds two more, with margins unchanged.
    grid.cells[12].height = -1;
    grid.cells[18].height = 40;
    const auto demand = Activation(*generator, jobs, grid, Measure(grid, jobs));
    const auto& centre = demand.at("centre");
    EXPECT_EQ(centre.at("initial_chunks"), flat.size() + 6);
    const auto& full = centre.at("discs").back();
    EXPECT_EQ(full.at("extra_vertical_vs_flat"), 6);
    EXPECT_EQ(full.at("margin_chunks"), 1250);
    EXPECT_EQ(full.at("wanted"), 3209 + 1250 + 6);
    EXPECT_EQ(full.at("headroom"), 3727);
}

// A cone of 12 m per cell (about 37 degrees) rising from flat ground at 10 m.
void AddCone(Grid& grid, std::size_t cx, std::size_t cz, float top) {
    for (std::size_t z = 0; z < grid.side; ++z) {
        for (std::size_t x = 0; x < grid.side; ++x) {
            const float dx = static_cast<float>(x) - static_cast<float>(cx);
            const float dz = static_cast<float>(z) - static_cast<float>(cz);
            auto& height = grid.cells[z * grid.side + x].height;
            height = std::max(height, top - 12.0f * std::hypot(dx, dz));
        }
    }
}

Grid FlatGrid(std::size_t side) {
    return Grid{side, 16.0f, std::vector<Cell>(side * side, Cell{10.0f})};
}

TEST(MountainSurvey, PassesAreSaddlesBetweenSummitsOnWalkableGround) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    // Two cones 16 cells apart meet at 150 - 12 * 8 = 54 m: one saddle 96 m below each top.
    auto grid = FlatGrid(61);
    AddCone(grid, 22, 30, 150);
    AddCone(grid, 38, 30, 150);
    auto passes = Measure(grid, jobs).report.at("passes");
    EXPECT_EQ(passes.at("saddles"), 1);
    EXPECT_EQ(passes.at("walkable_passes"), 1);
    EXPECT_FLOAT_EQ(passes.at("walkable_passes_listed").at(0).at("prominence_m").get<float>(),
                    96.0f);

    // A 400 m step beside the saddle leaves the saddle on the map but not on foot.
    for (std::size_t z = 0; z < grid.side; ++z) {
        for (std::size_t x = 31; x < grid.side; ++x) {
            grid.cells[z * grid.side + x].height += 400.0f;
        }
    }
    passes = Measure(grid, jobs).report.at("passes");
    EXPECT_EQ(passes.at("saddles"), 1);
    EXPECT_EQ(passes.at("walkable_passes"), 0);

    // Water between the two summits removes the saddle altogether.
    grid = FlatGrid(61);
    AddCone(grid, 22, 30, 150);
    AddCone(grid, 38, 30, 150);
    for (std::size_t z = 0; z < grid.side; ++z) {
        grid.cells[z * grid.side + 30].height = -5.0f;
    }
    EXPECT_EQ(Measure(grid, jobs).report.at("passes").at("saddles"), 0);
}

enum class Between {
    Nothing,
    Water, // a channel across the map: no walkable path, clear sight
    Hill   // a taller hill beside the path: walkable around it, sight blocked
};

// One start near the middle of a flat map and one cone `cells` east of it.
nlohmann::json LandmarkReport(std::size_t cells, float top, Between between = Between::Nothing) {
    auto grid = FlatGrid(121);
    AddCone(grid, 58 + cells, 58, top);
    if (between == Between::Water) {
        for (std::size_t z = 0; z < grid.side; ++z) {
            for (std::size_t x = 76; x <= 77; ++x) {
                grid.cells[z * grid.side + x].height = -5.0f;
            }
        }
    } else if (between == Between::Hill) {
        AddCone(grid, 77, 58, 200);
    }
    JobSystem jobs;
    jobs.startup(kWorkers);
    return Measure(grid, jobs, kShortWalk).report.at("landmarks");
}

TEST(MountainSurvey, LandmarkMustBeBigNearEnoughAndInSight) {
    // A 160 m cone 38 cells (608 m) away: reached on foot at about 560 m, in sight.
    const auto good = LandmarkReport(38, 160);
    EXPECT_EQ(good.at("starts"), 1);
    EXPECT_EQ(good.at("with_landmark"), 1);
    EXPECT_NEAR(good.at("path_m").at("p50").get<float>(), 560.0f, 20.0f);
    EXPECT_EQ(good.at("relief_within_300m_share"), 1.0);
    ASSERT_EQ(good.at("examples").size(), 1u);
    EXPECT_NEAR(good.at("examples")[0].at("summit_m").at("y").get<float>(), 160.0f, 1.0f);
    // Too close, too far, too low, across water, and behind a hill.
    EXPECT_EQ(LandmarkReport(12, 160).at("with_landmark"), 0);
    EXPECT_EQ(LandmarkReport(60, 160).at("with_landmark"), 0);
    EXPECT_EQ(LandmarkReport(38, 100).at("with_landmark"), 0);
    EXPECT_EQ(LandmarkReport(38, 160, Between::Water).at("with_landmark"), 0);
    EXPECT_EQ(LandmarkReport(38, 160, Between::Hill).at("with_landmark"), 0);
    // Relief of a kilometre-scale giant is reported, never refused.
    const auto giant = LandmarkReport(38, 900);
    EXPECT_EQ(giant.at("with_landmark"), 1);
    EXPECT_EQ(giant.at("relief_within_300m_share"), 0.0);
}

TEST(MountainSurvey, LandmarkSearchSeesEverySummitNotOnlyTheTallestThree) {
    // Three taller cones sit far from the one start; the 160 m cone in its window is
    // the fourth highest summit. The camera list keeps three, the landmark measure
    // must not.
    auto grid = FlatGrid(121);
    AddCone(grid, 5, 5, 400);
    AddCone(grid, 115, 5, 390);
    AddCone(grid, 5, 115, 380);
    AddCone(grid, 96, 58, 160);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto survey = Measure(grid, jobs, kShortWalk);
    ASSERT_EQ(survey.peaks.size(), 3u);
    for (const auto peak : survey.peaks) {
        EXPECT_GT(grid.cells[peak].height, 300.0f);
    }
    const auto& landmarks = survey.report.at("landmarks");
    EXPECT_EQ(landmarks.at("starts"), 1);
    EXPECT_EQ(landmarks.at("with_landmark"), 1);
    ASSERT_EQ(landmarks.at("examples").size(), 1u);
    EXPECT_NEAR(landmarks.at("examples")[0].at("summit_m").at("y").get<float>(), 160.0f, 1.0f);

    // Without the fourth cone nothing is in reach: the three tall ones do not count.
    grid = FlatGrid(121);
    AddCone(grid, 5, 5, 400);
    AddCone(grid, 115, 5, 390);
    AddCone(grid, 5, 115, 380);
    EXPECT_EQ(Measure(grid, jobs, kShortWalk).report.at("landmarks").at("with_landmark"), 0);
}

// Chunk-Y of the highest of the 17 x 17 one-metre samples over a 16 m column.
int ColumnTopChunk(const Generator& generator, int chunk_x, int chunk_z) {
    constexpr std::size_t side = CHUNK_SIZE_X + 1;
    std::array<float, side * side> xs{}, zs{}, heights{};
    for (std::size_t j = 0; j < side; ++j) {
        for (std::size_t i = 0; i < side; ++i) {
            xs[j * side + i] = static_cast<float>(chunk_x * CHUNK_SIZE_X) + static_cast<float>(i);
            zs[j * side + i] = static_cast<float>(chunk_z * CHUNK_SIZE_Z) + static_cast<float>(j);
        }
    }
    generator.ComputeShapedHeightsAtPositions(
        xs.data(), zs.data(), xs.size(), heights.data(), true);
    const float top = *std::max_element(heights.begin(), heights.end());
    return Generator::world_to_chunk_coords({xs[0], top, zs[0]}).y;
}

TEST(MountainSurvey, CreaseWorldsLoadTheChunkHoldingEveryCrestTop) {
    // A crest line can pass between the five column samples and stand above them all.
    // Check the initial load list against the highest metre sample of each column, on
    // the origin and on the highest summit of a 2 km map.
    JobSystem jobs;
    jobs.startup(kWorkers);
    for (const char* file : {"ridgeline.json", "massif.json", "stepped.json"}) {
        SCOPED_TRACE(file);
        const auto loaded = Candidate(file);
        ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        ASSERT_TRUE(Systems::CreaseReliefActive(loaded.params));
        const Generator generator(&jobs, nullptr, loaded.params, 424242);
        const auto grid = Sample(generator, jobs, 2000, 16);
        const auto survey = Measure(grid, jobs);
        for (const auto& centre : {Vec3(0.0f, 0.0f, 0.0f), grid.point(survey.peaks.front())}) {
            const auto list = generator.GetInitialChunkLoadList(centre);
            const std::set<std::array<int, 3>> loaded_chunks = [&] {
                std::set<std::array<int, 3>> chunks;
                for (const auto& c : list) {
                    chunks.insert({c.x, c.y, c.z});
                }
                return chunks;
            }();
            const auto anchor = Generator::world_to_chunk_coords(centre);
            std::size_t missing = 0;
            for (int dz = -12; dz <= 12; ++dz) {
                for (int dx = -12; dx <= 12; ++dx) {
                    const int x = anchor.x + dx, z = anchor.z + dz;
                    missing += !loaded_chunks.contains({x, ColumnTopChunk(generator, x, z), z});
                }
            }
            EXPECT_EQ(missing, 0u) << "columns whose top chunk is not loaded";
        }
    }
}

TEST(MountainSurvey, CreaseActivationDemandMatchesTheWorldLoadList) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    for (const char* file : {"ridgeline.json", "massif.json", "stepped.json"}) {
        SCOPED_TRACE(file);
        const auto loaded = Candidate(file);
        ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        const Generator generator(&jobs, nullptr, loaded.params, 424242);
        const auto grid = Sample(generator, jobs, 640, 16);
        const auto survey = Measure(grid, jobs);
        const auto demand = Activation(generator, jobs, grid, survey);
        EXPECT_EQ(demand.at("centre").at("initial_chunks"),
                  generator.GetInitialChunkLoadList(grid.point(grid.cells.size() / 2)).size());
        // The summit anchors take the same route.
        for (std::size_t k = 0; k < survey.peaks.size(); ++k) {
            EXPECT_EQ(demand.at("peaks").at(k).at("initial_chunks"),
                      generator.GetInitialChunkLoadList(grid.point(survey.peaks[k])).size());
        }
    }
}
// A square wall of tall cells, `radius` cells from the middle on every side.
void WallRing(Grid& grid, std::size_t radius, float height, std::size_t gap_cells = 0) {
    const auto mid = grid.side / 2;
    for (std::size_t z = mid - radius; z <= mid + radius; ++z) {
        for (std::size_t x = mid - radius; x <= mid + radius; ++x) {
            const bool on_ring =
                std::max(x > mid ? x - mid : mid - x, z > mid ? z - mid : mid - z) == radius;
            const bool in_gap = x == mid + radius && (z > mid ? z - mid : mid - z) < gap_cells;
            if (on_ring && !in_gap) {
                grid.cells[z * grid.side + x].height = height;
            }
        }
    }
}

TEST(MountainSurvey, SpawnInTheOpenReachesFarGroundAndOneInsideAWallDoesNot) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    auto grid = FlatGrid(41);
    auto spawn = Spawn({0.0f, 10.0f, 0.0f}, grid, Measure(grid, jobs));
    EXPECT_TRUE(spawn.at("in_map").get<bool>());
    EXPECT_FALSE(spawn.at("trapped").get<bool>());
    EXPECT_GE(spawn.at("reach_m").get<float>(), spawn.at("required_reach_m").get<float>());

    // A closed wall 4 cells out leaves a pocket a few cells wide.
    WallRing(grid, 4, 500.0f);
    spawn = Spawn({0.0f, 10.0f, 0.0f}, grid, Measure(grid, jobs));
    EXPECT_TRUE(spawn.at("trapped").get<bool>());
    EXPECT_LT(spawn.at("reach_m").get<float>(), 6 * 16.0f);

    // A three-cell gap on one side lets the same start walk out to the rest of the map.
    grid = FlatGrid(41);
    WallRing(grid, 4, 500.0f, 2);
    spawn = Spawn({0.0f, 10.0f, 0.0f}, grid, Measure(grid, jobs));
    EXPECT_FALSE(spawn.at("trapped").get<bool>());
    EXPECT_GT(spawn.at("component_cells").get<std::size_t>(), 1000u);
}

TEST(MountainSurvey, SpawnWithoutWalkableGroundOrOutsideTheMapIsReportedAsSuch) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    auto grid = FlatGrid(41);
    // Sheer column alternation around the start: no cell within reach is walkable.
    for (std::size_t z = 15; z <= 25; ++z) {
        for (std::size_t x = 15; x <= 25; ++x) {
            grid.cells[z * grid.side + x].height = (x + z) % 2 ? 400.0f : 10.0f;
        }
    }
    auto spawn = Spawn({0.0f, 10.0f, 0.0f}, grid, Measure(grid, jobs));
    EXPECT_FALSE(spawn.at("walkable_ground_near_spawn").get<bool>());
    EXPECT_TRUE(spawn.at("trapped").get<bool>());

    spawn = Spawn({5000.0f, 10.0f, 0.0f}, FlatGrid(41), Measure(FlatGrid(41), jobs));
    EXPECT_FALSE(spawn.at("in_map").get<bool>());
    EXPECT_FALSE(spawn.at("measured").get<bool>());
    EXPECT_TRUE(spawn.at("trapped").is_null());
}

TEST(MountainSurvey, SpawnReachIsStraightLineNotTheLongestPathInAPocket) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    // A walled pocket 26 cells across. Its longest path (corner to corner, 416 m) passes the
    // 320 m bound, but nothing in it lies 320 m from the start: it is a pocket, not ground.
    auto grid = FlatGrid(41);
    WallRing(grid, 15, 500.0f);
    const auto spawn = Spawn({0.0f, 10.0f, 0.0f}, grid, Measure(grid, jobs));
    const float required = spawn.at("required_reach_m").get<float>();
    EXPECT_GE(spawn.at("path_reach_m").get<float>(), required);
    EXPECT_LT(spawn.at("reach_m").get<float>(), required);
    EXPECT_TRUE(spawn.at("trapped").get<bool>());
}

// A report as the probe builds it, from a grid and the spawn the generator would choose.
nlohmann::json ReportFor(const Grid& grid, const Vec3& spawn) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    auto survey = Measure(grid, jobs, kShortWalk);
    survey.report["spawn"] = Spawn(spawn, grid, survey, kShortWalk);
    return survey.report;
}

TEST(MountainSurvey, RequireSpawnFailsWhenTheMapDoesNotHoldTheSpawn) {
    const Requirements spawn_only{.spawn = true};
    // On the map and open: met.
    auto open = Judge(ReportFor(FlatGrid(41), {0.0f, 10.0f, 0.0f}));
    EXPECT_TRUE(open.spawn_measured);
    EXPECT_TRUE(Failures(open, spawn_only).empty());

    // Off the map: nothing was measured, so the gate must say so rather than pass.
    const auto off = Judge(ReportFor(FlatGrid(41), {5000.0f, 10.0f, 0.0f}));
    EXPECT_FALSE(off.spawn_measured);
    EXPECT_FALSE(off.spawn_trapped);
    const auto failed = Failures(off, spawn_only);
    ASSERT_EQ(failed.size(), 1u);
    EXPECT_NE(failed[0].find("outside the survey map"), std::string::npos) << failed[0];
    // Without the flag the same verdict asks for nothing.
    EXPECT_TRUE(Failures(off, Requirements{}).empty());

    // Walled in on the map is still a different failure.
    auto walled = FlatGrid(41);
    WallRing(walled, 4, 500.0f);
    const auto trapped = Failures(Judge(ReportFor(walled, {0.0f, 10.0f, 0.0f})), spawn_only);
    ASSERT_EQ(trapped.size(), 1u);
    EXPECT_NE(trapped[0].find("kilometre"), std::string::npos) << trapped[0];
}

TEST(MountainSurvey, RequirePassesFailsOnAMapWithNoRidgeLineToJudge) {
    const Requirements passes{.passes = true};
    // Flat land holds no ridge line over 1500 m: zero of zero must not read as success.
    const auto none = Judge(ReportFor(FlatGrid(41), {0.0f, 10.0f, 0.0f}));
    EXPECT_EQ(none.ridge_lines, 0u);
    const auto failed = Failures(none, passes);
    ASSERT_EQ(failed.size(), 1u);
    EXPECT_NE(failed[0].find("no ridge line"), std::string::npos) << failed[0];

    // A long ridge with no pass fails the gate by the other reason.
    auto grid = FlatGrid(161);
    for (std::size_t x = 10; x < 150; ++x) {
        for (std::size_t z = 79; z <= 81; ++z) {
            grid.cells[z * grid.side + x].height = 200.0f;
        }
    }
    const auto ridge = Judge(ReportFor(grid, {0.0f, 10.0f, 0.0f}));
    EXPECT_EQ(ridge.ridge_lines, 1u);
    const auto walled = Failures(ridge, passes);
    ASSERT_EQ(walled.size(), 1u);
    EXPECT_NE(walled[0].find("fewer than two"), std::string::npos) << walled[0];
}

TEST(MountainSurvey, TheRealStartIsJudgedApartFromTheLattice) {
    // One tall cone 600 m east of the start at the middle of the map. The lattice counts
    // every walkable start, most of which see nothing; the real start sees the cone.
    auto grid = FlatGrid(161);
    AddCone(grid, 80 + 38, 80, 400);
    const auto seen = ReportFor(grid, {0.0f, 10.0f, 0.0f}).at("spawn").at("landmark");
    EXPECT_TRUE(seen.at("found").get<bool>());
    EXPECT_NEAR(seen.at("path_m").get<float>(), 560.0f, 20.0f);
    EXPECT_NEAR(seen.at("relief_m").get<float>(), 390.0f, 1.0f);

    // The same cone is behind a taller hill: the start has none, and says how near the
    // nearest tall summit was.
    AddCone(grid, 80 + 19, 80, 500);
    const auto hidden_report = ReportFor(grid, {0.0f, 10.0f, 0.0f});
    const auto& hidden = hidden_report.at("spawn").at("landmark");
    EXPECT_FALSE(hidden.at("found").get<bool>());
    // The far cone is in the walking window and reached on foot; it is the hill in front
    // of it that hides it, not a missing summit or a wall of water.
    EXPECT_EQ(hidden.at("on_foot_in_window"), 1);
    EXPECT_EQ(hidden.at("in_sight"), 0);
    EXPECT_NEAR(hidden.at("nearest_tall_summit_straight_m").get<float>(), 19 * 16.0f, 1.0f);
    const Requirements start{.start_landmark = true};
    EXPECT_TRUE(Failures(Judge(ReportFor(grid, {0.0f, 10.0f, 0.0f})), start).size() == 1u);
}

TEST(MountainSurvey, WalkableShareAndComponentsFollowTheSlopeLimit) {
    JobSystem jobs;
    jobs.startup(kWorkers);
    auto grid = FlatGrid(41);
    auto report = Measure(grid, jobs).report;
    EXPECT_EQ(report.at("walkable_share_of_land"), 1.0);
    EXPECT_EQ(report.at("walkable_components").at("count"), 1);

    // A tall wall across the map: its column and the two beside it are too steep to
    // stand on, and the ground divides in two.
    for (std::size_t z = 0; z < grid.side; ++z) {
        grid.cells[z * grid.side + 20].height = 500.0f;
    }
    report = Measure(grid, jobs).report;
    EXPECT_NEAR(report.at("walkable_share_of_land").get<double>(), (1681.0 - 123.0) / 1681.0, 1e-9);
    const auto& parts = report.at("walkable_components");
    EXPECT_EQ(parts.at("count"), 2);
    EXPECT_EQ(parts.at("largest_cells"), 19 * 41);
    EXPECT_NEAR(parts.at("largest_share_of_walkable").get<double>(), 0.5, 1e-9);
}

TEST(MountainSurvey, LandmarkExamplesSpanTheWalkLengthsNotTheFirstStartsScanned) {
    // The 36 starts of a 2.5 km map each walk a different distance to one hill.
    auto grid = FlatGrid(161);
    AddCone(grid, 125, 80, 400);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const auto landmarks = Measure(grid, jobs, kShortWalk).report.at("landmarks");
    ASSERT_GT(landmarks.at("with_landmark").get<int>(), 4);
    const auto& examples = landmarks.at("examples");
    ASSERT_EQ(examples.size(), 4u);
    for (std::size_t k = 1; k < examples.size(); ++k) {
        EXPECT_LE(examples[k - 1].at("path_m").get<float>(), examples[k].at("path_m").get<float>());
    }
    EXPECT_EQ(examples.front().at("path_m"), landmarks.at("path_m").at("min"));
    EXPECT_EQ(examples.back().at("path_m"), landmarks.at("path_m").at("max"));
    EXPECT_LT(examples.front().at("path_m").get<float>(),
              examples.back().at("path_m").get<float>());
}
// ---- The landmark start: one search, shared by every landscape that opts in.

nlohmann::json CandidateJson(const char* name) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    std::ifstream file(root / "test/fixtures/worldgen/mountains" / name);
    return nlohmann::json::parse(file);
}

world::TerrainPresetLoadResult Load(const nlohmann::json& preset) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    return world::LoadTerrainPresetFromJson(preset, root / "data", "mountain_survey_test");
}

TEST(MountainSurvey, AWalkDoesNotSqueezeThroughTheCornerOfTwoWalls) {
    // A wall of blocked cells along x + z == 8 splits a 9 x 9 map. The one diagonal step across
    // it passes between two blocked cells; with a cell of the wall open, the walk crosses.
    constexpr std::size_t side = 9;
    auto grid = FlatGrid(side);
    std::vector<unsigned char> walkable(side * side, 1);
    for (std::size_t i = 0; i < side; ++i) {
        walkable[i * side + (side - 1 - i)] = 0;
    }
    const auto reaches = [&](const std::vector<unsigned char>& ground) {
        std::vector<float> distance(grid.cells.size(), World::LandmarkSight::kUnreached);
        std::vector<std::size_t> touched;
        World::LandmarkSight::Walk(grid, ground, 0, 10000.0f, distance, touched);
        return distance[side * side - 1] != World::LandmarkSight::kUnreached;
    };
    EXPECT_FALSE(reaches(walkable));
    walkable[4 * side + 4] = 1;
    EXPECT_TRUE(reaches(walkable));
}

TEST(MountainSurvey, TheDefaultWindowIsFiveToTenMinutesAtTheWalkingSpeed) {
    // The survey and the start search must agree with the body step and with each other, or a
    // start the search accepts could be refused by the survey that judges it.
    const Window window;
    EXPECT_FLOAT_EQ(window.near_m, ::luminumbra::body::kWalkSpeedMmS / 1000.0f * 300.0f);
    EXPECT_FLOAT_EQ(window.far_m, ::luminumbra::body::kWalkSpeedMmS / 1000.0f * 600.0f);
    const Systems::StartLandmarkRule rule;
    EXPECT_FLOAT_EQ(rule.min_relief_m, window.min_relief_m);
    EXPECT_FLOAT_EQ(rule.min_walk_s * World::LandmarkSight::kWalkSpeedMS, window.near_m);
    EXPECT_FLOAT_EQ(rule.max_walk_s * World::LandmarkSight::kWalkSpeedMS, window.far_m);
}

TEST(MountainSurvey, APresetWithoutTheStartBlockKeepsTheRingSearchStart) {
    auto preset = CandidateJson("ridgeline.json");
    preset.at("generation_params").erase("start");
    const auto loaded = Load(preset);
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    EXPECT_FALSE(loaded.params.start.enabled);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator generator(&jobs, nullptr, loaded.params, 424242);
    const auto start = World::TerrainSpawn(generator);
    const auto legacy = World::LegacyTerrainSpawn(generator);
    EXPECT_EQ(start, legacy);
    // The same preset with the block is a different start rule, on the same terrain.
    preset["generation_params"]["start"] = {{"landmark_in_sight", true}};
    const auto opted = Load(preset);
    ASSERT_TRUE(opted.ok) << testing::PrintToString(opted.errors);
    EXPECT_TRUE(opted.params.start.enabled);
    EXPECT_EQ(opted.params.peaks_amplitude, loaded.params.peaks_amplitude);
}

TEST(MountainSurvey, TheStartBlockRefusesValuesNoSearchCouldUse) {
    auto preset = CandidateJson("ridgeline.json");
    const auto refused = [&](const nlohmann::json& block) {
        preset["generation_params"]["start"] = block;
        return !Load(preset).ok;
    };
    EXPECT_FALSE(refused({{"landmark_in_sight", true}, {"max_candidates", 64}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"max_candidates", 0}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"max_candidates", 100000}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"min_walk_s", 600}, {"max_walk_s", 300}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"search_radius_m", 1.0e9}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"min_relief_m", -5}}));
    // A count is a whole number; 2.5 candidates is a typo, not a request for 2.
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"max_candidates", 2.5}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", true}, {"max_candidates", "many"}}));
    EXPECT_TRUE(refused({{"landmark_in_sight", "yes"}}));
    EXPECT_TRUE(refused(true));
}

TEST(MountainSurvey, ABlockThatCannotApplyIsReportedNotSilentlyDropped) {
    const auto warned = [](const nlohmann::json& preset, const std::string& text) {
        const auto loaded = Load(preset);
        EXPECT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        return std::any_of(loaded.warnings.begin(), loaded.warnings.end(), [&](const auto& line) {
            return line.find(text) != std::string::npos;
        });
    };
    auto preset = CandidateJson("ridgeline.json");
    EXPECT_FALSE(warned(preset, "ignored"));
    // The rule is off without the flag; a block with only tuning numbers says so.
    preset["generation_params"]["start"] = {{"min_relief_m", 180}};
    EXPECT_TRUE(warned(preset, "no landmark_in_sight"));
    // The landmark start needs the climate terrain revision; an older one starts the old way.
    preset = CandidateJson("balanced.json");
    preset["generation_params"]["terrain"]["surface_sampling_revision"] = 2;
    preset["generation_params"]["start"] = {{"landmark_in_sight", true}};
    EXPECT_TRUE(warned(preset, "ignored at surface_sampling_revision 2"));
}

TEST(MountainSurvey, TheChosenStartIsTheSameForEveryWorkerCountAndFreshWorld) {
    auto preset = CandidateJson("massif.json");
    preset["generation_params"]["start"] = {{"landmark_in_sight", true}, {"max_candidates", 24}};
    const auto loaded = Load(preset);
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator host(&jobs, nullptr, loaded.params, 424243);
    const Generator guest(&jobs, nullptr, loaded.params, 424243);
    const auto one = World::SearchStart(host, 1);
    const auto four = World::SearchStart(guest, 4);
    EXPECT_EQ(one.position, four.position);
    EXPECT_EQ(one.candidates, four.candidates);
    EXPECT_EQ(one.rank, four.rank);
    EXPECT_EQ(one.met, four.met);
    EXPECT_EQ(one.summit, four.summit);
    // World creation searches on a sampler with no job system; it must give the same start.
    const Generator bare(nullptr, nullptr, loaded.params, 424243);
    const auto alone = World::SearchStart(bare);
    EXPECT_EQ(alone.position, one.position);
    EXPECT_EQ(alone.rank, one.rank);
    // The world's own answer is that same start, and it is ground a player can stand on.
    EXPECT_EQ(World::TerrainSpawn(host), one.position);
    EXPECT_EQ(World::TerrainSpawn(guest), one.position);
    EXPECT_TRUE(World::ViableSpawn(host, one.position.x, one.position.z));
    EXPECT_GT(one.position.y, host.GeneratedWaterAt(one.position.x, one.position.z).level);
    EXPECT_FLOAT_EQ(one.position.y, host.GetTerrainHeightAt(one.position.x, one.position.z));
}

TEST(MountainSurvey, WhenTheCapEndsTheSearchTheBestStartIsKeptAndSaidToMissTheRule) {
    // No summit is 5 km above any start, so the rule can never be met. The search must stop at
    // its cap, and still give a start the player can stand on.
    auto preset = CandidateJson("massif.json");
    preset["generation_params"]["start"] = {
        {"landmark_in_sight", true}, {"min_relief_m", 5000}, {"max_candidates", 3}};
    const auto loaded = Load(preset);
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator generator(&jobs, nullptr, loaded.params, 424242);
    const auto choice = World::SearchStart(generator);
    EXPECT_FALSE(choice.met);
    EXPECT_TRUE(choice.capped);
    EXPECT_FALSE(choice.fallback);
    EXPECT_EQ(choice.candidates, 3);
    EXPECT_LT(choice.rank, World::kStartMaxRank);
    EXPECT_TRUE(World::ViableSpawn(generator, choice.position.x, choice.position.z));
}

TEST(MountainSurvey, ANotTrappedStartAlwaysBeatsATrappedOneHoweverWellItScores) {
    using World::Outranks;
    using World::StartScore;
    const StartScore pocket_with_a_summit{true, 5, 300.0f};
    const StartScore open_without_one{false, 2, 4000.0f};
    EXPECT_TRUE(Outranks(open_without_one, pocket_with_a_summit));
    EXPECT_FALSE(Outranks(pocket_with_a_summit, open_without_one));
    // Equal open candidates keep the one nearer the origin, which came first.
    EXPECT_FALSE(Outranks({false, 3, 4000.0f}, {false, 3, 2000.0f}));
    EXPECT_TRUE(Outranks({false, 4, 1500.0f}, {false, 3, 4000.0f}));
    // Between closed pockets the larger one wins before the score does.
    EXPECT_TRUE(Outranks({true, 2, 600.0f}, {true, 5, 300.0f}));
}

TEST(MountainSurvey, WhenNoRuleCanBeMetTheStartStillHasRoomToWalkAndIsNotInWater) {
    // No summit is 5 km above anything, so every candidate misses the rule and the best one is
    // kept. Over several worlds that start must be on dry viable ground with open ground around.
    for (const int seed : {424242, 424243, 424244, 424245}) {
        auto preset = CandidateJson("ridgeline.json");
        preset["generation_params"]["start"] = {
            {"landmark_in_sight", true}, {"min_relief_m", 5000}, {"max_candidates", 24}};
        const auto loaded = Load(preset);
        ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
        JobSystem jobs;
        jobs.startup(kWorkers);
        const Generator generator(&jobs, nullptr, loaded.params, seed);
        const auto choice = World::SearchStart(generator);
        EXPECT_FALSE(choice.met) << seed;
        EXPECT_FALSE(choice.trapped) << seed;
        EXPECT_GE(choice.reach_m, World::kStartReachM) << seed;
        EXPECT_TRUE(World::ViableSpawn(generator, choice.position.x, choice.position.z)) << seed;
        EXPECT_GT(choice.position.y,
                  generator.GeneratedWaterAt(choice.position.x, choice.position.z).level)
            << seed;
    }
}

TEST(MountainSurvey, AWorldWithNoDryGroundFallsBackToTheRingSearchStart) {
    auto preset = CandidateJson("massif.json");
    const auto loaded = Load(preset);
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    auto params = loaded.params;
    params.start.enabled = true;
    params.height_offset = -4000.0f; // everything under the sea
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator generator(&jobs, nullptr, params, 424242);
    const auto choice = World::SearchStart(generator);
    EXPECT_TRUE(choice.fallback);
    EXPECT_TRUE(choice.trapped);
    EXPECT_FALSE(choice.met);
    EXPECT_EQ(choice.candidates, 0);
    EXPECT_EQ(choice.position, World::LegacyTerrainSpawn(generator));
}

TEST(MountainSurvey, TheWorkOfTheWorstLegalPresetIsBoundedByTheWalkBudget) {
    // The largest walk window, radius and candidate count the loader allows, and a relief no
    // summit has, so nothing ends the search early. It must stop at the walk budget, long
    // before 256 candidates.
    auto preset = CandidateJson("massif.json");
    preset["generation_params"]["start"] = {{"landmark_in_sight", true},
                                            {"min_relief_m", 5000},
                                            {"max_walk_s", 7200},
                                            {"search_radius_m", 4096},
                                            {"max_candidates", 256}};
    const auto loaded = Load(preset);
    ASSERT_TRUE(loaded.ok) << testing::PrintToString(loaded.errors);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator generator(&jobs, nullptr, loaded.params, 424242);
    const auto choice = World::SearchStart(generator);
    EXPECT_TRUE(choice.capped);
    EXPECT_LT(choice.candidates, 256);
    EXPECT_TRUE(World::ViableSpawn(generator, choice.position.x, choice.position.z));
}

TEST(MountainSurvey, ARecordedStartIsReturnedInsteadOfASearchAndSurvivesNewRules) {
    auto preset = CandidateJson("massif.json");
    preset["generation_params"]["start"] = {{"landmark_in_sight", true}};
    const auto first = Load(preset);
    ASSERT_TRUE(first.ok) << testing::PrintToString(first.errors);
    // A retuned search: a taller landmark and narrower walking window that moves the chosen start.
    preset["generation_params"]["start"] = {{"landmark_in_sight", true},
                                            {"min_relief_m", 190},
                                            {"min_walk_s", 500},
                                            {"max_walk_s", 600}};
    const auto retuned = Load(preset);
    ASSERT_TRUE(retuned.ok) << testing::PrintToString(retuned.errors);
    JobSystem jobs;
    jobs.startup(kWorkers);
    const Generator creation(&jobs, nullptr, first.params, 424243);
    const auto saved = World::TerrainSpawn(creation);
    const Generator unpinned(&jobs, nullptr, retuned.params, 424243);
    ASSERT_NE(World::TerrainSpawn(unpinned), saved) << "the retuned rule must move this start";
    Generator reopened(&jobs, nullptr, retuned.params, 424243);
    auto recorded = std::make_shared<World::StartChoice>();
    recorded->position = saved;
    recorded->recorded = true;
    reopened.RecordStart(recorded);
    EXPECT_EQ(World::TerrainSpawn(reopened), saved);
    EXPECT_TRUE(World::ChooseStart(reopened).recorded);
    // A new seed or new settings drop the record: it belongs to one world.
    reopened.set_seed(424244);
    EXPECT_FALSE(World::ChooseStart(reopened).recorded);
}
} // namespace
