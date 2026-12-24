#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/FarLodStore.h"
#include "rendering/WaterfallDetect.h"
#include "rendering/passes/ParticlePass.h"
#include "rendering/passes/WaterfallPass.h"
#include "world/TerrainPresetLoader.h"

#include <glad/glad.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using Luminumbra::Rendering::ParticlePass;
using Luminumbra::Rendering::WaterfallPass;

TEST(WaterfallSheetDefects, MeasuredFloatingMissingDryAndSupportedSheets) {
    using namespace Luminumbra::Rendering;
    EXPECT_EQ(ClassifyWaterfallSheet(18.08f, 14.26f, 1.0f, 1, false), WATERFALL_SHEET_FLOATING);
    // Generation alone never proves a live draw: the faint outlet drained.
    EXPECT_EQ(ClassifyWaterfallSheet(19.03f, 19.03f, 0.0f, 0, true, 19.03f),
              WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(19.03f, 19.03f, 0.019f, 0, false), WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(19.03f, 19.03f, 0.02f, 0, false), WATERFALL_NOT_DRAWN);
    EXPECT_EQ(ClassifyWaterfallSheet(14.26f, 14.26f, 1.0f, 1, false), WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(18.08f, 14.26f, 1.0f, 1, true, 18.08f),
              WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(18.24f, 14.26f, 1.0f, 1, true, 18.08f),
              WATERFALL_SHEET_FLOATING);
    EXPECT_EQ(ClassifyWaterfallSheet(14.26f, 14.26f, 0.0f, 0, true, 14.0f),
              WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(0.15f, 0.0f, 1.0f, 1, false), WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(0.151f, 0.0f, 1.0f, 0, false),
              static_cast<WaterfallSheetDefects>(WATERFALL_NOT_DRAWN | WATERFALL_SHEET_FLOATING));
}

// A river that has filled its step shows no fall, so no droplets may hang over it.
TEST(WaterfallSheetDefects, NoSprayWhereTheWaterHasLevelledOutOrIsFarAway) {
    using Luminumbra::Rendering::WaterfallPass;
    EXPECT_FLOAT_EQ(WaterfallPass::VisibleFallFactor(4.f, 4.f), 1.f);
    EXPECT_FLOAT_EQ(WaterfallPass::VisibleFallFactor(4.f, .1f), 0.f);
    EXPECT_FLOAT_EQ(WaterfallPass::VisibleFallFactor(4.f, -1.f), 0.f);
    EXPECT_FLOAT_EQ(WaterfallPass::SprayDistanceFactor(20.f), 1.f);
    EXPECT_FLOAT_EQ(WaterfallPass::SprayDistanceFactor(200.f), 0.f);
}

TEST(WaterfallSheetDefects, NoWhiteSliverOnTheDistantRiverSheet) {
    using Luminumbra::Rendering::WaterfallPass;
    for (const bool live : {false, true}) {
        EXPECT_FLOAT_EQ(WaterfallPass::DistantFallFactor(3.f, 225.f, live), 0.f);
        EXPECT_FLOAT_EQ(WaterfallPass::DistantFallFactor(6.f, 225.f, live), 0.f);
        EXPECT_FLOAT_EQ(WaterfallPass::DistantFallFactor(20.f, 225.f, live), 1.f);
    }
    EXPECT_FLOAT_EQ(WaterfallPass::DistantFallFactor(3.f, 20.f, false), 0.f);
    EXPECT_FLOAT_EQ(WaterfallPass::DistantFallFactor(3.f, 20.f, true), 1.f);
}

TEST(WaterfallAdoption, GeneratedResidentRiverCrestExceedsLiveWaterDrawThreshold) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    const auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0, 0, 0));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    Luminumbra::Rendering::WaterfallSite site;
    site.crest = {0.5f, world.GetTerrainHeightAt(0.5f, 0.5f), 0.5f};
    ASSERT_GT(site.crest.y, Luminumbra::SEA_LEVEL);
    ASSERT_TRUE(world.debug_water_grid_at(site.crest.x, site.crest.z));
    EXPECT_GT(Luminumbra::Rendering::LiveWaterFactorAt(world, site), 0.02f);
    std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 0);
    chunk->water_level_data = chunk->water_sim_terrain_height;
    EXPECT_EQ(Luminumbra::Rendering::LiveWaterFactorAt(world, site), 0.0f);
}

// A fixed course over steep, high terrain has exactly a tenth metre of generated
// water at every crest. A zero-frequency course has constant influence; scale
// the depth by that measured influence without a search or external terrain data.
Luminumbra::Systems::TerrainGenParams ShallowRiverParams() {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = 70.0f;
    params.base_frequency = 0.04f;
    params.octaves = 1;
    params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_frequency = 0.0f;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    const Luminumbra::Systems::SHIELD_WorldSystem probe(nullptr, nullptr, params, 777);
    // The wide band contains every PV value, so influence is always at least 0.5.
    params.river_depth = 0.1f / probe.RiverInfluenceAt(0.0f, 0.0f);
    params.river_max_carve = 1.0f;
    return params;
}

TEST(WaterfallDetection, DefaultAdmitsTenthMetreCrestsAndStrictThresholdRejectsThem) {
    using namespace Luminumbra::Rendering;
    EXPECT_FLOAT_EQ(WaterfallDetectParams{}.min_crest_water_depth, 0.05f);
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    WaterfallDetectParams defaults;
    defaults.half_extent = 64; // A bounded 33 by 33 lattice over steep synthetic terrain.
    const auto sites = DetectWaterfalls(world, defaults);
    ASSERT_FALSE(sites.empty());
    for (const auto& site : sites) {
        const float bed = world.GetTerrainHeightAt(site.crest.x, site.crest.z);
        const float surface = world.WaterLevelAt(site.crest.x, site.crest.z);
        const float depth = surface - bed;
        EXPECT_GE(depth, 0.05f);
        EXPECT_LT(depth, 0.25f);
        // Compare the surface addition directly to account for float spacing at 200 m.
        EXPECT_FLOAT_EQ(surface, bed + 0.1f);
    }
    auto strict = defaults;
    strict.min_crest_water_depth = 0.25f;
    EXPECT_TRUE(DetectWaterfalls(world, strict).empty());
}

TEST(WaterfallDetection, CacheHonoursSubMillimetreThresholdDifferences) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    WaterfallDetectParams lower;
    lower.half_extent = 64; // A bounded 33 by 33 lattice, as in the shallow-crest test.
    const auto baseline = DetectWaterfalls(world, lower);
    ASSERT_FALSE(baseline.empty());
    float minimum_depth = std::numeric_limits<float>::infinity();
    for (const auto& site : baseline) {
        // Match the detection subtraction, including float rounding at the crest.
        const float crest_water = world.WaterLevelAt(site.crest.x, site.crest.z);
        const float crest_bed = world.GetTerrainHeightAt(site.crest.x, site.crest.z);
        minimum_depth = std::min(minimum_depth, crest_water - crest_bed);
    }
    lower.min_crest_water_depth = minimum_depth;
    auto upper = lower;
    upper.min_crest_water_depth =
        std::nextafter(minimum_depth, std::numeric_limits<float>::infinity());
    ASSERT_LT(lower.min_crest_water_depth, upper.min_crest_water_depth);
    ASSERT_EQ(std::lround(static_cast<double>(lower.min_crest_water_depth) * 1000.0),
              std::lround(static_cast<double>(upper.min_crest_water_depth) * 1000.0));
    const std::array parameters{lower, upper};
    const std::array uncached{DetectWaterfalls(world, lower), DetectWaterfalls(world, upper)};
    ASSERT_FALSE(uncached[0].empty());
    // The measured minimum crest must disappear above its exact depth. Assert
    // differing uncached output so cache checks cannot pass vacuously.
    ASSERT_NE(HashWaterfallSites(uncached[0]), HashWaterfallSites(uncached[1]));
    EXPECT_FALSE(MakeWaterfallDetectKey(world, lower) == MakeWaterfallDetectKey(world, upper));
    for (const std::size_t first : {0u, 1u}) {
        SCOPED_TRACE(first);
        const std::size_t second = 1u - first;
        WaterfallSiteCache cache; // Two entries, below the eight-entry eviction cap.
        const auto& first_sites = cache.sites_for(world, parameters[first]);
        EXPECT_EQ(first_sites.size(), uncached[first].size());
        EXPECT_EQ(HashWaterfallSites(first_sites), HashWaterfallSites(uncached[first]));
        const auto& second_sites = cache.sites_for(world, parameters[second]);
        EXPECT_EQ(second_sites.size(), uncached[second].size());
        EXPECT_EQ(HashWaterfallSites(second_sites), HashWaterfallSites(uncached[second]));
        EXPECT_NE(&first_sites, &second_sites);
        EXPECT_EQ(cache.cached_world_count(), 2u);
    }
}

TEST(WaterfallDetection, SignedZeroParametersShareCacheKey) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
    WaterfallDetectParams positive;
    positive.min_crest_water_depth = 0.0f;
    auto negative = positive;
    negative.min_crest_water_depth = -0.0f;
    EXPECT_TRUE(MakeWaterfallDetectKey(world, positive) == MakeWaterfallDetectKey(world, negative));
}

TEST(WaterfallLatticeStep, CountUsesFloatDivisionAndCoversTheWindowForAnyStep) {
    using Luminumbra::World::MakeWaterfallLattice;
    // The shipped defaults keep their historical 385 by 385 lattice.
    const auto defaults = MakeWaterfallLattice(768, 4.0f);
    EXPECT_FLOAT_EQ(defaults.step, 4.0f);
    EXPECT_EQ(defaults.side, 385);

    for (const int half : {0, 1, 64, 100, 768}) {
        for (const float requested : {0.5f, 0.6f, 0.75f, 1.0f, 1.5f, 2.5f, 3.0f, 4.0f, 7.25f}) {
            const auto lattice = MakeWaterfallLattice(half, requested);
            ASSERT_FLOAT_EQ(lattice.step, requested);
            ASSERT_GE(lattice.side, 1);
            const double step = static_cast<double>(lattice.step);
            const double last = -static_cast<double>(half) + (lattice.side - 1) * step;
            // The last sample stays inside the window and no further sample fits.
            EXPECT_LE(last, static_cast<double>(half) + 1.0e-4)
                << "half " << half << " step " << requested;
            EXPECT_GT(last + step, static_cast<double>(half))
                << "half " << half << " step " << requested;
        }
    }
    // Exact fractional counts: 128 / 0.75 = 170.67 and 128 / 1.5 = 85.33.
    EXPECT_EQ(MakeWaterfallLattice(64, 0.5f).side, 257);
    EXPECT_EQ(MakeWaterfallLattice(64, 0.75f).side, 171);
    EXPECT_EQ(MakeWaterfallLattice(64, 1.5f).side, 86);
}

TEST(WaterfallLatticeStep, InvalidInputsAreValidatedAndBounded) {
    using Luminumbra::World::MakeWaterfallLattice;
    constexpr float kDefaultStep = Luminumbra::World::WaterfallDetectParams{}.lattice_step;
    EXPECT_FLOAT_EQ(MakeWaterfallLattice(64, 0.1f).step, 0.5f);
    EXPECT_FLOAT_EQ(MakeWaterfallLattice(64, -3.0f).step, 0.5f);
    EXPECT_FLOAT_EQ(MakeWaterfallLattice(64, std::numeric_limits<float>::quiet_NaN()).step,
                    kDefaultStep);
    EXPECT_FLOAT_EQ(MakeWaterfallLattice(64, std::numeric_limits<float>::infinity()).step,
                    kDefaultStep);
    EXPECT_EQ(MakeWaterfallLattice(-5, 4.0f).side, 1);
    EXPECT_EQ(MakeWaterfallLattice(-5, 4.0f).half, 0);
    const auto huge = MakeWaterfallLattice(std::numeric_limits<int>::max(), 0.5f);
    EXPECT_GE(huge.side, 1);
    EXPECT_LE(huge.side, Luminumbra::World::kMaxWaterfallLatticeSide);
}

