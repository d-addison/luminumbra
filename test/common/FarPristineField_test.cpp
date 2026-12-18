#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/FarPristinePages.h"
#include "luminumbra_common/world/FarVolume.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace {
using Luminumbra::Vec3;
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::Systems::TerrainGenParams;
using Luminumbra::World::FarCaveMode;

TerrainGenParams Caverns() {
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/caverns.json");
    if (!preset.ok)
        throw std::runtime_error("Could not load caverns preset");
    return preset.params;
}

// Lane A #176, 9b04e1a6:test/common/FarVolume_test.cpp:327.
TEST(FarPristineField, FineTiersMatchLiveCaveBitsAndNestedSamples) {
    const auto params = Caverns();
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    for (int z = -4; z <= 4; ++z)
        for (int x = -4; x <= 4; ++x)
            for (int y = 0; y < 8; ++y) {
                const Vec3 p(static_cast<float>(x * 8),
                             static_cast<float>(-y * 8),
                             static_cast<float>(z * 8));
                const float height = world.GetTerrainHeightAt(p.x, p.z);
                // The existing live router is the independent operation-order
                // reference, rather than another invocation of the far sampler.
                const auto expected = std::bit_cast<std::uint32_t>(
                    world.get_density_at_from_precalculated(p, height));
                for (const auto mode : {FarCaveMode::BandLimited, FarCaveMode::BoxFiltered}) {
                    SCOPED_TRACE(::testing::Message() << "position=" << p.x << "," << p.y << ","
                                                      << p.z << " mode=" << static_cast<int>(mode));
                    for (const std::uint32_t spacing : {4u, 8u})
                        EXPECT_EQ(std::bit_cast<std::uint32_t>(
                                      world.SamplePristineFarDensity(p, height, spacing, mode)),
                                  expected)
                            << "spacing=" << spacing;
                }
            }
}

// Lane A #176, 9b04e1a6:test/common/FarVolume_test.cpp:350.
TEST(FarPristineField, CoarseAnalyticOpeningSurvivesNoiseCutoffAndOldSignControlFails) {
    auto params = Caverns();
    params.carve_smoothness = 0.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    const auto feature = world.FindLargestSurfaceBreak(-12288.0f, -4096.0f, 512.0f);
    ASSERT_TRUE(feature.found);
    EXPECT_GT(std::hypot(feature.x, feature.z), 8192.0f);
    const float height = world.GetTerrainHeightAt(feature.x, feature.z);
    const Vec3 inside(feature.x, height - feature.depth * 0.5f, feature.z);
    const float signed_opening = world.AnalyticSurfaceOpeningDensity(inside, height);
    ASSERT_GT(signed_opening, 0.0f);
    // Exercise the historical composition itself, with noise suppressed by its
    // cap branch and smoothing disabled. It fails the intended positive-air sign.
    const float historical =
        world.EvaluateCaveDensity(inside, inside.y - height, 1.0e6f, signed_opening);
    EXPECT_LT(historical, 0.0f);
    const Vec3 below(feature.x, height - feature.depth - feature.radius * 2.0f, feature.z);
    EXPECT_LT(world.AnalyticSurfaceOpeningDensity(below, height), 0.0f);
    for (const std::uint32_t spacing : {32u, 64u}) {
        SCOPED_TRACE(spacing);
        for (const auto mode : {FarCaveMode::BandLimited, FarCaveMode::BoxFiltered})
            EXPECT_GT(world.SamplePristineFarDensity(inside, height, spacing, mode), 0.0f);
        // BandLimited suppresses noise here, isolating solid below the opening.
        // BoxFiltered intentionally retains independent interior noise cavities.
        EXPECT_LT(world.SamplePristineFarDensity(below, height, spacing, FarCaveMode::BandLimited),
                  0.0f);
    }
}

