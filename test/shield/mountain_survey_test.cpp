#include "diagnostics/MountainSurvey.h"
#include "fixtures/TerrainFixtureParams.h"
#include "world/TerrainPresetLoader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World::Mountains;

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
    return Measure(grid, jobs).report.at("landmarks");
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
} // namespace