// Every lattice must stay inside the sample budget, must keep covering the whole requested
// window with its effective step, and must raise the step no more than the budget needs.
void ExpectBoundedCoveringLattice(int half, float requested) {
    using Luminumbra::World::kMaxWaterfallLatticeSamples;
    using Luminumbra::World::MakeWaterfallLattice;
    SCOPED_TRACE(testing::Message() << "half " << half << " step " << requested);
    const auto lattice = MakeWaterfallLattice(half, requested);
    ASSERT_GE(lattice.side, 1);
    const std::int64_t side = lattice.side;
    EXPECT_LE(side * side, kMaxWaterfallLatticeSamples);
    EXPECT_EQ(lattice.half, half);
    EXPECT_GE(lattice.step, requested);
    const double step = static_cast<double>(lattice.step);
    const double last = -static_cast<double>(half) + static_cast<double>(side - 1) * step;
    // The whole window is surveyed: the last sample is inside it and no further one fits.
    EXPECT_LE(last, static_cast<double>(half) + 1.0e-4);
    EXPECT_GT(last + step, static_cast<double>(half));
    if (lattice.step > requested) {
        // The raised step is the smallest float that fits: the next smaller one needs too
        // many samples.
        const float smaller = std::nextafter(lattice.step, 0.0f);
        const double smaller_count =
            std::floor(2.0 * static_cast<double>(half) / static_cast<double>(smaller)) + 1.0;
        EXPECT_GT(smaller_count, static_cast<double>(Luminumbra::World::kMaxWaterfallLatticeSide));
    }
}

TEST(WaterfallLatticeStep, ExtremeExtentsFitTheSampleBudgetAndStillCoverTheWindow) {
    using Luminumbra::World::kMaxWaterfallLatticeSamples;
    using Luminumbra::World::kMaxWaterfallLatticeSide;
    constexpr int kIntMax = std::numeric_limits<int>::max();
    for (const int half : {kIntMax, 1 << 20, 1 << 16, 100000, 8192, 4096, 2049, 768}) {
        for (const float requested : {0.5f, 0.6f, 1.0f, 3.7f, 4.0f, 1000.0f}) {
            ExpectBoundedCoveringLattice(half, requested);
        }
    }
    const auto extreme = Luminumbra::World::MakeWaterfallLattice(kIntMax, 0.5f);
    const std::int64_t extreme_side = extreme.side;
    EXPECT_LE(extreme_side * extreme_side, kMaxWaterfallLatticeSamples);
    EXPECT_LE(extreme_side, kMaxWaterfallLatticeSide);
    EXPECT_GT(extreme.step, 0.5f);
    // A request that already fits is never changed, right up to the budget edge: 4096 samples
    // per axis need a span below 4096 steps.
    const auto edge = Luminumbra::World::MakeWaterfallLattice(2047, 1.0f);
    EXPECT_EQ(edge.side, 4095);
    EXPECT_FLOAT_EQ(edge.step, 1.0f);
    const auto over = Luminumbra::World::MakeWaterfallLattice(2048, 1.0f);
    EXPECT_EQ(over.side, 4096);
    EXPECT_GT(over.step, 1.0f);
}

TEST(WaterfallLatticeStep, ShippedDefaultAndMinimumStepLatticesAreUnchanged) {
    using Luminumbra::World::MakeWaterfallLattice;
    using Luminumbra::World::WaterfallDetectParams;
    const WaterfallDetectParams defaults;
    const auto shipped = MakeWaterfallLattice(defaults.half_extent, defaults.lattice_step);
    EXPECT_EQ(shipped.side, 385);
    EXPECT_FLOAT_EQ(shipped.step, 4.0f);
    EXPECT_EQ(shipped.half, 768);
    const auto fine = MakeWaterfallLattice(defaults.half_extent, 0.5f);
    EXPECT_EQ(fine.side, 3073);
    EXPECT_FLOAT_EQ(fine.step, 0.5f);
}

TEST(WaterfallLatticeStep, ExtremeExtentSurveyIsBoundedByTheSampleBudget) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::World::kMaxWaterfallLatticeSamples;
    using Luminumbra::World::MakeWaterfallLattice;
    using Luminumbra::World::WaterfallSurveyStats;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);

    // A bounded survey reports exactly the lattice it visited.
    WaterfallDetectParams compact_params;
    compact_params.half_extent = 32;
    WaterfallSurveyStats small_stats;
    (void)DetectWaterfalls(world, compact_params, &small_stats);
    EXPECT_EQ(small_stats.lattice.side, 17);
    EXPECT_FLOAT_EQ(small_stats.lattice.step, 4.0f);
    EXPECT_EQ(small_stats.river_samples, 17 * 17);
    EXPECT_EQ(small_stats.lake_samples, 0);

    // The detector surveys the lattice from MakeWaterfallLattice, so check that first: an
    // unbounded lattice must fail here instead of running for hours.
    WaterfallDetectParams extreme;
    extreme.half_extent = 1 << 20;
    extreme.lattice_step = 0.5f;
    // Every sample is off the river course, which keeps this survey of the full budget cheap.
    extreme.river_threshold = std::numeric_limits<float>::max();
    const auto lattice = MakeWaterfallLattice(extreme.half_extent, extreme.lattice_step);
    const std::int64_t side = lattice.side;
    ASSERT_LE(side * side, kMaxWaterfallLatticeSamples);

    WaterfallSurveyStats stats;
    const auto sites = DetectWaterfalls(world, extreme, &stats);
    EXPECT_TRUE(sites.empty());
    EXPECT_EQ(stats.lattice.side, lattice.side);
    EXPECT_FLOAT_EQ(stats.lattice.step, lattice.step);
    EXPECT_GT(stats.lattice.step, extreme.lattice_step);
    EXPECT_EQ(stats.river_samples, side * side);
    EXPECT_LE(stats.river_samples, kMaxWaterfallLatticeSamples);
    EXPECT_EQ(stats.lake_samples, 0);
}

TEST(WaterfallLatticeStep, SubMetreStepsSurveyWithoutDividingByZero) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    WaterfallDetectParams params;
    params.half_extent = 32;
    for (const float step : {0.5f, 0.75f}) {
        params.lattice_step = step;
        const auto sites = DetectWaterfalls(world, params);
        for (const auto& site : sites) {
            EXPECT_GE(site.crest.x, -32.0f) << "step " << step;
            EXPECT_LE(site.crest.x, 32.0f) << "step " << step;
            EXPECT_GE(site.crest.z, -32.0f) << "step " << step;
            EXPECT_LE(site.crest.z, 32.0f) << "step " << step;
        }
        EXPECT_EQ(HashWaterfallSites(sites), HashWaterfallSites(DetectWaterfalls(world, params)));
    }
}

TEST(WaterfallLatticeStep, FractionalStepsDoNotSurveyBeyondTheWindow) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    WaterfallDetectParams params;
    params.half_extent = 64;
    for (const float step : {1.5f, 2.5f}) {
        params.lattice_step = step;
        const auto sites = DetectWaterfalls(world, params);
        ASSERT_FALSE(sites.empty()) << "step " << step;
        for (const auto& site : sites) {
            EXPECT_GE(site.crest.x, -64.0f) << "step " << step;
            EXPECT_LE(site.crest.x, 64.0f) << "step " << step;
            EXPECT_GE(site.crest.z, -64.0f) << "step " << step;
            EXPECT_LE(site.crest.z, 64.0f) << "step " << step;
        }
    }
}

// Crest coordinates come straight from the lattice, so every crest must sit on a multiple
// of the effective step measured from the window corner.
void ExpectCrestsOnLattice(const std::vector<Luminumbra::World::WaterfallSite>& sites,
                           int half,
                           float step) {
    for (const auto& site : sites) {
        for (const float coordinate : {site.crest.x, site.crest.z}) {
            const double index = (static_cast<double>(coordinate) + half) / step;
            EXPECT_NEAR(index, std::round(index), 1.0e-3)
                << "crest " << coordinate << " off the " << step << " m lattice";
        }
    }
}

TEST(WaterfallLatticeStep, FractionalStepsSurveyExactlyTheRequestedLattice) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    struct Case {
        float step;
        int side;
    };
    // side = floor(128 / step) + 1 over the 64 m half extent.
    for (const Case c : {Case{1.5f, 86}, Case{2.5f, 52}, Case{3.5f, 37}}) {
        SCOPED_TRACE(c.step);
        WaterfallDetectParams params;
        params.half_extent = 64;
        params.lattice_step = c.step;
        Luminumbra::World::WaterfallSurveyStats stats;
        const auto sites = DetectWaterfalls(world, params, &stats);
        EXPECT_FLOAT_EQ(stats.lattice.step, c.step);
        EXPECT_EQ(stats.lattice.side, c.side);
        EXPECT_EQ(stats.river_samples, static_cast<std::int64_t>(c.side) * c.side);
        ASSERT_FALSE(sites.empty());
        ExpectCrestsOnLattice(sites, 64, c.step);
    }
}

TEST(WaterfallLatticeStep, SubOneStepsSurveyExactlyTheRequestedLattice) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    struct Case {
        float step;
        int side;
    };
    for (const Case c : {Case{0.5f, 257}, Case{0.75f, 171}}) {
        SCOPED_TRACE(c.step);
        WaterfallDetectParams params;
        params.half_extent = 64;
        params.lattice_step = c.step;
        Luminumbra::World::WaterfallSurveyStats stats;
        const auto sites = DetectWaterfalls(world, params, &stats);
        EXPECT_FLOAT_EQ(stats.lattice.step, c.step);
        EXPECT_EQ(stats.lattice.side, c.side);
        EXPECT_EQ(stats.river_samples, static_cast<std::int64_t>(c.side) * c.side);
        ExpectCrestsOnLattice(sites, 64, c.step);
    }
}

TEST(WaterfallLatticeStep, DegenerateStepsAreValidatedByTheDetector) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    constexpr float kDefaultStep = Luminumbra::World::WaterfallDetectParams{}.lattice_step;
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();
    struct Case {
        float requested;
        float effective;
        int side;
    };
    // A 16 m window: 0.5 m needs 33 samples per axis, 4 m needs 5.
    for (const Case c : {Case{0.0f, 0.5f, 33},
                         Case{-0.0f, 0.5f, 33},
                         Case{-2.0f, 0.5f, 33},
                         Case{0.1f, 0.5f, 33},
                         Case{kNaN, kDefaultStep, 5},
                         Case{kInf, kDefaultStep, 5},
                         Case{-kInf, kDefaultStep, 5}}) {
        SCOPED_TRACE(c.requested);
        WaterfallDetectParams params;
        params.half_extent = 8;
        params.lattice_step = c.requested;
        Luminumbra::World::WaterfallSurveyStats stats;
        (void)DetectWaterfalls(world, params, &stats);
        EXPECT_FLOAT_EQ(stats.lattice.step, c.effective);
        EXPECT_EQ(stats.lattice.side, c.side);
        EXPECT_EQ(stats.river_samples, static_cast<std::int64_t>(c.side) * c.side);
    }
}

TEST(WaterfallLatticeStep, IntegralDefaultSurveyOfTheSeedCensusWorldIsUnchanged) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Systems::TerrainGenParams{}, 424242);
    const WaterfallDetectParams defaults;
    ASSERT_FLOAT_EQ(defaults.lattice_step, 4.0f);
    ASSERT_EQ(defaults.half_extent, 768);
    Luminumbra::World::WaterfallSurveyStats stats;
    const auto sites = DetectWaterfalls(world, defaults, &stats);
    EXPECT_FLOAT_EQ(stats.lattice.step, 4.0f);
    EXPECT_EQ(stats.lattice.side, 385);
    EXPECT_EQ(stats.river_samples, 385 * 385);
    ExpectCrestsOnLattice(sites, 768, 4.0f);
    // Measured on the unmodified integral-step arithmetic; any change to the survey of the
    // shipped defaults changes this list.
    EXPECT_EQ(sites.size(), 303u);
    EXPECT_EQ(HashWaterfallSites(sites), 13550912307884458580ull);
}