// Lane A #176, 9b04e1a6:test/common/FarVolume_test.cpp:535.
TEST(FarPristineField, PristineSamplerRejectsInvalidInputsAndHonorsDisabledCaves) {
    auto params = Caverns();
    params.caves_enabled = false;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    for (const std::uint32_t spacing : {4u, 8u, 16u, 32u, 64u})
        for (const auto mode : {FarCaveMode::BandLimited, FarCaveMode::BoxFiltered}) {
            SCOPED_TRACE(::testing::Message()
                         << "spacing=" << spacing << " mode=" << static_cast<int>(mode));
            // Analytic terrain subtraction, independent of the cave sampler.
            EXPECT_EQ(
                world.SamplePristineFarDensity(Vec3(-32.0f, -50.0f, -64.0f), 10.0f, spacing, mode),
                -60.0f);
            EXPECT_THROW(world.SamplePristineFarDensity(
                             Vec3(std::numeric_limits<float>::max()), 0.0f, spacing, mode),
                         std::invalid_argument);
            EXPECT_THROW(world.SamplePristineFarDensity(
                             Vec3(0.0f), std::numeric_limits<float>::quiet_NaN(), spacing, mode),
                         std::invalid_argument);
        }
    EXPECT_THROW(world.SamplePristineFarDensity(Vec3(0.0f), 0.0f, 12, FarCaveMode::BandLimited),
                 std::invalid_argument);
    EXPECT_THROW(
        world.SamplePristineFarDensity(Vec3(0.0f), 0.0f, 16, static_cast<FarCaveMode>(255)),
        std::invalid_argument);
}

using namespace Luminumbra::World;
using Pages = FarPristinePages;
using Error = Pages::Error;
constexpr auto kMode = FarCaveMode::BandLimited;
constexpr auto kNumeric = FarVolumeNumericProfile::RawFloat;

TerrainGenParams Plane() {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = params.peaks_amplitude = 0;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.height_offset = 0.25f;
    return params;
}

