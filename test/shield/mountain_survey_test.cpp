#include "diagnostics/MountainSurvey.h"
#include "fixtures/TerrainFixtureParams.h"
#include "world/TerrainPresetLoader.h"

#include <array>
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
} // namespace