// The survey reads only generated noise (terrain height, river and lake surfaces), so a
// terraform edit advances the water epoch and re-keys the render cache without changing
// the site set. The simulation's crest-column cache is therefore correct to stay keyed on
// the generated identity: it must keep agreeing with a fresh detector pass after an edit.
TEST(WaterfallCrestColumns, BedEditAdvancesEpochButDetectorAndCrestCacheStayInAgreement) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::Systems::SHIELD_WorldSystem;
    SHIELD_WorldSystem world(nullptr, nullptr, ShallowRiverParams(), 777);
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    world.SetWaterSystem(&water);

    const auto crest_columns_of = [](const std::vector<WaterfallSite>& sites) {
        std::vector<Luminumbra::ChunkID> columns;
        for (const auto& site : sites) {
            columns.push_back(Luminumbra::Chunk::calculate_id(
                SHIELD_WorldSystem::world_to_chunk_coords({site.crest.x, 0.0f, site.crest.z})));
        }
        std::sort(columns.begin(), columns.end());
        columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
        return columns;
    };

    const auto sites_before = DetectWaterfalls(world);
    ASSERT_FALSE(sites_before.empty());
    const std::vector<Luminumbra::ChunkID> columns_before = world.waterfall_crest_columns();
    ASSERT_FALSE(columns_before.empty());
    EXPECT_EQ(columns_before, crest_columns_of(sites_before));
    ASSERT_EQ(world.waterfall_crest_scan_count(), 1u);
    const auto key_before = MakeWaterfallDetectKey(world, WaterfallDetectParams{});
    const std::uint64_t epoch_before = world.water_epoch();

    // Dig the bed under the first crest so the edit lands on a real fall.
    const glm::vec3 crest = sites_before.front().crest;
    const auto chunk = std::make_shared<Luminumbra::Chunk>(
        SHIELD_WorldSystem::world_to_chunk_coords({crest.x, 0.0f, crest.z}));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    const std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Luminumbra::Chunk>> owners = {
        {chunk->get_id(), chunk}};
    ASSERT_GT(water.EditTerrainBed({crest.x, 0.0f, crest.z}, -4000, 12.0f, &owners), 0);

    EXPECT_GT(world.water_epoch(), epoch_before);
    EXPECT_FALSE(MakeWaterfallDetectKey(world, WaterfallDetectParams{}) == key_before)
        << "the render cache key must still re-key on the epoch";
    const auto sites_after = DetectWaterfalls(world);
    EXPECT_EQ(HashWaterfallSites(sites_after), HashWaterfallSites(sites_before));
    EXPECT_EQ(world.waterfall_crest_columns(), columns_before);
    EXPECT_EQ(world.waterfall_crest_columns(), crest_columns_of(sites_after));
    EXPECT_EQ(world.waterfall_crest_scan_count(), 1u)
        << "a bed edit must not trigger a second crest scan";
    WaterfallSiteCache cache;
    EXPECT_EQ(cache.sites_for(world, WaterfallDetectParams{}).size(), sites_before.size());
}

TEST(WaterfallDetection, EveryFloatParameterRekeysCacheOnExactBits) {
    using namespace Luminumbra::Rendering;
    const auto terrain = Luminumbra::Test::SyntheticTerrainParams();
    const Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, terrain, 777);
    struct Parameter {
        const char* name;
        float WaterfallDetectParams::*member;
    };
    // All eleven float fields, including all seven formerly omitted inputs.
    constexpr std::array parameters{
        Parameter{"lattice_step", &WaterfallDetectParams::lattice_step},
        Parameter{"min_drop", &WaterfallDetectParams::min_drop},
        Parameter{"min_steepness", &WaterfallDetectParams::min_steepness},
        Parameter{"max_run", &WaterfallDetectParams::max_run},
        Parameter{"river_threshold", &WaterfallDetectParams::river_threshold},
        Parameter{"cluster_radius", &WaterfallDetectParams::cluster_radius},
        Parameter{"lake_surface_epsilon", &WaterfallDetectParams::lake_surface_epsilon},
        Parameter{"lake_outlet_min_drop", &WaterfallDetectParams::lake_outlet_min_drop},
        Parameter{"lake_outlet_min_steepness", &WaterfallDetectParams::lake_outlet_min_steepness},
        Parameter{"lake_outlet_max_run", &WaterfallDetectParams::lake_outlet_max_run},
        Parameter{"min_crest_water_depth", &WaterfallDetectParams::min_crest_water_depth}};
    static_assert(parameters.size() * sizeof(float) + sizeof(int) == sizeof(WaterfallDetectParams),
                  "Add new detection parameters to this coverage table");
    for (const auto& parameter : parameters) {
        SCOPED_TRACE(parameter.name);
        WaterfallDetectParams initial;
        initial.half_extent = 8;
        const auto equivalent = initial;
        auto adjacent = initial;
        adjacent.*parameter.member =
            std::nextafter(initial.*parameter.member, std::numeric_limits<float>::infinity());
        auto changed = initial;
        changed.*parameter.member += 1.0f;
        const auto initial_key = MakeWaterfallDetectKey(world, initial);
        EXPECT_TRUE(initial_key == MakeWaterfallDetectKey(world, equivalent));
        EXPECT_FALSE(initial_key == MakeWaterfallDetectKey(world, adjacent));
        EXPECT_FALSE(initial_key == MakeWaterfallDetectKey(world, changed));
        WaterfallSiteCache cache; // Three entries per row, below the eight-entry eviction cap.
        const auto* original = &cache.sites_for(world, initial);
        EXPECT_EQ(cache.cached_world_count(), 1u);
        EXPECT_EQ(&cache.sites_for(world, equivalent), original);
        EXPECT_EQ(cache.cached_world_count(), 1u);
        const auto* adjacent_entry = &cache.sites_for(world, adjacent);
        EXPECT_NE(adjacent_entry, original);
        EXPECT_EQ(cache.cached_world_count(), 2u);
        const auto* changed_entry = &cache.sites_for(world, changed);
        EXPECT_NE(changed_entry, original);
        EXPECT_NE(changed_entry, adjacent_entry);
        EXPECT_EQ(cache.cached_world_count(), 3u);
        EXPECT_EQ(&cache.sites_for(world, initial), original);

        // Key construction preserves NaN payloads without running detection on them.
        auto first_nan = initial;
        first_nan.*parameter.member = std::bit_cast<float>(std::uint32_t{0x7fc00001});
        const auto identical_nan = first_nan;
        auto second_nan = first_nan;
        second_nan.*parameter.member = std::bit_cast<float>(std::uint32_t{0x7fc00002});
        const auto nan_key = MakeWaterfallDetectKey(world, first_nan);
        EXPECT_TRUE(nan_key == MakeWaterfallDetectKey(world, identical_nan));
        EXPECT_FALSE(nan_key == MakeWaterfallDetectKey(world, second_nan));
    }
}

TEST(WaterfallDetection, TerrainGenerationParametersRekeyCache) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::Systems::SHIELD_WorldSystem;
    using Luminumbra::Systems::TerrainGenParams;
    auto terrain = Luminumbra::Test::SyntheticTerrainParams();
    terrain.rivers_enabled = true;
    terrain.lakes_enabled = true;
    const SHIELD_WorldSystem world(nullptr, nullptr, terrain, 777);
    WaterfallDetectParams detect;
    detect.half_extent = 0; // Each cache miss surveys only one lattice cell.
    const auto key = MakeWaterfallDetectKey(world, detect);
    const auto identical = terrain;
    const SHIELD_WorldSystem identical_world(nullptr, nullptr, identical, 777);
    EXPECT_TRUE(key == MakeWaterfallDetectKey(identical_world, detect));
    EXPECT_EQ(key.terrain_params_hash,
              Luminumbra::World::ComputeTerrainParamsHash(world.get_params(), world.get_seed()));

    struct FloatParameter {
        const char* name;
        float TerrainGenParams::*member;
    };
    // Keep the world-input pins alongside the detection-input table above.
    // Each source is enabled so a changed tuning field is actually consumed.
    constexpr std::array float_parameters{
        FloatParameter{"river_frequency", &TerrainGenParams::river_frequency},
        FloatParameter{"river_pv_min", &TerrainGenParams::river_pv_min},
        FloatParameter{"river_pv_max", &TerrainGenParams::river_pv_max},
        FloatParameter{"river_depth", &TerrainGenParams::river_depth},
        FloatParameter{"river_max_carve", &TerrainGenParams::river_max_carve},
        FloatParameter{"lake_frequency", &TerrainGenParams::lake_frequency},
        FloatParameter{"lake_threshold", &TerrainGenParams::lake_threshold},
        FloatParameter{"lake_depth", &TerrainGenParams::lake_depth},
        FloatParameter{"lake_max_carve", &TerrainGenParams::lake_max_carve},
        FloatParameter{"lake_bank_offset", &TerrainGenParams::lake_bank_offset},
        FloatParameter{"base_amplitude", &TerrainGenParams::base_amplitude},
        FloatParameter{"height_offset", &TerrainGenParams::height_offset}};
    for (const auto& parameter : float_parameters) {
        SCOPED_TRACE(parameter.name);
        auto changed = terrain;
        changed.*parameter.member += 0.001f;
        const SHIELD_WorldSystem changed_world(nullptr, nullptr, changed, 777);
        EXPECT_FALSE(key == MakeWaterfallDetectKey(changed_world, detect));
        WaterfallSiteCache cache;
        const auto* original = &cache.sites_for(world, detect);
        EXPECT_EQ(&cache.sites_for(identical_world, detect), original);
        EXPECT_NE(&cache.sites_for(changed_world, detect), original);
        EXPECT_EQ(cache.cached_world_count(), 2u);
        EXPECT_EQ(&cache.sites_for(world, detect), original);
    }
    struct GateParameter {
        const char* name;
        bool TerrainGenParams::*member;
        bool WaterfallDetectKey::*key_member;
    };
    constexpr std::array gates{GateParameter{"rivers_enabled",
                                             &TerrainGenParams::rivers_enabled,
                                             &WaterfallDetectKey::rivers_enabled},
                               GateParameter{"lakes_enabled",
                                             &TerrainGenParams::lakes_enabled,
                                             &WaterfallDetectKey::lakes_enabled}};
    for (const auto& gate : gates) {
        SCOPED_TRACE(gate.name);
        auto changed = terrain;
        changed.*gate.member = false;
        const SHIELD_WorldSystem changed_world(nullptr, nullptr, changed, 777);
        const auto changed_key = MakeWaterfallDetectKey(changed_world, detect);
        EXPECT_TRUE(key.*gate.key_member);
        EXPECT_FALSE(changed_key.*gate.key_member);
        EXPECT_FALSE(key == changed_key);
        // Exact scan gates still distinguish worlds if the terrain hashes collide.
        auto colliding = changed_key;
        colliding.terrain_params_hash = key.terrain_params_hash;
        EXPECT_FALSE(key == colliding);
    }
}

TEST(WaterfallDetection, BiomeReliefInputsSupplementSharedTerrainIdentity) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::Systems::SHIELD_WorldSystem;
    auto terrain = Luminumbra::Test::SyntheticTerrainParams();
    // An empty table path loads no content, but enabling biomes still constructs
    // the temperature generator consumed by the heightfield's relief modulation.
    terrain.biomes_enabled = true;
    terrain.biome_relief_enabled = true;
    const SHIELD_WorldSystem world(nullptr, nullptr, terrain, 777);
    WaterfallDetectParams detect;
    detect.half_extent = 0;
    const auto key = MakeWaterfallDetectKey(world, detect);

    auto changed_frequency = terrain;
    changed_frequency.temperature_frequency = std::nextafter(terrain.temperature_frequency, 1.0f);
    const SHIELD_WorldSystem frequency_world(nullptr, nullptr, changed_frequency, 777);
    const auto frequency_key = MakeWaterfallDetectKey(frequency_world, detect);
    EXPECT_EQ(key.terrain_params_hash, frequency_key.terrain_params_hash);
    EXPECT_EQ(frequency_key.temperature_frequency_bits,
              std::bit_cast<std::uint32_t>(changed_frequency.temperature_frequency));
    EXPECT_FALSE(key == frequency_key);

    auto changed_gate = terrain;
    changed_gate.biomes_enabled = false;
    const SHIELD_WorldSystem biome_world(nullptr, nullptr, changed_gate, 777);
    const auto biome_key = MakeWaterfallDetectKey(biome_world, detect);
    EXPECT_EQ(key.terrain_params_hash, biome_key.terrain_params_hash);
    EXPECT_TRUE(key.biomes_enabled);
    EXPECT_FALSE(biome_key.biomes_enabled);
    EXPECT_FALSE(key == biome_key);

    WaterfallSiteCache cache;
    const auto* original = &cache.sites_for(world, detect);
    EXPECT_NE(&cache.sites_for(frequency_world, detect), original);
    EXPECT_NE(&cache.sites_for(biome_world, detect), original);
    EXPECT_EQ(cache.cached_world_count(), 3u);
    EXPECT_EQ(&cache.sites_for(world, detect), original);
}