struct FarPristinePagesTest : testing::Test {
    SHIELD_WorldSystem world{nullptr, nullptr, Plane(), 1337};
    std::shared_ptr<FarVolumeMemoryPool> pool =
        std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u);
    Pages pages{pool};

    FarVolumeRequest Request(std::size_t tier, FarVolumeSpan span) const {
        return {{tier, -1, 0}, span, WorldFarVolumeIdentity(world, kMode, kNumeric, 4)};
    }
    // One 32x32 layer. The sample cap includes the complete 131x131 height
    // cache, 125 calls per brick and the seven-plane meshing halo.
    static constexpr Pages::Limits OneLayer(std::int64_t stride) {
        return {stride, 8, {1024, 1024 * 125 + 131 * 131 * 8, 64u << 20, 500'000}};
    }
    void TearDown() override {
        pages.Reset();
        EXPECT_EQ(pool->used(), 0u);
    }
};

TEST_F(FarPristinePagesTest, TwoLayersWithinSingleLayerBudget) {
    const auto request = Request(5, {-256, 256});
    const auto limits = OneLayer(256);
    // The synchronous compiler cannot serve this whole span in one turn.
    FarVolumeCompilation full;
    FarVolumeMemoryLease retained(*pool);
    FarVolumeFacadeFailure failure;
    const FarVolumeCompilationLimits one{
        {131 * 131, 250'000}, {1024, 1024}, {65'536, 121'000, 300'000, 983'040}};
    EXPECT_FALSE(CompilePristineFarVolumeSpanCharged(
        world, request, kMode, kNumeric, one, {pool.get(), &retained}, full, &failure));
    EXPECT_EQ(failure.generation, FarVolumeBuildError::WorkLimit);
    EXPECT_EQ(failure.work, FarVolumeAuthorityWork{});
    EXPECT_EQ(pool->used(), 0u);

    ASSERT_EQ(pages.Start(request, kMode, kNumeric, 4, limits), Error::None);
    const auto before = pool->attempts();
    EXPECT_EQ(pages.Pump(world, 0).samples, FarVolumeAuthorityWork{});
    EXPECT_EQ(pool->attempts(), before);
    EXPECT_EQ(pages.staged_pages(), 0u);
    const auto first = pages.Pump(world, 1);
    ASSERT_EQ(first.error, Error::None);
    EXPECT_FALSE(first.complete);
    EXPECT_EQ(first.built, 1u);
    EXPECT_EQ(first.samples, (FarVolumeAuthorityWork{129 * 129, 1024 * 125}));
    EXPECT_EQ(pages.staged_pages(), 1u);
    EXPECT_EQ(pages.resident_pages(), 0u);
    EXPECT_EQ(pages.resident_request(), nullptr);
    EXPECT_EQ(pages.resident_page(0), nullptr);
    EXPECT_EQ(pages.Start(request, kMode, kNumeric, 4, limits), Error::Busy);
    const auto second = pages.Pump(world, 1);
    ASSERT_EQ(second.error, Error::None);
    ASSERT_TRUE(second.complete);
    EXPECT_EQ(second.built, 1u);
    EXPECT_EQ(second.reused, 0u);
    EXPECT_LE(second.samples.height_samples + second.samples.density_samples,
              limits.per_page.max_sample_calls);
    ASSERT_NE(pages.resident_request(), nullptr);
    EXPECT_EQ(*pages.resident_request(), request);
    EXPECT_EQ(pages.staged_pages(), 0u);
    EXPECT_EQ(pages.resident_pages(), 2u);
    EXPECT_EQ(pages.resident_page(2), nullptr);
    const auto* lower = pages.resident_page(0);
    const auto* upper = pages.resident_page(1);
    ASSERT_NE(lower, nullptr);
    ASSERT_NE(upper, nullptr);
    EXPECT_EQ(lower->tile.request.span, (FarVolumeSpan{-256, 0}));
    EXPECT_EQ(lower->tile.content, FarVolumeContent::Solid);
    EXPECT_TRUE(lower->tile.bricks.empty());
    EXPECT_EQ(upper->tile.request.span, (FarVolumeSpan{0, 256}));
    EXPECT_EQ(upper->tile.content, FarVolumeContent::Mixed);
    EXPECT_EQ(upper->tile.bricks.size(), 1024u);
    EXPECT_EQ(upper->mesh.vertices.size(), 129u * 129u);
    EXPECT_EQ(upper->mesh.indices.size(), 128u * 128u * 6u);
    EXPECT_EQ(upper->work, second.samples);
    EXPECT_GT(pool->used(), FarVolumeCompilationRetainedBytes(*upper));
    EXPECT_EQ(pages.Pump(world, 1).error, Error::Inactive);
}

TEST_F(FarPristinePagesTest, BothClippedEndsRebuildAndInteriorMovesWithoutResampling) {
    const auto initial = Request(4, {-128, 384});
    const auto extended = Request(4, {-512, 512});
    auto limits = OneLayer(256);
    limits.per_page = {2048, 500'000, 128u << 20, 1'000'000};
    ASSERT_EQ(pages.Start(initial, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 3).complete);
    const auto* middle = pages.resident_page(1);
    ASSERT_NE(middle, nullptr);
    ASSERT_FALSE(middle->tile.bricks.empty());
    const auto retained = pool->used();
    ASSERT_EQ(pages.Start(extended, kMode, kNumeric, 4, limits), Error::None);
    const auto prefix = pages.Pump(world, 2);
    ASSERT_EQ(prefix.built, 2u);
    EXPECT_FALSE(prefix.complete);
    EXPECT_EQ(pages.resident_page(1), middle);
    EXPECT_EQ(pages.resident_pages(), 3u);
    EXPECT_GT(pool->used(), retained);
    const auto before = pool->attempts();
    const auto reuse = pages.Pump(world, 1);
    ASSERT_EQ(reuse.reused, 1u);
    EXPECT_EQ(reuse.built, 0u);
    EXPECT_EQ(reuse.samples, FarVolumeAuthorityWork{});
    EXPECT_EQ(pool->attempts(), before);
    EXPECT_FALSE(reuse.complete);
    ASSERT_EQ(pages.staged_pages(), 3u);
    const auto last = pages.Pump(world, 1);
    ASSERT_TRUE(last.complete);
    EXPECT_EQ(last.built, 1u);
    ASSERT_EQ(pages.resident_pages(), 4u);
    EXPECT_EQ(pages.resident_page(2), middle);
    ASSERT_NE(pages.resident_page(3), nullptr);
    EXPECT_EQ(pages.resident_page(3)->tile.content, FarVolumeContent::Air);
    const auto charged = pool->used();

    Pages cold(pool);
    ASSERT_EQ(cold.Start(extended, kMode, kNumeric, 4, limits), Error::None);
    const auto rebuilt = cold.Pump(world, 8);
    ASSERT_TRUE(rebuilt.complete);
    EXPECT_EQ(rebuilt.built, 4u);
    EXPECT_EQ(pool->used(), 2 * charged);
    for (std::size_t i = 0; i < 4; ++i) {
        ASSERT_NE(pages.resident_page(i), nullptr);
        ASSERT_NE(cold.resident_page(i), nullptr);
        EXPECT_EQ(*pages.resident_page(i), *cold.resident_page(i));
    }
    cold.Reset();
    EXPECT_EQ(pool->used(), charged);
    ASSERT_EQ(pages.Start(extended, kMode, kNumeric, 4, limits), Error::None);
    const auto revisit = pages.Pump(world, 8);
    ASSERT_TRUE(revisit.complete);
    EXPECT_EQ(revisit.reused, 4u);
    EXPECT_EQ(revisit.samples, FarVolumeAuthorityWork{});
    EXPECT_EQ(pool->used(), charged);
}

TEST_F(FarPristinePagesTest, InvalidOrOverBudgetAdmissionLeavesResidentAlone) {
    const auto request = Request(3, {-128, 0});
    const auto limits = OneLayer(64);
    ASSERT_EQ(pages.Start(request, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 2).complete);
    const auto attempts = pool->attempts();
    const auto* resident = pages.resident_request();
    auto small = limits;
    --small.per_page.max_sample_calls;
    EXPECT_EQ(pages.Start(request, kMode, kNumeric, 4, small), Error::WorkLimit);
    small = limits;
    --small.per_page.max_candidates;
    EXPECT_EQ(pages.Start(request, kMode, kNumeric, 4, small), Error::WorkLimit);
    small = limits;
    small.max_pages = 1;
    EXPECT_EQ(pages.Start(request, kMode, kNumeric, 4, small), Error::InvalidRequest);
    for (const auto& invalid : {Request(3, {-64, 0}),
                                Request(3, {-129, 0}),
                                Request(2, {-128, 0}),
                                FarVolumeRequest{request.key, request.span, 0}})
        EXPECT_EQ(pages.Start(invalid, kMode, kNumeric, 4, limits), Error::InvalidRequest);
    EXPECT_EQ(pages.Start(request, kMode, kNumeric, 3, limits), Error::InvalidRequest);
    EXPECT_EQ(pages.Start(request, static_cast<FarCaveMode>(9), kNumeric, 4, limits),
              Error::InvalidRequest);
    Pages uncharged(nullptr);
    EXPECT_EQ(uncharged.Start(request, kMode, kNumeric, 4, limits), Error::InvalidRequest);
    EXPECT_EQ(pool->attempts(), attempts);
    EXPECT_EQ(pages.resident_request(), resident);
    EXPECT_FALSE(pages.active());
}

TEST_F(FarPristinePagesTest, IdentityChangeBetweenPumpsRefusesEvenCachedPages) {
    auto request = Request(3, {-384, -256});
    const auto limits = OneLayer(64);
    ASSERT_EQ(pages.Start(request, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 2).complete);
    const auto* resident = pages.resident_request();
    const auto bytes = pool->used();
    ASSERT_EQ(pages.Start(request, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_EQ(pages.Pump(world, 1).reused, 1u);
    world.set_seed(42);
    const auto changed = pages.Pump(world, 1);
    EXPECT_EQ(changed.error, Error::IdentityMismatch);
    EXPECT_EQ(changed.samples, FarVolumeAuthorityWork{});
    EXPECT_FALSE(pages.active());
    EXPECT_EQ(pages.resident_request(), resident);
    EXPECT_EQ(pool->used(), bytes);

    request = Request(3, request.span);
    constexpr auto profile = FarVolumeNumericProfile::LegacySigned16;
    ASSERT_EQ(pages.Start(request, kMode, profile, 4, limits), Error::None);
    EXPECT_EQ(pages.Pump(world, 2).error, Error::IdentityMismatch);
    EXPECT_EQ(pool->used(), bytes);
    request.field_identity = WorldFarVolumeIdentity(world, FarCaveMode::BoxFiltered, profile, 4);
    ASSERT_EQ(pages.Start(request, FarCaveMode::BoxFiltered, profile, 4, limits), Error::None);
    const auto replacement = pages.Pump(world, 2);
    ASSERT_TRUE(replacement.complete);
    EXPECT_EQ(replacement.reused, 0u);
    EXPECT_EQ(replacement.built, 2u);
    ASSERT_NE(pages.resident_page(0), nullptr);
    EXPECT_EQ(pages.resident_page(0)->tile.request.field_identity, request.field_identity);
    EXPECT_TRUE(pages.resident_page(0)->legacy_checksum.has_value());
}

TEST_F(FarPristinePagesTest, CancellationAndPoolRefusalsReleaseOnlyStagedPages) {
    const auto initial = Request(5, {-256, 0});
    const auto extended = Request(5, {-512, 256});
    const auto limits = OneLayer(256);
    ASSERT_EQ(pages.Start(initial, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 1).complete);
    const auto* resident = pages.resident_page(0);
    const auto bytes = pool->used();
    pool->RefuseAttemptsFrom(pool->attempts());
    EXPECT_EQ(pages.Start(extended, kMode, kNumeric, 4, limits), Error::AllocationFailure);
    pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(pool->used(), bytes);
    for (const bool cancel : {true, false}) {
        ASSERT_EQ(pages.Start(extended, kMode, kNumeric, 4, limits), Error::None);
        const auto before = pool->used();
        const auto prefix = pages.Pump(world, 2);
        ASSERT_EQ(prefix.built, 1u);
        ASSERT_EQ(prefix.reused, 1u);
        ASSERT_GT(pool->used(), bytes);
        if (cancel) {
            pages.Cancel();
        } else {
            // Leave exactly the measured allowance for another homogeneous
            // page. The mixed page also needs a retained brick buffer.
            const auto page_bytes = pool->used() - before;
            FarVolumeMemoryLease pressure(*pool);
            ASSERT_GT(pool->limit(), pool->peak() + page_bytes);
            ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->peak() - page_bytes));
            const auto result = pages.Pump(world, 1);
            EXPECT_EQ(result.error, Error::AllocationFailure);
            EXPECT_EQ(result.failure.generation, FarVolumeBuildError::AllocationFailure);
            EXPECT_GT(result.samples.density_samples, 0u);
        }
        EXPECT_FALSE(pages.active());
        EXPECT_EQ(pages.staged_pages(), 0u);
        EXPECT_EQ(pages.resident_page(0), resident);
        EXPECT_EQ(pool->used(), bytes);
    }
    ASSERT_EQ(pages.Start(extended, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 3).complete);
    EXPECT_EQ(pages.resident_page(1), resident);
}

TEST_F(FarPristinePagesTest, EvictionDropsBothImagesAndReentryBuildsFresh) {
    const auto home = Request(1, {0, 16});
    const auto limits = OneLayer(16);
    ASSERT_EQ(pages.Start(home, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 1).complete);
    ASSERT_NE(pages.resident_page(0), nullptr);
    const auto original = *pages.resident_page(0);
    ASSERT_FALSE(original.tile.bricks.empty());

    ASSERT_EQ(pages.Start(Request(1, {-16, 32}), kMode, kNumeric, 4, limits), Error::None);
    ASSERT_EQ(pages.Pump(world, 2).reused, 1u);
    ASSERT_TRUE(pages.active());
    pages.Reset();
    EXPECT_EQ(pool->used(), 0u);
    EXPECT_EQ(pages.resident_request(), nullptr);
    EXPECT_EQ(pages.Pump(world, 1).error, Error::Inactive);

    auto away = Request(1, {-16, 0});
    away.key.x = 1;
    ASSERT_EQ(pages.Start(away, kMode, kNumeric, 4, limits), Error::None);
    ASSERT_TRUE(pages.Pump(world, 1).complete);
    pages.Reset();
    ASSERT_EQ(pages.Start(home, kMode, kNumeric, 4, limits), Error::None);
    const auto returned = pages.Pump(world, 1);
    ASSERT_TRUE(returned.complete);
    EXPECT_EQ(returned.built, 1u);
    EXPECT_EQ(returned.reused, 0u);
    ASSERT_NE(pages.resident_page(0), nullptr);
    EXPECT_EQ(*pages.resident_page(0), original);
}

TEST_F(FarPristinePagesTest, DeepPageBordersShareLiveCaveDensityAndMaterial) {
    auto params = Plane();
    params.caves_enabled = true;
    params.cave_threshold = 0.54f;
    world.set_params(params);
    const auto request = Request(2, {-352, -288});
    ASSERT_EQ(pages.Start(request, kMode, kNumeric, 4, OneLayer(32)), Error::None);
    ASSERT_EQ(pages.Pump(world, 1).built, 1u);
    const auto done = pages.Pump(world, 1);
    ASSERT_EQ(done.error, Error::None);
    ASSERT_TRUE(done.complete);
    const auto* bottom = pages.resident_page(0);
    const auto* top = pages.resident_page(1);
    ASSERT_NE(bottom, nullptr);
    ASSERT_NE(top, nullptr);
    ASSERT_FALSE(bottom->mesh.indices.empty());
    ASSERT_FALSE(top->mesh.indices.empty());
    const auto column = [](const FarVolumeBrick& b) {
        return std::pair{b.origin_meters.z, b.origin_meters.x};
    };
    bool air = false, solid = false;
    for (const auto& lower : bottom->tile.bricks) {
        const auto upper = std::ranges::lower_bound(top->tile.bricks, column(lower), {}, column);
        if (upper == top->tile.bricks.end() || column(*upper) != column(lower))
            continue;
        for (std::size_t z = 0; z < 5; ++z) {
            for (std::size_t x = 0; x < 5; ++x) {
                const auto& a = lower.samples[x + 20 + 25 * z];
                const auto& b = upper->samples[x + 25 * z];
                const Vec3 p(
                    static_cast<float>(lower.origin_meters.x) + 8.0f * static_cast<float>(x),
                    -320.0f,
                    static_cast<float>(lower.origin_meters.z) + 8.0f * static_cast<float>(z));
                const auto live =
                    world.get_density_at_from_precalculated(p, world.GetTerrainHeightAt(p.x, p.z));
                ASSERT_EQ(std::bit_cast<std::uint32_t>(a.density),
                          std::bit_cast<std::uint32_t>(live));
                ASSERT_EQ(std::bit_cast<std::uint32_t>(b.density),
                          std::bit_cast<std::uint32_t>(live));
                ASSERT_EQ(a.material, b.material);
                air |= live >= 0;
                solid |= live < 0;
            }
        }
    }
    EXPECT_TRUE(air);
    EXPECT_TRUE(solid);
}
} // namespace