TEST(WaterfallDetection, LakeToggleResurveysSharedCacheInEitherOrder) {
    {
        using namespace Luminumbra::Rendering;
        using Luminumbra::Systems::SHIELD_WorldSystem;
        const auto preset = Luminumbra::world::LoadTerrainPreset(
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/mountains.json");
        ASSERT_TRUE(preset.ok);
        auto terrain = preset.params;
        terrain.rivers_enabled = false;
        terrain.lakes_enabled = true;
        const SHIELD_WorldSystem lakes_on(nullptr, nullptr, terrain, 424242);
        terrain.lakes_enabled = false; // The two worlds differ only in this scan gate.
        const SHIELD_WorldSystem lakes_off(nullptr, nullptr, terrain, 424242);
        const WaterfallDetectParams detect; // Bounded 385 by 385 lattice; same as the visual gate.
        ASSERT_EQ(lakes_on.get_seed(), lakes_off.get_seed());
        ASSERT_EQ(lakes_on.water_epoch(), lakes_off.water_epoch());
        const auto expected = DetectWaterfalls(lakes_on, detect);
        ASSERT_FALSE(expected.empty());
        EXPECT_TRUE(std::all_of(
            expected.begin(), expected.end(), [](const auto& site) { return site.lake_outlet; }));
        EXPECT_TRUE(DetectWaterfalls(lakes_off, detect).empty());
        EXPECT_FALSE(MakeWaterfallDetectKey(lakes_on, detect) ==
                     MakeWaterfallDetectKey(lakes_off, detect));

        WaterfallSiteCache enabled_first;
        const auto& enabled = enabled_first.sites_for(lakes_on, detect);
        ASSERT_FALSE(enabled.empty());
        EXPECT_EQ(HashWaterfallSites(enabled), HashWaterfallSites(expected));
        EXPECT_TRUE(enabled_first.sites_for(lakes_off, detect).empty());
        EXPECT_EQ(enabled_first.cached_world_count(), 2u);
        EXPECT_EQ(&enabled_first.sites_for(lakes_on, detect), &enabled);

        WaterfallSiteCache disabled_first;
        EXPECT_TRUE(disabled_first.sites_for(lakes_off, detect).empty());
        const auto& resurveyed = disabled_first.sites_for(lakes_on, detect);
        EXPECT_FALSE(resurveyed.empty());
        EXPECT_EQ(HashWaterfallSites(resurveyed), HashWaterfallSites(expected));
        EXPECT_EQ(disabled_first.cached_world_count(), 2u);
        EXPECT_TRUE(disabled_first.sites_for(lakes_off, detect).empty());
    }
    {
        using namespace Luminumbra::Rendering;
        auto lake_params = ShallowRiverParams();
        lake_params.lakes_enabled = true;
        // A constant lake field floods the entire bounded river survey. Its flat
        // surface removes the falls; disabling lakes restores the shallow river lips.
        lake_params.lake_frequency = 0.0f;
        lake_params.lake_threshold = -4.0f;
        lake_params.lake_depth = 50.0f;
        lake_params.lake_max_carve = 200.0f;
        auto river_params = lake_params;
        river_params.lakes_enabled = false;
        const Luminumbra::Systems::SHIELD_WorldSystem lake_world(
            nullptr, nullptr, lake_params, 424242);
        const Luminumbra::Systems::SHIELD_WorldSystem river_world(
            nullptr, nullptr, river_params, 424242);
        WaterfallDetectParams detection;
        detection.half_extent = 64; // At most two 33 by 33 candidate scans per survey.
        const auto lake_sites = Luminumbra::World::DetectWaterfalls(lake_world, detection);
        const auto river_sites = Luminumbra::World::DetectWaterfalls(river_world, detection);
        ASSERT_TRUE(lake_sites.empty());
        ASSERT_FALSE(river_sites.empty());
        ASSERT_EQ(lake_world.water_epoch(), river_world.water_epoch());
        ASSERT_FALSE(MakeWaterfallDetectKey(lake_world, detection) ==
                     MakeWaterfallDetectKey(river_world, detection));
        const auto lake_hash = HashWaterfallSites(lake_sites);
        const auto river_hash = HashWaterfallSites(river_sites);
        for (const bool lake_first : {false, true}) {
            SCOPED_TRACE(lake_first);
            WaterfallSiteCache cache;
            const auto& first = lake_first ? lake_world : river_world;
            const auto& second = lake_first ? river_world : lake_world;
            EXPECT_EQ(HashWaterfallSites(cache.sites_for(first, detection)),
                      lake_first ? lake_hash : river_hash);
            EXPECT_EQ(HashWaterfallSites(cache.sites_for(second, detection)),
                      lake_first ? river_hash : lake_hash);
            EXPECT_EQ(cache.cached_world_count(), 2u);
            EXPECT_EQ(HashWaterfallSites(cache.sites_for(first, detection)),
                      lake_first ? lake_hash : river_hash);
            EXPECT_EQ(cache.cached_world_count(), 2u);
        }
    }
}

TEST(WaterfallDetection, ChangedClusteringReturnsFreshSurveyInsteadOfCachedSites) {
    using namespace Luminumbra::Rendering;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, ShallowRiverParams(), 777);
    WaterfallDetectParams separate;
    separate.half_extent = 64;
    separate.min_crest_water_depth = 0.05f; // Isolate cache behaviour from the default change.
    separate.cluster_radius = 0.0f;
    const auto original = DetectWaterfalls(world, separate);
    ASSERT_GT(original.size(), 1u);
    auto merged = separate;
    merged.cluster_radius = 1000.0f; // Larger than the entire bounded survey diagonal.
    const auto fresh = DetectWaterfalls(world, merged);
    ASSERT_EQ(fresh.size(), 1u);
    ASSERT_NE(HashWaterfallSites(original), HashWaterfallSites(fresh));
    WaterfallSiteCache cache;
    EXPECT_EQ(HashWaterfallSites(cache.sites_for(world, separate)), HashWaterfallSites(original));
    EXPECT_EQ(HashWaterfallSites(cache.sites_for(world, merged)), HashWaterfallSites(fresh));
    EXPECT_EQ(cache.cached_world_count(), 2u);
}

TEST(WaterfallDetection, ResolvedTerrainSettingsRekeyCache) {
    using namespace Luminumbra::Rendering;
    const auto initial = ShallowRiverParams();
    const Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, initial, 777);
    WaterfallDetectParams detection;
    detection.half_extent = 8; // Bound each cache probe to a 5 by 5 lattice.
    const auto initial_key = MakeWaterfallDetectKey(world, detection);
    std::array<Luminumbra::Systems::TerrainGenParams, 5> variants{
        initial, initial, initial, initial, initial};
    variants[0].height_offset += 10.0f;
    variants[1].river_depth *= 2.0f;
    variants[2].rivers_enabled = false;
    variants[3].continental_spline[0][1] += 10.0f;
    variants[4].temperature_frequency *= 2.0f;
    for (std::size_t index = 0; index < variants.size(); ++index) {
        SCOPED_TRACE(index);
        const Luminumbra::Systems::SHIELD_WorldSystem changed(
            nullptr, nullptr, variants[index], 777);
        EXPECT_FALSE(initial_key == MakeWaterfallDetectKey(changed, detection));
        WaterfallSiteCache cache;
        const auto* original = &cache.sites_for(world, detection);
        EXPECT_NE(&cache.sites_for(changed, detection), original);
        EXPECT_EQ(cache.cached_world_count(), 2u);
        EXPECT_EQ(&cache.sites_for(world, detection), original);
    }
    const Luminumbra::Systems::SHIELD_WorldSystem equivalent(nullptr, nullptr, initial, 777);
    EXPECT_TRUE(initial_key == MakeWaterfallDetectKey(equivalent, detection));
}

template<typename Result, typename... Args>
Result GLAPIENTRY IgnoreParticleCall(Args...) {
    return Result();
}

template<typename Function>
class ReplaceEntryPoint {
public:
    ReplaceEntryPoint(Function& entry, Function replacement)
        : m_entry(entry)
        , m_original(entry) {
        m_entry = replacement;
    }
    ~ReplaceEntryPoint() {
        m_entry = m_original;
    }
    ReplaceEntryPoint(const ReplaceEntryPoint&) = delete;
    ReplaceEntryPoint& operator=(const ReplaceEntryPoint&) = delete;

private:
    Function& m_entry;
    Function m_original;
};

// Intercept the GL API without creating a context. Retain at most the 288 KiB
// fixture payload so a bad size cannot turn a regression into a large allocation.
class UploadCapture {
public:
    UploadCapture() {
        Active() = this;
    }
    ~UploadCapture() {
        Active() = nullptr;
    }
    UploadCapture(const UploadCapture&) = delete;
    UploadCapture& operator=(const UploadCapture&) = delete;
    std::vector<float> received;
    std::vector<std::size_t> writes;
    unsigned allocations = 0;
    std::size_t current_page_base = 0;
    unsigned deleted_buffers = 0;
    unsigned deleted_arrays = 0;
    bool fail_generation = false;
    bool fail_storage = false;

private:
    static UploadCapture*& Active() {
        static UploadCapture* capture = nullptr;
        return capture;
    }
    // Intercept persistent particle mappings too, using the existing
    // context-free fixture pattern. One fixed-capacity mapping serves both rings;
    // update writes only one ring at a time and these tests never submit a draw.
    std::vector<ParticlePass::InstanceRecord> m_instances;
    std::vector<ParticlePass::HistoryRecord> m_history;
    static void* GLAPIENTRY MapInstances(GLenum, GLintptr offset, GLsizeiptr bytes, GLbitfield) {
        EXPECT_EQ(offset, 0);
        constexpr auto kInstanceBytes = static_cast<GLsizeiptr>(
            ParticlePass::kMaxInstances * sizeof(ParticlePass::InstanceRecord));
        constexpr auto kHistoryBytes = static_cast<GLsizeiptr>(ParticlePass::kMaxInstances *
                                                               sizeof(ParticlePass::HistoryRecord));
        if (offset == 0 && bytes == kInstanceBytes) {
            Active()->m_instances.resize(ParticlePass::kMaxInstances);
            return Active()->m_instances.data();
        }
        if (offset == 0 && bytes == kHistoryBytes) {
            Active()->m_history.resize(ParticlePass::kMaxInstances);
            return Active()->m_history.data();
        }
        ADD_FAILURE() << "unexpected particle mapping size: " << bytes;
        return nullptr;
    }
    static void GLAPIENTRY Gen(GLsizei count, GLuint* names) {
        for (GLsizei index = 0; index < count; ++index)
            names[index] = Active()->fail_generation ? 0u : static_cast<GLuint>(index + 1);
    }
    static void GLAPIENTRY BindArray(GLuint) {}
    // At most 64 named buffers per capture, including repeated loads and particle
    // rings. Unique names let in-place writes address the selected page too.
    std::array<std::size_t, 64> m_page_bases{};
    GLuint m_bound_buffer = 0;
    GLuint m_next_buffer = 1;
    static void GLAPIENTRY GenBuffers(GLsizei count, GLuint* names) {
        for (GLsizei index = 0; index < count; ++index) {
            ASSERT_LT(Active()->m_next_buffer, Active()->m_page_bases.size());
            names[index] = Active()->fail_generation ? 0u : Active()->m_next_buffer++;
        }
    }
    static void GLAPIENTRY BindBuffer(GLenum, GLuint name) {
        Active()->m_bound_buffer = name;
        if (name != 0 && name < Active()->m_page_bases.size()) {
            Active()->current_page_base = Active()->m_page_bases[name];
        }
    }
    static void GLAPIENTRY Attribute(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) {}
    static void GLAPIENTRY Enable(GLuint) {}
    static GLboolean GLAPIENTRY IsObject(GLuint) {
        return GL_FALSE;
    }
    static void GLAPIENTRY Data(GLenum, GLsizeiptr bytes, const void* source, GLenum) {
        ++Active()->allocations;
        EXPECT_EQ(source, nullptr);
        ASSERT_GE(bytes, 0);
        ASSERT_LE(bytes, static_cast<GLsizeiptr>(64 * 1024));
        Active()->m_allocated = Active()->fail_storage ? 0 : static_cast<GLint>(bytes);
        if (Active()->fail_storage)
            return;
        Active()->current_page_base = Active()->received.size();
        ASSERT_LT(Active()->m_bound_buffer, Active()->m_page_bases.size());
        Active()->m_page_bases[Active()->m_bound_buffer] = Active()->current_page_base;
        const auto count = static_cast<std::size_t>(bytes) / sizeof(float);
        ASSERT_LE(Active()->received.size(), 1000u * 72u - count);
        Active()->received.resize(Active()->received.size() + count);
    }
    GLint m_allocated = 0;
    static void GLAPIENTRY Size(GLenum target, GLenum parameter, GLint* value) {
        EXPECT_EQ(target, GL_ARRAY_BUFFER);
        EXPECT_EQ(parameter, GL_BUFFER_SIZE);
        *value = Active()->m_allocated;
    }
    static void GLAPIENTRY SubData(GLenum, GLintptr offset, GLsizeiptr bytes, const void* source) {
        ASSERT_GE(offset, 0);
        ASSERT_GE(bytes, 0);
        const auto first =
            Active()->current_page_base + static_cast<std::size_t>(offset) / sizeof(float);
        const auto count = static_cast<std::size_t>(bytes) / sizeof(float);
        ASSERT_LE(first, Active()->received.size());
        ASSERT_LE(count, Active()->received.size() - first);
        Active()->writes.push_back(static_cast<std::size_t>(bytes));
        std::copy_n(static_cast<const float*>(source), count, Active()->received.data() + first);
    }
    static void GLAPIENTRY DeleteBuffer(GLsizei count, const GLuint*) {
        Active()->deleted_buffers += static_cast<unsigned>(count);
    }
    static void GLAPIENTRY DeleteArray(GLsizei count, const GLuint*) {
        Active()->deleted_arrays += static_cast<unsigned>(count);
    }
    ReplaceEntryPoint<PFNGLGENVERTEXARRAYSPROC> m_gen_arrays{glad_glGenVertexArrays, Gen};
    ReplaceEntryPoint<PFNGLGENBUFFERSPROC> m_gen_buffers{glad_glGenBuffers, GenBuffers};
    ReplaceEntryPoint<PFNGLBINDVERTEXARRAYPROC> m_bind_array{glad_glBindVertexArray, BindArray};
    ReplaceEntryPoint<PFNGLBINDBUFFERPROC> m_bind_buffer{glad_glBindBuffer, BindBuffer};
    ReplaceEntryPoint<PFNGLGETBUFFERPARAMETERIVPROC> m_size{glad_glGetBufferParameteriv, Size};
    ReplaceEntryPoint<PFNGLBUFFERDATAPROC> m_data{glad_glBufferData, Data};
    ReplaceEntryPoint<PFNGLBUFFERSUBDATAPROC> m_sub_data{glad_glBufferSubData, SubData};
    ReplaceEntryPoint<PFNGLVERTEXATTRIBPOINTERPROC> m_attribute{glad_glVertexAttribPointer,
                                                                Attribute};
    ReplaceEntryPoint<PFNGLENABLEVERTEXATTRIBARRAYPROC> m_enable{glad_glEnableVertexAttribArray,
                                                                 Enable};
    ReplaceEntryPoint<PFNGLISBUFFERPROC> m_is_buffer{glad_glIsBuffer, IsObject};
    ReplaceEntryPoint<PFNGLISVERTEXARRAYPROC> m_is_array{glad_glIsVertexArray, IsObject};
    ReplaceEntryPoint<PFNGLDELETEBUFFERSPROC> m_delete_buffers{glad_glDeleteBuffers, DeleteBuffer};
    ReplaceEntryPoint<PFNGLDELETEVERTEXARRAYSPROC> m_delete_arrays{glad_glDeleteVertexArrays,
                                                                   DeleteArray};
    ReplaceEntryPoint<PFNGLBUFFERSTORAGEPROC> m_storage{glad_glBufferStorage, IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLMAPBUFFERRANGEPROC> m_mapping{glad_glMapBufferRange, MapInstances};
    ReplaceEntryPoint<PFNGLUNMAPBUFFERPROC> m_unmap{glad_glUnmapBuffer, IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLVERTEXBINDINGDIVISORPROC> m_divisor{glad_glVertexBindingDivisor,
                                                               IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLVERTEXATTRIBFORMATPROC> m_format{glad_glVertexAttribFormat,
                                                            IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLVERTEXATTRIBIFORMATPROC> m_integer_format{glad_glVertexAttribIFormat,
                                                                     IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLVERTEXATTRIBBINDINGPROC> m_binding{glad_glVertexAttribBinding,
                                                              IgnoreParticleCall};
    ReplaceEntryPoint<PFNGLBINDVERTEXBUFFERPROC> m_vertex_buffer{glad_glBindVertexBuffer,
                                                                 IgnoreParticleCall};
};

WaterfallPass::PreparedGeometry Geometry(std::size_t sites) {
    // Fixture bound: at most 1000 sites / 288 KiB, checked before multiplication.
    if (sites > 1000)
        throw std::length_error("Waterfall adoption fixture exceeds 1000 sites");
    WaterfallPass::PreparedGeometry geometry;
    geometry.sites.resize(sites);
    geometry.vertices.resize(sites * 72);
    for (std::size_t index = 0; index < geometry.vertices.size(); ++index)
        geometry.vertices[index] = static_cast<float>(index);
    return geometry;
}

TEST(WaterfallAdoption, FailedPageStorageDoesNotPublishOrAdvanceAndCanRetry) {
    UploadCapture capture;
    WaterfallPass pass;
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    auto geometry = Geometry(228);
    const auto original = geometry.vertices;
    pass.begin_adoption(std::move(geometry));
    ASSERT_FALSE(pass.adopt_next(&particles, root));
    capture.fail_storage = true;
    EXPECT_THROW(pass.adopt_next(&particles, root), std::runtime_error);
    particles.rebuild_emitter_descriptors(777, 0);
    EXPECT_EQ(particles.emitter_descriptors().size(), 1u);
    EXPECT_EQ(capture.writes.size(), 1u);
    EXPECT_EQ(capture.deleted_buffers, 1u);
    EXPECT_EQ(capture.deleted_arrays, 1u);
    capture.fail_storage = false;
    for (unsigned site = 1; site < 32; ++site)
        EXPECT_EQ(pass.adopt_next(&particles, root), site == 31);
    particles.rebuild_emitter_descriptors(777, 1);
    EXPECT_EQ(particles.emitter_descriptors().size(), 32u);
    EXPECT_EQ(capture.writes, (std::vector<std::size_t>{227 * 288, 288}));
    EXPECT_EQ(capture.received, original);
    pass.destroy_geometry();
    EXPECT_EQ(capture.deleted_buffers, 3u);
    EXPECT_EQ(capture.deleted_arrays, 3u);
}

TEST(WaterfallAdoption, DryUphillCellCannotFeedASheet) {
    const auto params = Luminumbra::Test::SyntheticTerrainParams();
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    const auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    Luminumbra::Rendering::WaterfallSite site;
    site.crest = {0.0f, world.GetTerrainHeightAt(0, 0), 0.0f};
    // The centre of the first cell is uphill of the surveyed lip.
    std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), site.crest.y + 0.4f);
    std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 0);
    EXPECT_FLOAT_EQ(Luminumbra::Rendering::LiveWaterFactorAt(world, site), 0.0f);
    chunk->water_depth_mm.front() = 125;
    EXPECT_FLOAT_EQ(Luminumbra::Rendering::LiveWaterFactorAt(world, site), 0.5f);
}

TEST(WaterfallAdoption, LandingAndPoolTrackGridArrivalMovementAndRemoval) {
    UploadCapture capture;
    WaterfallPass pass;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    auto geometry = Geometry(1);
    auto& site = geometry.sites.front();
    const float bed = world.GetTerrainHeightAt(0.5f, 0.5f);
    site.crest = {-3.5f, bed + 8.0f, 0.5f};
    site.foot = {0.5f, bed + 2.0f, 0.5f};
    site.terrain_anchors_known = 1;
    const auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    pass.begin_adoption(std::move(geometry));
    ASSERT_TRUE(pass.adopt_next(nullptr, {}));
    const auto check = [&](float y) {
        pass.update_liveness(world, nullptr);
        EXPECT_FLOAT_EQ(pass.sheet_uniforms(0).foot_y, y);
        EXPECT_FLOAT_EQ(pass.waterfall_sites()[0].foot.y, bed + 2.0f);
        for (const auto vertex : {1u, 2u, 4u})
            EXPECT_FLOAT_EQ(capture.received.at(vertex * 6 + 1), y);
        for (std::size_t vertex = 6; vertex < 12; ++vertex)
            EXPECT_FLOAT_EQ(capture.received.at(vertex * 6 + 1), y + 0.10f);
    };
    for (const int depth : {500, 1500, 0}) {
        const float y = bed + static_cast<float>(depth) * 0.001f;
        std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), depth);
        std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), y);
        check(y);
    }
    chunk->has_water_sim.store(false);
    check(bed);
    pass.destroy_geometry();
}

TEST(WaterfallAdoption, UploadIsBoundedAndRetainsEveryVertexInOrder) {
    UploadCapture capture;
    WaterfallPass pass;
    auto geometry = Geometry(1000);
    const auto expected = geometry.vertices;
    pass.begin_adoption(std::move(geometry));
    EXPECT_EQ(capture.allocations, 0u); // Adoption is deferred until the loading stage advances.
    bool complete = false;
    for (unsigned frame = 0; frame < 5; ++frame) {
        complete = pass.adopt_next(nullptr, {});
        ASSERT_EQ(capture.writes.size(), frame + 1u);
        EXPECT_EQ(capture.allocations, frame + 1u);
        EXPECT_LE(capture.writes.back(), 64u * 1024u);
        EXPECT_EQ(complete, frame == 4);
    }
    EXPECT_TRUE(complete);
    EXPECT_EQ(capture.received, expected);
    EXPECT_EQ(capture.allocations, 5u);
    EXPECT_TRUE(pass.adopt_next(nullptr, {}));
    EXPECT_EQ(capture.writes.size(), 5u);
    pass.destroy_geometry();
    EXPECT_EQ(capture.deleted_buffers, 5u);
    EXPECT_EQ(capture.deleted_arrays, 5u);
}

void ExpectSheetUniformsMatchUpload(const WaterfallPass& pass,
                                    std::size_t index,
                                    float top_y,
                                    float foot_y) {
    const auto uniforms = pass.sheet_uniforms(index);
    EXPECT_FLOAT_EQ(uniforms.crest_y, top_y);
    EXPECT_FLOAT_EQ(uniforms.crest_y, pass.sheet_diagnostic(index).top_y);
    EXPECT_NE(uniforms.crest_y, pass.waterfall_sites()[index].crest.y);
    EXPECT_FLOAT_EQ(uniforms.foot_y, foot_y);
    EXPECT_FLOAT_EQ(uniforms.live_factor, pass.sheet_diagnostic(index).live_factor);
}

void ExpectMissingSheetUniforms(const WaterfallPass& pass, std::size_t index) {
    EXPECT_FLOAT_EQ(pass.sheet_uniforms(index).crest_y, 0.0f);
    EXPECT_FLOAT_EQ(pass.sheet_uniforms(index).foot_y, 0.0f);
    EXPECT_FLOAT_EQ(pass.sheet_uniforms(index).live_factor, 0.0f);
}

void ExpectAdoptedSheetUniforms(const WaterfallPass& pass, const std::vector<float>& vertices) {
    const auto count = pass.waterfall_sites().size();
    ASSERT_EQ(vertices.size(), count * 72);
    for (std::size_t index = 0; index < count; ++index) {
        ExpectSheetUniformsMatchUpload(
            pass, index, vertices[index * 72 + 1], vertices[index * 72 + 7]);
        EXPECT_FLOAT_EQ(pass.sheet_uniforms(index).live_factor, 0.0f);
    }
    ExpectMissingSheetUniforms(pass, count);
    ExpectMissingSheetUniforms(pass, std::numeric_limits<std::size_t>::max());
}

TEST(WaterfallAdoption, HeightUpdatesBoundVisitsPreservePagesAndFollowGridTransitions) {
    UploadCapture capture;
    WaterfallPass pass;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.height_offset = 200.0f;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.rivers_enabled = true;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    constexpr std::size_t kSiteCount = 230; // Cross the 227-site page boundary.
    constexpr std::size_t kUpdateFrames = (kSiteCount + 15) / 16;
    const float bed = world.GetTerrainHeightAt(0.5f, 0.5f);
    auto geometry = Geometry(kSiteCount);
    for (auto& site : geometry.sites) {
        site.crest = {0.5f, bed + 3.82f, 0.5f};
        site.foot = site.crest;
    }
    auto expected = geometry.vertices;
    pass.begin_adoption(std::move(geometry));
    // Adoption already owns the uploaded top, even before a liveness update.
    ExpectAdoptedSheetUniforms(pass, expected);
    pass.update_liveness(world, nullptr); // Partial adoption must not touch GL storage.
    EXPECT_TRUE(capture.writes.empty());
    EXPECT_FALSE(pass.adopt_next(nullptr, {}));
    ASSERT_TRUE(pass.adopt_next(nullptr, {}));
    ASSERT_EQ(capture.allocations, 2u);
    const auto expect_updates = [&](float target) {
        const auto writes_before = capture.writes.size();
        for (std::size_t frame = 0; frame < kUpdateFrames; ++frame) {
            const auto previous = capture.writes.size();
            pass.update_liveness(world, nullptr);
            EXPECT_LE(capture.writes.size() - previous, 16u);
        }
        EXPECT_EQ(capture.writes.size() - writes_before, kSiteCount);
        for (std::size_t index = 0; index < kSiteCount; ++index) {
            EXPECT_FLOAT_EQ(pass.sheet_diagnostic(index).top_y, target);
            ExpectSheetUniformsMatchUpload(pass, index, target, target);
            for (std::size_t vertex = 0; vertex < 12; ++vertex) {
                expected[index * 72 + vertex * 6 + 1] = target + (vertex >= 6 ? 0.10f : 0.0f);
            }
        }
        EXPECT_EQ(capture.received, expected); // Includes every foot, pool and normal component.
        EXPECT_EQ(capture.allocations, 2u);    // In-place writes never allocate GL storage.
    };
    ASSERT_NO_FATAL_FAILURE(expect_updates(bed));
    const auto expect_quiet = [&] {
        const auto previous = capture.writes.size();
        for (std::size_t frame = 0; frame < kUpdateFrames; ++frame) {
            pass.update_liveness(world, nullptr);
        }
        EXPECT_EQ(capture.writes.size(), previous);
    };
    ASSERT_NO_FATAL_FAILURE(expect_quiet());
    Luminumbra::Systems::WaterSystem water(nullptr, &world);
    const auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0, 0, 0));
    water.InitializeGeneratedWater(*chunk);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    ASSERT_TRUE(world.debug_water_grid_at(0.5f, 0.5f));
    std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed + 0.04f);
    ASSERT_NO_FATAL_FAILURE(expect_updates(bed + 0.04f)); // Grid flip updates even below 5 cm.
    ASSERT_NO_FATAL_FAILURE(expect_quiet());
    std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed + 0.08f);
    ASSERT_NO_FATAL_FAILURE(expect_quiet()); // Compare against the last uploaded surface.
    std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed + 0.101f);
    ASSERT_NO_FATAL_FAILURE(expect_updates(bed + 0.101f));
    std::fill(chunk->water_level_data.begin(), chunk->water_level_data.end(), bed - 1.0f);
    ASSERT_NO_FATAL_FAILURE(expect_updates(bed)); // Live surfaces below the bed clamp to it.
    chunk->has_water_sim.store(false);
    // Losing a grid at the same height needs no new upload.
    ASSERT_NO_FATAL_FAILURE(expect_quiet());
    pass.destroy_geometry();
    EXPECT_FLOAT_EQ(pass.sheet_diagnostic(0).top_y, 0.0f);
    for (const auto index : {std::size_t{0}, kSiteCount, std::numeric_limits<std::size_t>::max()}) {
        ExpectMissingSheetUniforms(pass, index);
    }
    pass.update_liveness(world, nullptr);
    EXPECT_TRUE(pass.adopt_next(nullptr, {}));
    auto supported_geometry = Geometry(1);
    supported_geometry.sites[0].crest = {0.5f, bed + 3.82f, 0.5f};
    supported_geometry.sites[0].foot = supported_geometry.sites[0].crest;
    for (std::size_t vertex = 0; vertex < 12; ++vertex) {
        supported_geometry.vertices[vertex * 6 + 1] = bed + (vertex >= 6 ? 0.10f : 0.0f);
    }
    pass.begin_adoption(std::move(supported_geometry));
    ASSERT_TRUE(pass.adopt_next(nullptr, {}));
    const auto writes_after_adoption = capture.writes.size();
    pass.update_liveness(world, nullptr);
    pass.update_liveness(world, nullptr);
    EXPECT_EQ(capture.writes.size(), writes_after_adoption);
    EXPECT_FLOAT_EQ(pass.sheet_diagnostic(0).top_y, bed);
    pass.destroy_geometry();
}

TEST(WaterfallAdoption, CancelDuringUploadReleasesObjectsAndCanRestart) {
    UploadCapture capture;
    WaterfallPass pass;
    pass.begin_adoption(Geometry(1000));
    EXPECT_FALSE(pass.adopt_next(nullptr, {}));
    pass.destroy_geometry();
    EXPECT_EQ(capture.deleted_buffers, 1u);
    EXPECT_EQ(capture.deleted_arrays, 1u);
    EXPECT_TRUE(pass.adopt_next(nullptr, {}));
    EXPECT_EQ(capture.writes.size(), 1u);
    capture.received.clear();
    pass.begin_adoption(Geometry(1));
    EXPECT_TRUE(pass.adopt_next(nullptr, {}));
    EXPECT_EQ(capture.allocations, 2u);
    pass.destroy_geometry();
    pass.destroy_geometry();
    EXPECT_EQ(capture.deleted_buffers, 2u);
    EXPECT_EQ(capture.deleted_arrays, 2u);
}

TEST(WaterfallAdoption, AddsOneSprayPerFrameInSiteOrderWithExistingCap) {
    UploadCapture capture;
    WaterfallPass pass;
    ParticlePass particles;
    auto geometry = Geometry(40);
    for (std::size_t index = 0; index < geometry.sites.size(); ++index)
        geometry.sites[index].foot.x = static_cast<float>(index);
    pass.begin_adoption(std::move(geometry));
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    for (std::size_t frame = 0; frame < 32; ++frame) {
        EXPECT_EQ(pass.adopt_next(&particles, root), frame == 31);
        particles.rebuild_emitter_descriptors(123, 0);
        ASSERT_EQ(particles.emitter_descriptors().size(), frame + 1);
        EXPECT_EQ(particles.emitter_descriptors().back().origin_region[0],
                  static_cast<int>(frame * 1000));
    }
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    particles.clear_emitters();
    EXPECT_FALSE(particles.has_emitters());
    pass.destroy_geometry();
}

TEST(WaterfallAdoption, InvalidPayloadIsRefusedBeforeGlAllocation) {
    UploadCapture capture;
    WaterfallPass pass;
    auto geometry = Geometry(1);
    geometry.vertices.pop_back();
    EXPECT_THROW(pass.begin_adoption(std::move(geometry)), std::length_error);
    EXPECT_EQ(capture.allocations, 0u);
    EXPECT_TRUE(pass.adopt_next(nullptr, {}));
}

TEST(WaterfallAdoption, SameSeedAndEpochWithDifferentPresetResurveysSites) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    // Dependency-free, single-octave terrain and a narrow river band keep
    // the fixed survey inexpensive.
    auto preset = nlohmann::json::parse(R"({
        "schema_rev": 6,
        "generation_params": {
            "terrain": {
                "base_frequency": 0.04, "base_amplitude": 70.0, "octaves": 1,
                "persistence": 0.5, "lacunarity": 2.0, "height_offset": 20.0
            },
            "features": {
                "caves_enabled": false, "cave_frequency": 0.02,
                "rivers_enabled": true, "river_pv_min": -0.5, "river_pv_max": -0.49,
                "river_max_carve": 1.0
            }
        }
    })");
    const auto wet = Luminumbra::world::LoadTerrainPresetFromJson(preset, root / "data");
    ASSERT_TRUE(wet.ok);
    preset["generation_params"]["features"]["rivers_enabled"] = false;
    const auto dry = Luminumbra::world::LoadTerrainPresetFromJson(preset, root / "data");
    ASSERT_TRUE(dry.ok);
    ASSERT_NE(wet.preset_content_hash, dry.preset_content_hash);
    const Luminumbra::Systems::SHIELD_WorldSystem wet_world(nullptr, nullptr, wet.params, 424242);
    const Luminumbra::Systems::SHIELD_WorldSystem dry_world(nullptr, nullptr, dry.params, 424242);
    ASSERT_EQ(wet_world.get_seed(), dry_world.get_seed());
    ASSERT_EQ(wet_world.water_epoch(), dry_world.water_epoch());

    WaterfallPass pass;
    auto wet_geometry = pass.build_geometry(wet_world);
    ASSERT_FALSE(wet_geometry.sites.empty());
    using namespace Luminumbra::Rendering;
    WaterfallDetectParams defaults;
    auto strict = defaults;
    strict.min_crest_water_depth = 0.25f; // Explicit full-depth probe; admission defaults to 5 cm.
    auto submillimetre_change = defaults;
    submillimetre_change.min_crest_water_depth += 0.0001f;
    const auto default_key = MakeWaterfallDetectKey(wet_world, defaults);
    EXPECT_EQ(default_key.min_crest_water_depth_bits, std::bit_cast<std::uint32_t>(0.05f));
    EXPECT_FALSE(default_key == MakeWaterfallDetectKey(wet_world, submillimetre_change));
    EXPECT_FALSE(default_key == MakeWaterfallDetectKey(wet_world, strict));
    WaterfallSiteCache cache;
    const auto default_hash = HashWaterfallSites(cache.sites_for(wet_world, defaults));
    EXPECT_EQ(default_hash, HashWaterfallSites(wet_geometry.sites));
    EXPECT_EQ(default_hash, HashWaterfallSites(DetectWaterfalls(wet_world, defaults)));
    EXPECT_EQ(default_hash, HashWaterfallSites(cache.sites_for(wet_world, defaults)));
    strict.min_crest_water_depth = 10000.0f;
    EXPECT_TRUE(cache.sites_for(wet_world, strict).empty());
    EXPECT_EQ(cache.cached_world_count(), 2u);
    ASSERT_EQ(pass.waterfall_cache().cached_world_count(), 1u);
    const auto* wet_sites = &pass.waterfall_sites(wet_world);
    pass.begin_adoption(std::move(wet_geometry));
    EXPECT_EQ(pass.waterfall_cache().cached_world_count(), 1u);
    EXPECT_EQ(&pass.waterfall_sites(wet_world), wet_sites);
    auto dry_geometry = pass.build_geometry(dry_world);
    EXPECT_TRUE(dry_geometry.sites.empty());
    EXPECT_TRUE(dry_geometry.vertices.empty());
    ASSERT_EQ(pass.waterfall_cache().cached_world_count(), 1u);
    pass.begin_adoption(std::move(dry_geometry));
    EXPECT_EQ(pass.waterfall_cache().cached_world_count(), 1u);
    EXPECT_TRUE(pass.waterfall_sites(dry_world).empty());
    pass.destroy_geometry();
    EXPECT_EQ(pass.waterfall_cache().cached_world_count(), 0u);
}

TEST(WaterfallAdoption, RepeatedLoadCyclesReplaceSprayAndKeepOtherEmitters) {
    UploadCapture capture;
    WaterfallPass pass;
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto particle_root = root / "data/common/particles";
    const auto sparkle = particles.add_emitter(particle_root / "fixture_sparkle.json",
                                               glm::vec3(-50.0f, 0.0f, 0.0f));
    ASSERT_NE(sparkle, ParticlePass::kInvalidEmitter);
    for (unsigned cycle = 0; cycle < 6; ++cycle) {
        auto geometry = Geometry(40);
        for (auto& site : geometry.sites)
            site.foot.x = static_cast<float>(100 + cycle);
        pass.begin_adoption(std::move(geometry));
        for (unsigned frame = 0; frame < 32; ++frame) {
            EXPECT_EQ(pass.adopt_next(&particles, root), frame == 31);
            // Interleave weather and a splash template with spray so replacement
            // also exercises the cached indices of surviving emitters.
            if (cycle == 0 && frame == 0) {
                particles.set_precipitation(particle_root, glm::vec3(0.0f), 1.0f, 1.0f);
                ASSERT_NE(particles.add_splash_emitter(particle_root / "precip_splash.json"),
                          ParticlePass::kInvalidEmitter);
            }
            particles.rebuild_emitter_descriptors(123, 0);
            ASSERT_EQ(particles.emitter_descriptors().size(), frame + 5u);
            EXPECT_EQ(particles.emitter_descriptors().back().origin_region[0],
                      frame == 0 && cycle == 0 ? 0 : static_cast<int>((100 + cycle) * 1000));
        }
        particles.set_precipitation(particle_root, glm::vec3(0.0f), 1.0f, 1.0f);
        EXPECT_TRUE(pass.adopt_next(&particles, root));
        particles.rebuild_emitter_descriptors(123, 0);
        ASSERT_EQ(particles.emitter_descriptors().size(), 36u);
        EXPECT_EQ(particles.emitter_descriptors().front().id, sparkle);
        EXPECT_EQ(particles.emitter_descriptors().front().origin_region[0], -50000);
    }
    pass.begin_adoption(Geometry(0));
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptors().size(), 4u);
    pass.destroy_geometry();
}

// Exercise adoption with live CPU particles and bounded intercepted GL
// storage. No hidden window/context is needed by the existing CI executable.
class WaterfallLiveAdoption : public testing::TestWithParam<unsigned> {
protected:
    void SetUp() override {
        particles.init_buffers();
    }
    void TearDown() override {
        waterfall.destroy_geometry();
        particles.destroy_buffers();
    }

    void ExpectSurvivors(const std::vector<ParticlePass::LiveParticleState>& expected) const {
        const auto actual = particles.live_particle_states();
        ASSERT_EQ(actual.size(), expected.size());
        EXPECT_EQ(particles.live_particle_count(), expected.size());
        for (std::size_t index = 0; index < expected.size(); ++index) {
            SCOPED_TRACE(index);
            EXPECT_EQ(actual[index].pos, expected[index].pos);
            EXPECT_EQ(actual[index].vel, expected[index].vel);
            EXPECT_EQ(actual[index].age, expected[index].age);
            EXPECT_EQ(actual[index].lifetime, expected[index].lifetime);
            EXPECT_EQ(actual[index].emitter_index, expected[index].emitter_index);
        }
    }

    void ReplaceLiveSpray(std::size_t replacement_sites) {
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
        const auto particle_root = root / "data/common/particles";
        std::array<uint32_t, 2> mist_ids{};
        // First, middle and last removal, including consecutive mist emitters.
        // Fixture bound: exactly seven emitters and two short spawn steps.
        for (unsigned group = 0; group < 3; ++group) {
            if (group == GetParam()) {
                mist_ids[0] = particles.add_waterfall_spray(
                    particle_root / "waterfall_spray.json", glm::vec3(20.0f), 8.0f, 4.0f);
                ASSERT_NE(mist_ids[0], ParticlePass::kInvalidEmitter);
            }
            if (group == 1) {
                ASSERT_NE(particles.add_splash_emitter(particle_root / "precip_splash.json"),
                          ParticlePass::kInvalidEmitter);
                particles.set_precipitation(
                    particle_root, glm::vec3(0.0f, -100.0f, 0.0f), 1.0f, 1.0f);
            } else {
                ASSERT_NE(particles.add_emitter(particle_root / "fixture_sparkle.json",
                                                glm::vec3(-50.0f)),
                          ParticlePass::kInvalidEmitter);
            }
        }
        mist_ids[1] = particles.add_waterfall_spray(
            particle_root / "waterfall_spray.json", glm::vec3(40.0f), 8.0f, 4.0f);
        ASSERT_NE(mist_ids[1], ParticlePass::kInvalidEmitter);
        particles.rebuild_emitter_descriptors(123, 0);
        const auto descriptors = particles.emitter_descriptors();
        ASSERT_EQ(descriptors.size(), 7u);
        particles.update(0.125f); // Low rain impacts create live splashes.
        particles.set_precipitation(particle_root, glm::vec3(0.0f, 100.0f, 0.0f), 1.0f, 1.0f);
        particles.update(0.125f); // High rain leaves live drops as well.
        particles.update(0.0f);   // Include newly spawned bursts in instance/count diagnostics.
        const auto before = particles.live_particle_states();
        ASSERT_EQ(particles.live_particle_count(), before.size());
        ASSERT_EQ(particles.frame_instance_count(), before.size());

        std::array<uint32_t, 7> remap{};
        std::vector<ParticlePass::EmitterDescriptor> retained;
        for (std::size_t index = 0; index < descriptors.size(); ++index) {
            const auto& descriptor = descriptors[index];
            if (descriptor.id == mist_ids[0] || descriptor.id == mist_ids[1]) {
                remap[index] = ParticlePass::kInvalidEmitter;
            } else {
                remap[index] = static_cast<uint32_t>(retained.size());
                retained.push_back(descriptor);
            }
        }
        ASSERT_EQ(retained.size(), 5u);
        std::array<std::size_t, 7> owned{};
        std::vector<ParticlePass::LiveParticleState> survivors;
        for (auto particle : before) {
            ASSERT_LT(particle.emitter_index, remap.size());
            ++owned[particle.emitter_index];
            const auto mapped = remap[particle.emitter_index];
            if (mapped != ParticlePass::kInvalidEmitter) {
                particle.emitter_index = mapped;
                survivors.push_back(particle);
            }
        }
        for (const auto count : owned) {
            ASSERT_GT(count, 0u); // Both mist, sparkle, weather and splash emitters are live.
        }
        ASSERT_LT(survivors.size(), before.size());

        waterfall.begin_adoption(Geometry(replacement_sites));
        ASSERT_TRUE(waterfall.adopt_next(&particles, root));
        EXPECT_EQ(particles.frame_instance_count(), 0u); // Old mist cannot still be drawn.
        ASSERT_NO_FATAL_FAILURE(ExpectSurvivors(survivors));
        ASSERT_TRUE(waterfall.adopt_next(&particles, root));
        ASSERT_NO_FATAL_FAILURE(ExpectSurvivors(survivors));
        particles.rebuild_emitter_descriptors(123, 0);
        ASSERT_EQ(particles.emitter_descriptors().size(), retained.size() + replacement_sites);
        for (std::size_t index = 0; index < retained.size(); ++index) {
            EXPECT_EQ(particles.emitter_descriptors()[index].id, retained[index].id);
        }

        // Cached weather handles must still control the compacted rain/snow.
        particles.set_precipitation(particle_root, glm::vec3(9.0f, 100.0f, 9.0f), 0.0f, 0.0f);
        particles.rebuild_emitter_descriptors(123, 0);
        particles.update(0.03125f);
        const auto disabled_weather = particles.live_particle_states();
        for (std::size_t index = 0; index < descriptors.size(); ++index) {
            if (descriptors[index].type == 1u || descriptors[index].type == 2u) {
                const auto mapped = remap[index];
                ASSERT_LT(mapped, particles.emitter_descriptors().size());
                EXPECT_EQ(particles.emitter_descriptors()[mapped].origin_region[0], 9000);
                EXPECT_EQ(static_cast<std::size_t>(
                              std::count_if(disabled_weather.begin(),
                                            disabled_weather.end(),
                                            [mapped](const auto& particle) {
                                                return particle.emitter_index == mapped;
                                            })),
                          owned[index]); // Existing drops survive; disabled weather adds none.
            }
        }

        // New impacts must address the surviving template after index compaction.
        particles.set_precipitation(particle_root, glm::vec3(0.0f, -100.0f, 0.0f), 1.0f, 0.0f);
        particles.update(0.03125f);
        particles.update(0.0f);
        const auto after_impact = particles.live_particle_states();
        EXPECT_EQ(particles.live_particle_count(), after_impact.size());
        EXPECT_EQ(particles.frame_instance_count(), after_impact.size());
        const auto splash = std::find_if(retained.begin(), retained.end(), [](const auto& emitter) {
            return emitter.spawn_rate_milli == 0u;
        });
        ASSERT_NE(splash, retained.end());
        const auto splash_index = static_cast<uint32_t>(splash - retained.begin());
        EXPECT_GT(std::count_if(after_impact.begin(),
                                after_impact.end(),
                                [splash_index](const auto& particle) {
                                    return particle.emitter_index == splash_index &&
                                           particle.age == 0.0f && particle.lifetime == 0.28f &&
                                           particle.pos.y == 0.02f;
                                }),
                  0);
        for (const auto& particle : after_impact) {
            EXPECT_LT(particle.emitter_index, particles.emitter_descriptors().size());
        }
    }

private:
    UploadCapture capture;
    ParticlePass particles;
    WaterfallPass waterfall;
};

TEST_P(WaterfallLiveAdoption, ReplacementKeepsLiveParticlesAndSpawnsSplashesAfterCompaction) {
    ReplaceLiveSpray(1);
}

TEST_P(WaterfallLiveAdoption, EmptyReplacementKeepsLiveParticlesAndSpawnsSplashesAfterCompaction) {
    ReplaceLiveSpray(0);
}

INSTANTIATE_TEST_SUITE_P(EmitterOrders, WaterfallLiveAdoption, testing::Values(0u, 1u, 2u));

TEST(WaterfallAdoption, CancellationBeforeAdoptionPreservesOldSpray) {
    UploadCapture capture;
    WaterfallPass pass;
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    pass.begin_adoption(Geometry(2));
    EXPECT_FALSE(pass.adopt_next(&particles, root));
    ASSERT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    ASSERT_EQ(particles.emitter_descriptors().size(), 2u);
    const auto old_hash = particles.emitter_descriptor_hash();

    Luminumbra::Systems::TerrainGenParams params;
    params.rivers_enabled = false;
    params.lakes_enabled = false; // This cancellation fixture intentionally prepares no sites.
    const Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 123);
    auto pending = pass.build_geometry(world);
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), old_hash);
    pass.begin_adoption(std::move(pending));
    pass.destroy_geometry();
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), old_hash);
    EXPECT_EQ(particles.emitter_descriptors().size(), 2u);
}

TEST(WaterfallAdoption, RefusedReplacementPreservesOldSprayAndAllowsRetry) {
    UploadCapture capture;
    WaterfallPass pass;
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    pass.begin_adoption(Geometry(2));
    EXPECT_FALSE(pass.adopt_next(&particles, root));
    ASSERT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    ASSERT_EQ(particles.emitter_descriptors().size(), 2u);
    const auto old_hash = particles.emitter_descriptor_hash();

    auto invalid = Geometry(1);
    invalid.vertices.pop_back();
    EXPECT_THROW(pass.begin_adoption(std::move(invalid)), std::length_error);
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), old_hash);

    pass.begin_adoption(Geometry(1));
    capture.fail_generation = true;
    EXPECT_THROW(pass.adopt_next(&particles, root), std::runtime_error);
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), old_hash);
    pass.destroy_geometry();
    capture.fail_generation = false;
    pass.begin_adoption(Geometry(1));
    ASSERT_TRUE(pass.adopt_next(&particles, root));
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptors().size(), 1u);
    pass.destroy_geometry();
}

// At 4K with the default 45 degree view, half a mote's size covers this many pixels.
TEST(AmbientMotes, NeverDrawALargeDiscBeforeTheCamera) {
    ParticlePass particles;
    particles.update_ambient_motes(LUMINUMBRA_SOURCE_ROOT, glm::vec3(0));
    std::ifstream file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                       "data/common/particles/ambient_motes.json");
    const auto mote = nlohmann::json::parse(file);
    const float size = mote.at("size_curve").at(2).get<float>();
    const float alpha = mote.at("color_a_curve").at(2).get<float>();
    for (float metres = 0.5f; metres < 30.0f; metres += 0.5f) {
        const float radius = size / metres * 2.414f * 1080.0f;
        if (radius > 12.0f) {
            EXPECT_LT(alpha * ParticlePass::AmbientMoteFade(metres), 0.15f) << metres;
        }
    }
    EXPECT_FLOAT_EQ(ParticlePass::AmbientMoteFade(2.0f), 0.0f);
    EXPECT_FLOAT_EQ(ParticlePass::AmbientMoteFade(12.0f), 1.0f);
}

TEST(WaterfallAdoption, CancellationRecreatesAmbientMotesWithoutMovingReusedSprayId) {
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    particles.update_ambient_motes(root, glm::vec3(0));
    particles.rebuild_emitter_descriptors(123, 0);
    ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
    const auto ambient_id = particles.emitter_descriptors().front().id;
    particles.clear_emitters();
    particles.clear_emitters(); // Cancellation without any emitters is also safe.
    const auto spray_id = particles.add_waterfall_spray(
        root / "data/common/particles/waterfall_spray.json", glm::vec3(10, 0, 0), 20, 4);
    ASSERT_EQ(spray_id, ambient_id);
    particles.rebuild_emitter_descriptors(123, 1);
    ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
    const auto spray = particles.emitter_descriptors().front();
    particles.update_ambient_motes(root, glm::vec3(100, 0, 0));
    particles.update_ambient_motes(root, glm::vec3(200, 0, 0));
    particles.rebuild_emitter_descriptors(123, 2);
    ASSERT_EQ(particles.emitter_descriptors().size(), 2u);
    EXPECT_EQ(particles.emitter_descriptors().front().id, spray_id);
    for (std::size_t axis = 0; axis < 3; ++axis)
        EXPECT_EQ(particles.emitter_descriptors().front().origin_region[axis],
                  spray.origin_region[axis]);
    EXPECT_EQ(particles.emitter_descriptors().back().origin_region[0], 200000);
    particles.clear_emitters();
    particles.update_ambient_motes(root, glm::vec3(300, 0, 0));
    particles.rebuild_emitter_descriptors(123, 3);
    ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
    EXPECT_EQ(particles.emitter_descriptors().front().origin_region[0], 300000);
}

TEST(WaterfallAdoption, SprayRemovalPreservesAmbientCacheInEitherEmitterOrder) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    for (const bool ambient_first : {false, true}) {
        ParticlePass particles;
        // Empty removal must also leave the uncached ambient state usable.
        particles.clear_waterfall_spray();
        if (ambient_first)
            particles.update_ambient_motes(root, glm::vec3(0));
        ASSERT_NE(
            particles.add_waterfall_spray(
                root / "data/common/particles/waterfall_spray.json", glm::vec3(10, 0, 0), 20, 4),
            ParticlePass::kInvalidEmitter);
        particles.update_ambient_motes(root, glm::vec3(100, 0, 0));
        particles.rebuild_emitter_descriptors(123, 0);
        ASSERT_EQ(particles.emitter_descriptors().size(), 2u);
        const auto ambient_id = particles.emitter_descriptors()[ambient_first ? 0u : 1u].id;
        particles.clear_waterfall_spray();
        particles.clear_waterfall_spray();
        particles.update_ambient_motes(root, glm::vec3(200, 0, 0));
        particles.rebuild_emitter_descriptors(123, 1);
        ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
        EXPECT_EQ(particles.emitter_descriptors().front().id, ambient_id);
        EXPECT_EQ(particles.emitter_descriptors().front().origin_region[0], 200000);
    }
}

TEST(WaterfallAdoption, FailedAmbientCreationCanRetryAfterMissingDataOrFullPass) {
    ParticlePass particles;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    particles.update_ambient_motes(root / "missing", glm::vec3(0));
    EXPECT_FALSE(particles.has_emitters());
    particles.update_ambient_motes(root, glm::vec3(0));
    particles.rebuild_emitter_descriptors(123, 0);
    ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
    particles.clear_emitters();
    for (std::size_t index = 0; index < ParticlePass::kMaxEmitters; ++index)
        ASSERT_NE(particles.add_emitter(root / "data/common/particles/fixture_sparkle.json",
                                        glm::vec3(0)),
                  ParticlePass::kInvalidEmitter);
    particles.update_ambient_motes(root, glm::vec3(100, 0, 0));
    particles.rebuild_emitter_descriptors(123, 1);
    ASSERT_EQ(particles.emitter_descriptors().size(), ParticlePass::kMaxEmitters);
    for (const auto& emitter : particles.emitter_descriptors())
        EXPECT_EQ(emitter.origin_region[0], 0);
    particles.clear_emitters();
    particles.update_ambient_motes(root, glm::vec3(200, 0, 0));
    particles.rebuild_emitter_descriptors(123, 2);
    ASSERT_EQ(particles.emitter_descriptors().size(), 1u);
    EXPECT_EQ(particles.emitter_descriptors().front().origin_region[0], 200000);
}
class WaterfallLiveness : public testing::Test {
protected:
    void SetUp() override {
        particles.init_buffers();
    }
    void TearDown() override {
        particles.destroy_buffers();
    }
    std::size_t Count(uint32_t emitter_index) const {
        const auto states = particles.live_particle_states();
        return static_cast<std::size_t>(
            std::count_if(states.begin(), states.end(), [emitter_index](const auto& particle) {
                return particle.emitter_index == emitter_index;
            }));
    }
    const std::filesystem::path spray = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                        "data/common/particles/waterfall_spray.json";
    UploadCapture capture;
    ParticlePass particles;
};

TEST_F(WaterfallLiveness, SprayFollowsThePoolWithoutMovingAuthoredDescriptors) {
    WaterfallPass pass;
    const auto params = Luminumbra::Test::SyntheticTerrainParams();
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    const float bed = world.GetTerrainHeightAt(0.5f, 0.5f);
    auto geometry = Geometry(1);
    auto& site = geometry.sites[0];
    site.crest = {-3.5f, bed + 12.0f, 0.5f};
    site.foot = {0.5f, bed + 4.0f, 0.5f};
    site.drop_height = 8.0f;
    pass.begin_adoption(std::move(geometry));
    ASSERT_TRUE(pass.adopt_next(&particles, std::filesystem::path(LUMINUMBRA_SOURCE_ROOT)));
    particles.rebuild_emitter_descriptors(123, 0);
    const auto hash = particles.emitter_descriptor_hash();
    // Spray fades with distance, so the camera stands at the pool.
    pass.update_liveness(world, &particles, glm::vec3(0.5f, bed, 4.0f));
    particles.update(0.05f);
    const auto states = particles.live_particle_states();
    ASSERT_FALSE(states.empty());
    for (const auto& state : states) {
        // The authored one-metre plume starts at the pool, with one step of motion.
        EXPECT_NEAR(state.pos.y, bed + 0.5f, 1.0f);
    }
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), hash);
    pass.destroy_geometry();
}

TEST_F(WaterfallLiveness, SprayUsesSiteFactorsAndRetiredParticlesFinishTheirLifetime) {
    ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(0), 8, 4, 1),
              ParticlePass::kInvalidEmitter);
    ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(20), 8, 4, 0),
              ParticlePass::kInvalidEmitter);
    particles.rebuild_emitter_descriptors(123, 0);
    const auto descriptor_hash = particles.emitter_descriptor_hash();
    // 80 particles/s: full and half live spawn ten and five per eighth-second.
    particles.set_waterfall_live_factors(std::array{0.5f, 1.0f});
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 10u);
    EXPECT_EQ(Count(1), 5u);
    particles.set_waterfall_live_factors(std::array{0.0f, 1.0f});
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 20u);
    EXPECT_EQ(Count(1), 5u);
    particles.set_waterfall_live_factors(std::array{0.0f, 0.0f});
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 20u);
    EXPECT_EQ(Count(1), 5u);
    for (const auto& particle : particles.live_particle_states()) {
        EXPECT_GE(particle.age, 0.25f);
        EXPECT_FLOAT_EQ(particle.lifetime, 1.3f);
    }
    particles.update(1.3f);
    EXPECT_TRUE(particles.live_particle_states().empty());
    particles.set_waterfall_live_factors(std::array{0.5f, 1.0f});
    particles.update(0.125f);
    particles.set_waterfall_live_factors(std::array{0.5f, 1.0f});
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 20u);
    EXPECT_EQ(Count(1), 10u); // Scaling does not compound across frames.
    particles.rebuild_emitter_descriptors(123, 0);
    EXPECT_EQ(particles.emitter_descriptor_hash(), descriptor_hash);
}

TEST_F(WaterfallLiveness, MissingInvalidAndUnpreparedSitesAreSilentAndStandaloneSprayIsUnchanged) {
    const std::array factors{0.0f,
                             0.5f,
                             1.0f,
                             2.0f,
                             -1.0f,
                             std::numeric_limits<float>::quiet_NaN(),
                             std::numeric_limits<float>::infinity()};
    const std::array<std::size_t, 7> expected{0, 5, 10, 10, 0, 0, 0};
    for (std::size_t i = 0; i < factors.size(); ++i) {
        SCOPED_TRACE(i);
        particles.clear_emitters();
        ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(0), 8, 4, 0),
                  ParticlePass::kInvalidEmitter);
        ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(20), 8, 4, 9),
                  ParticlePass::kInvalidEmitter);
        ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(40), 8, 4),
                  ParticlePass::kInvalidEmitter);
        particles.update(0.125f);
        EXPECT_EQ(Count(0), 0u);
        EXPECT_EQ(Count(1), 0u);
        EXPECT_EQ(Count(2), 10u);
        particles.set_waterfall_live_factors(std::span(&factors[i], 1));
        particles.update(0.125f);
        EXPECT_EQ(Count(0), expected[i]);
        EXPECT_EQ(Count(1), 0u);
        EXPECT_EQ(Count(2), 20u);
        particles.set_waterfall_live_factors({});
        particles.update(0.125f);
        EXPECT_EQ(Count(0), expected[i]);
        EXPECT_EQ(Count(1), 0u);
        EXPECT_EQ(Count(2), 30u);
    }
}

TEST_F(WaterfallLiveness, SiteBindingSurvivesReplacementCompactionAndFailedEmitterCreation) {
    ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(0), 8, 4, 0),
              ParticlePass::kInvalidEmitter);
    ASSERT_NE(particles.add_splash_emitter(spray.parent_path() / "precip_splash.json"),
              ParticlePass::kInvalidEmitter);
    particles.clear_waterfall_spray(); // Retained template moves from index 1 to 0.
    particles.clear_waterfall_spray();
    ASSERT_EQ(particles.add_waterfall_spray(spray / "missing.json", glm::vec3(0), 8, 4, 0),
              ParticlePass::kInvalidEmitter);
    ASSERT_NE(particles.add_waterfall_spray(spray, glm::vec3(20), 8, 4, 1),
              ParticlePass::kInvalidEmitter);
    particles.set_waterfall_live_factors(std::array{1.0f, 0.5f});
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 0u);
    EXPECT_EQ(Count(1), 5u);
    particles.clear_waterfall_spray();
    particles.set_waterfall_live_factors({});
    particles.update(0.125f);
    EXPECT_TRUE(particles.live_particle_states().empty());
}

TEST_F(WaterfallLiveness, AdoptionPublishesSharedFactorsAndReplacementClearsThem) {
    WaterfallPass pass;
    const Luminumbra::Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Systems::TerrainGenParams{}, 123);
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    auto geometry = Geometry(2);
    geometry.sites[0].crest.x = 10.0f;
    geometry.sites[1].crest.x = 20.0f;
    pass.begin_adoption(std::move(geometry));
    EXPECT_FALSE(pass.adopt_next(&particles, root));
    pass.update_liveness(world, &particles); // Incomplete adoption stays silent.
    EXPECT_EQ(pass.roar_source(glm::vec3(0)).site, nullptr);
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 0u);
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    pass.update_liveness(world, &particles); // Unknown/unstreamed sites retain factor one.
    const auto source = pass.roar_source(glm::vec3(0));
    ASSERT_NE(source.site, nullptr);
    EXPECT_FLOAT_EQ(source.site->crest.x, 10.0f);
    EXPECT_FLOAT_EQ(source.gain(0.8f), 0.8f);
    particles.update(0.125f);
    EXPECT_EQ(Count(0), 5u); // Synthetic zero-drop sites retain the minimum intensity.
    EXPECT_EQ(Count(1), 5u);
    pass.update_liveness(world, nullptr); // Audio/sheets also work without particles.
    pass.begin_adoption(Geometry(0));
    EXPECT_EQ(pass.roar_source(glm::vec3(0)).site, nullptr);
    EXPECT_TRUE(pass.adopt_next(&particles, root));
    pass.update_liveness(world, &particles);
    EXPECT_FALSE(particles.has_emitters());
    EXPECT_TRUE(particles.live_particle_states().empty());
    pass.destroy_geometry();
    EXPECT_EQ(pass.roar_source(glm::vec3(0)).site, nullptr);
}

TEST(WaterfallRoar, SkipsRetiredSitesAndScalesTheNearestLiveGain) {
    std::array<Luminumbra::Rendering::WaterfallSite, 3> sites{};
    sites[0].crest.x = 1.0f; // Drained crest or excavated support: factor zero.
    sites[1].crest.x = 10.0f;
    sites[2].crest.x = 20.0f;
    const auto selected =
        WaterfallPass::SelectRoarSource(sites, std::array{0.0f, 0.25f, 1.0f}, glm::vec3(0));
    EXPECT_EQ(selected.site, &sites[1]);
    EXPECT_FLOAT_EQ(selected.gain(0.8f), 0.2f);
    EXPECT_EQ(
        WaterfallPass::SelectRoarSource(sites, std::array{0.0f, 0.0f, 1.0f}, glm::vec3(0)).site,
        &sites[2]);
    const auto retired =
        WaterfallPass::SelectRoarSource(sites, std::array{0.0f, 0.0f, 0.0f}, glm::vec3(0));
    EXPECT_EQ(retired.site, nullptr);
    EXPECT_FLOAT_EQ(retired.gain(0.8f), 0.0f);
}

TEST(WaterfallRoar, HandlesEmptyPartialInvalidBoundaryAndTiedSites) {
    std::array<Luminumbra::Rendering::WaterfallSite, 2> sites{};
    sites[0].crest.x = 400.0f;
    sites[1].crest.x = 401.0f;
    EXPECT_EQ(WaterfallPass::SelectRoarSource({}, {}, glm::vec3(0)).site, nullptr);
    EXPECT_EQ(WaterfallPass::SelectRoarSource(sites, {}, glm::vec3(0)).site, nullptr);
    EXPECT_EQ(WaterfallPass::SelectRoarSource(sites, std::array{1.0f, 1.0f}, glm::vec3(0)).site,
              nullptr);
    sites[0].crest.x = 10.0f;
    sites[1].crest.x = -10.0f;
    EXPECT_EQ(WaterfallPass::SelectRoarSource(sites, std::array{1.0f, 1.0f}, glm::vec3(0)).site,
              &sites[0]); // Stable site order breaks ties.
    EXPECT_EQ(WaterfallPass::SelectRoarSource(sites, std::array{0.0f}, glm::vec3(0)).site, nullptr);
    for (float invalid :
         {-1.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        EXPECT_EQ(
            WaterfallPass::SelectRoarSource(sites, std::array{invalid, 1.0f}, glm::vec3(0)).site,
            &sites[1]);
    }
    const auto clamped = WaterfallPass::SelectRoarSource(sites, std::array{2.0f}, glm::vec3(0));
    EXPECT_EQ(clamped.site, &sites[0]);
    EXPECT_FLOAT_EQ(clamped.gain(0.8f), 0.8f);
}
} // namespace
