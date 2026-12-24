#include "luminumbra_client/rendering/HybridRtShadows.h"

#include "luminumbra_client/rendering/FarWorldSurfaceTag.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using namespace Luminumbra::Rendering;
using Kind = Rhi::AccelerationGeometry;
using Update = Rhi::AccelerationUpdate;
using Verdict = ShadowParityVerdict;

HardwareCapabilities RayHardware() {
    return {.vendor = GpuVendor::Amd,
            .vram_mib = kRtVramMinMiB,
            .has_acceleration_structures = true,
            .has_inline_ray_query = true,
            .supports_compute = true};
}

glm::dvec3 Receiver(double x = 0.0) {
    return {x + 0.5, 0.0, 0.5};
}

void ExpectRaster(const HybridShadowResult& sample, const glm::vec3& expected) {
    EXPECT_FALSE(sample.RtApplied());
    EXPECT_EQ(sample.raster, expected);
    EXPECT_EQ(sample.transmission, expected);
    const auto parity = EvaluateShadowParity(sample);
    EXPECT_EQ(parity.verdict, Verdict::WithinBounds);
    EXPECT_EQ(parity.bound, 0.0F);
    EXPECT_EQ(parity.max_channel_error, 0.0F);
}

class HybridRtShadowsTest : public testing::Test {
protected:
    const LightingTierPlan ultra = ResolveLightingTier(RayHardware(), LightingTier::UltraRt);
    const LightingTierPlan high = ResolveLightingTier(RayHardware(), LightingTier::High);
    Rhi::AccelerationStructureManager manager{ultra};
    Rhi::TlasHandle tlas;
    std::vector<Rhi::TlasInstance> instances;
    std::vector<ShadowGlassPane> glass;
    ShadowCascadeSchedule schedule;

    HybridShadowScene Scene() const {
        return {manager, tlas, glass};
    }

    Update Commit(Rhi::BlasHandle& mesh, Kind kind, float x, float height, bool covered = true) {
        const auto vertices = std::to_array<glm::vec3>(
            {{x, height, 0.0F}, {x + 2.0F, height, 0.0F}, {x, height, 2.0F}});
        const auto triangles = std::to_array<Rhi::AccelerationTriangle>({{{0, 1, 2}, covered}});
        return manager.CommitBlas(mesh, {kind, vertices, triangles});
    }

    Rhi::BlasHandle Add(Kind kind, float x, float height, bool covered = true) {
        Rhi::BlasHandle mesh;
        EXPECT_EQ(Commit(mesh, kind, x, height, covered), Update::FullRebuild);
        instances.push_back({mesh});
        EXPECT_EQ(manager.CommitTlas(tlas, instances), Update::FullRebuild);
        return mesh;
    }
};

TEST_F(HybridRtShadowsTest, TerrainAndSkinnedCastersMatchRasterAndFollowRefits) {
    Add(Kind::StreamedTerrain, 0.0F, 2.0F);
    auto character = Add(Kind::SkinnedMesh, 4.0F, 1.0F);
    HybridRtShadows on(ultra, schedule, {});
    HybridRtShadows off(high, schedule, {});
    EXPECT_TRUE(on.RefusalReason().empty());
    EXPECT_FALSE(off.RefusalReason().empty());
    EXPECT_EQ(on.Counters().ray_budget, HybridRtShadows::kUltraRayBudget);

    const RasterSunShadow shadow{.refreshed = glm::vec3(0.0F)};
    for (const double x : {0.0, 4.0}) {
        const auto traced = on.EvaluateSun(Scene(), Receiver(x), shadow);
        EXPECT_TRUE(traced.RtApplied());
        EXPECT_EQ(traced.transmission, glm::vec3(0.0F));
        EXPECT_EQ(EvaluateShadowParity(traced).verdict, Verdict::WithinBounds);
        ExpectRaster(off.EvaluateSun(Scene(), Receiver(x), shadow), glm::vec3(0.0F));
    }

    ASSERT_EQ(Commit(character, Kind::SkinnedMesh, 8.0F, 1.0F), Update::Refit);
    const auto cleared = on.EvaluateSun(Scene(), Receiver(4.0), {});
    EXPECT_TRUE(cleared.RtApplied());
    EXPECT_EQ(cleared.transmission, glm::vec3(1.0F));
    const auto moved = on.EvaluateSun(Scene(), Receiver(8.0), {});
    EXPECT_EQ(moved.transmission, glm::vec3(0.0F));
    EXPECT_EQ(EvaluateShadowParity(moved).verdict, Verdict::OutsideBounds);
    EXPECT_EQ(on.Counters().rays_cast, 4u);
    EXPECT_EQ(off.Counters().rays_cast, 0u);
    EXPECT_EQ(off.Counters().ray_budget, 0u);
    EXPECT_FALSE(off.Counters().budget_exceeded);
}

TEST_F(HybridRtShadowsTest, FoliageCutoutsPassLightButKeepBlockersBehindThem) {
    Add(Kind::AlphaTestedFoliage, 0.0F, 1.0F, false);
    Add(Kind::AlphaTestedFoliage, 4.0F, 1.0F);
    HybridRtShadows on(ultra, schedule, {});
    HybridRtShadows off(high, schedule, {});
    const RasterSunShadow filtered{.refreshed = glm::vec3(0.25F)};
    ExpectRaster(off.EvaluateSun(Scene(), Receiver(), filtered), glm::vec3(0.25F));
    const auto hole = on.EvaluateSun(Scene(), Receiver(), filtered);
    EXPECT_TRUE(hole.RtApplied());
    EXPECT_EQ(hole.transmission, glm::vec3(1.0F));
    EXPECT_EQ(EvaluateShadowParity(hole).verdict, Verdict::OutsideBounds);
    EXPECT_EQ(EvaluateShadowParity(hole, ShadowRegion::AlphaTestedFoliage).verdict,
              Verdict::ExcludedRegion);
    EXPECT_EQ(on.EvaluateSun(Scene(), Receiver(4.0), filtered).transmission, glm::vec3(0.0F));

    Add(Kind::EditedTerrain, 0.0F, 3.0F);
    EXPECT_EQ(on.EvaluateSun(Scene(), Receiver(), filtered).transmission, glm::vec3(0.0F));
    EXPECT_EQ(on.Counters().rays_cast, 3u);
}

TEST_F(HybridRtShadowsTest, GlassMultipliesByThicknessUntilAnOpaqueHit) {
    glass.push_back({Add(Kind::StaticProp, 0.0F, 1.0F), {0.5F, 0.25F, 1.0F}, 2.0F});
    glass.push_back({Add(Kind::StaticProp, 0.0F, 2.0F), {0.5F, 1.0F, 0.75F}});
    HybridRtShadows on(ultra, schedule, {});
    HybridRtShadows off(high, schedule, {});
    const RasterSunShadow raster{.refreshed = {0.25F, 0.125F, 0.75F}};
    ExpectRaster(off.EvaluateSun(Scene(), Receiver(), raster), raster.refreshed);
    const auto tinted = on.EvaluateSun(Scene(), Receiver(), raster);
    EXPECT_TRUE(tinted.RtApplied());
    EXPECT_EQ(tinted.transmission, glm::vec3(0.125F, 0.0625F, 0.75F));
    EXPECT_EQ(EvaluateShadowParity(tinted, ShadowRegion::GlassTint).verdict,
              Verdict::ExcludedRegion);
    EXPECT_EQ(on.Counters().rays_cast, 3u);

    Add(Kind::SkinnedMesh, 0.0F, 3.0F);
    const auto blocked = on.EvaluateSun(Scene(), Receiver(), raster);
    EXPECT_EQ(blocked.transmission, glm::vec3(0.0F));
    EXPECT_EQ(on.Counters().rays_cast, 6u);
}

TEST_F(HybridRtShadowsTest, LocalRayExcludesReceiverEmitterAndGeometryBeyondLight) {
    Add(Kind::StreamedTerrain, 0.0F, 0.0F);
    Add(Kind::SkinnedMesh, 0.0F, 2.0F);
    HybridRtShadows on(ultra, schedule, {});
    HybridRtShadows off(high, schedule, {});
    const glm::vec3 atlas(0.3F);
    const auto sample = [&](double height) {
        return on.EvaluateLocal(Scene(), Receiver(), {0.5, height, 0.5}, atlas);
    };
    EXPECT_EQ(sample(1.0).transmission, glm::vec3(1.0F));
    EXPECT_EQ(sample(2.0).transmission, glm::vec3(1.0F));
    EXPECT_EQ(sample(3.0).transmission, glm::vec3(0.0F));
    ExpectRaster(off.EvaluateLocal(Scene(), Receiver(), {0.5, 3.0, 0.5}, atlas), atlas);
    EXPECT_EQ(on.Counters().rays_cast, 3u);
}

TEST_F(HybridRtShadowsTest, SunAndLocalLightUseIndependentDirections) {
    Add(Kind::EditedTerrain, 4.0F, 3.0F);
    HybridRtShadows shadows(ultra, schedule, {.light_direction = {-0.8F, -0.6F, 0.0F}});
    const glm::vec3 lit(1.0F);
    const auto sun = shadows.EvaluateSun(Scene(), Receiver(), {});
    EXPECT_EQ(sun.transmission, glm::vec3(0.0F));
    const auto overhead = shadows.EvaluateLocal(Scene(), Receiver(), {0.5, 6.0, 0.5}, lit);
    EXPECT_EQ(overhead.transmission, lit);
    const auto angled = shadows.EvaluateLocal(Scene(), Receiver(), {8.5, 6.0, 0.5}, lit);
    EXPECT_EQ(angled.transmission, glm::vec3(0.0F));
    EXPECT_EQ(shadows.Counters().rays_cast, 3u);
}

TEST_F(HybridRtShadowsTest, SunUsesScheduledDepthLayerAndRetainsDistantOcclusion) {
    Add(Kind::StaticProp, 4.0F, 1.0F);
    schedule.set_intervals({1, 2, 4, 4});
    RasterSunShadow raster{.cascade = 2,
                           .refreshed = glm::vec3(0.5F),
                           .cached = glm::vec3(0.25F),
                           .distant_visibility = 0.5F};
    const auto low = ResolveLightingTier(RayHardware(), LightingTier::Low);
    HybridRtShadows first(low, schedule, {});
    EXPECT_TRUE(first.CascadeUpdates().at(2));
    ExpectRaster(first.EvaluateSun(Scene(), Receiver(), raster), glm::vec3(0.25F));
    EXPECT_EQ(first.Counters().ray_budget, 0u);

    HybridRtShadows skipped(high, schedule, {.frame_index = 1});
    EXPECT_FALSE(skipped.CascadeUpdates().at(2));
    ExpectRaster(skipped.EvaluateSun(Scene(), Receiver(), raster), glm::vec3(0.125F));
    HybridRtShadows traced(ultra, schedule, {.frame_index = 1});
    const auto clear = traced.EvaluateSun(Scene(), Receiver(), raster);
    EXPECT_EQ(clear.raster, glm::vec3(0.125F));
    EXPECT_EQ(clear.transmission, glm::vec3(0.5F));

    raster.encoded_surface_ao = EncodeFarWorldSurfaceAO(0.75F, true);
    const auto far = traced.EvaluateSun(Scene(), Receiver(4.0), raster);
    EXPECT_EQ(far.source, ShadowSource::RasterDistant);
    ExpectRaster(far, glm::vec3(0.5F));
    raster.encoded_surface_ao = 1.0F;
    raster.cascade = ShadowCascadeSchedule::kCascadeCount;
    ExpectRaster(traced.EvaluateSun(Scene(), Receiver(4.0), raster), glm::vec3(0.5F));
    EXPECT_EQ(traced.Counters().rays_cast, 1u);
}

TEST_F(HybridRtShadowsTest, ForgedRtClaimFailsContractAndRefusalKeepsRaster) {
    Add(Kind::StreamedTerrain, 0.0F, 1.0F);
    auto hardware = RayHardware();
    hardware.has_inline_ray_query = false;
    const auto refused = ResolveLightingTier(hardware, LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(refused));
    ASSERT_TRUE(refused.rt_shadows.requested);
    ASSERT_FALSE(refused.rt_shadows.effective);
    ASSERT_EQ(refused.rt_shadows.refusal_code, LightingRefusalCode::MissingRayExecution);

    auto forged = ultra;
    forged.capabilities = hardware;
    ASSERT_FALSE(VerifyTruthfulCapabilityReport(forged));
    const RasterSunShadow raster{.refreshed = glm::vec3(0.625F)};
    // Even a live scene built on a capable device must not bypass the current plan.
    for (const auto* plan : std::to_array<const LightingTierPlan*>({&forged, &refused})) {
        HybridRtShadows shadows(*plan, schedule, {});
        EXPECT_FALSE(shadows.RefusalReason().empty());
        EXPECT_EQ(shadows.RefusalReason(), refused.rt_shadows.refusal_reason);
        const auto sun = shadows.EvaluateSun(Scene(), Receiver(), raster);
        EXPECT_EQ(sun.source, ShadowSource::RasterTier);
        ExpectRaster(sun, raster.refreshed);
        ExpectRaster(shadows.EvaluateLocal(Scene(), Receiver(), {0.5, 2.0, 0.5}, raster.refreshed),
                     raster.refreshed);
        EXPECT_EQ(shadows.Counters().ray_budget, 0u);
        EXPECT_EQ(shadows.Counters().rays_cast, 0u);
        EXPECT_FALSE(shadows.Counters().budget_exceeded);
    }
}

TEST_F(HybridRtShadowsTest, ForcedOffAndMissingStructuresOverridePipelineSupport) {
    Add(Kind::StreamedTerrain, 0.0F, 1.0F);
    auto caps = RayHardware();
    caps.has_inline_ray_query = false;
    caps.has_ray_pipelines = true;
    HybridRtShadows allowed(ResolveLightingTier(caps, LightingTier::UltraRt),
                            schedule,
                            {},
                            std::numeric_limits<std::uint32_t>::max());
    EXPECT_EQ(allowed.Counters().ray_budget, HybridRtShadows::kUltraRayBudget);
    EXPECT_TRUE(allowed.EvaluateSun(Scene(), Receiver(), {}).RtApplied());

    const auto forced = ResolveLightingTier(caps, LightingTier::UltraRt, true);
    caps.has_acceleration_structures = false;
    const auto unsupported = ResolveLightingTier(caps, LightingTier::UltraRt);
    for (const auto* plan : {&forced, &unsupported}) {
        HybridRtShadows shadows(*plan, schedule, {});
        EXPECT_EQ(shadows.RefusalReason(), plan->rt_shadows.refusal_reason);
        ExpectRaster(shadows.EvaluateSun(Scene(), Receiver(), {}), glm::vec3(1.0F));
        EXPECT_EQ(shadows.Counters().rays_cast, 0u);
    }
}

TEST_F(HybridRtShadowsTest, BudgetIsSharedAndPartialGlassTracesRevertToAtlas) {
    glass.push_back({Add(Kind::StaticProp, 0.0F, 1.0F), {0.25F, 1.0F, 1.0F}});
    HybridRtShadows shadows(ultra, schedule, {}, 2u);
    EXPECT_EQ(shadows.Counters().ray_budget, 2u);
    EXPECT_TRUE(shadows.EvaluateSun(Scene(), Receiver(4.0), {}).RtApplied());
    EXPECT_EQ(shadows.Counters().rays_cast, 1u);
    EXPECT_FALSE(shadows.Counters().budget_exceeded);

    const glm::vec3 atlas(0.75F);
    const auto partial = shadows.EvaluateLocal(Scene(), Receiver(), {0.5, 3.0, 0.5}, atlas);
    EXPECT_EQ(partial.source, ShadowSource::RasterBudget);
    ExpectRaster(partial, atlas);
    EXPECT_TRUE(shadows.Counters().budget_exceeded);
    ExpectRaster(shadows.EvaluateSun(Scene(), Receiver(), {}), glm::vec3(1.0F));
    EXPECT_EQ(shadows.Counters().rays_cast, 2u);

    HybridRtShadows next(ultra, schedule, {.frame_index = 1}, 2u);
    const auto complete = next.EvaluateLocal(Scene(), Receiver(), {0.5, 3.0, 0.5}, atlas);
    EXPECT_TRUE(complete.RtApplied());
    EXPECT_EQ(complete.transmission, glass.front().unit_tint);
    EXPECT_EQ(next.Counters().rays_cast, 2u);
    EXPECT_FALSE(next.Counters().budget_exceeded);
}

TEST_F(HybridRtShadowsTest, InvalidRaysAndStaleScenesDoNotBecomeLitMisses) {
    Add(Kind::StaticProp, 0.0F, 1.0F);
    HybridRtShadows shadows(ultra, schedule, {});
    const glm::vec3 atlas(0.25F);
    const auto invalid = shadows.EvaluateLocal(Scene(), Receiver(), Receiver(), atlas);
    EXPECT_EQ(invalid.source, ShadowSource::RasterInvalidInput);
    ExpectRaster(invalid, atlas);
    ASSERT_EQ(manager.Unload(tlas), Update::EvictOnUnload);
    const auto stale = shadows.EvaluateSun(Scene(), Receiver(), {.refreshed = atlas});
    EXPECT_EQ(stale.source, ShadowSource::RasterMissingScene);
    ExpectRaster(stale, atlas);
    EXPECT_EQ(shadows.Counters().rays_cast, 0u);
}

TEST(HybridShadowParity, ChecksWorstChannelAndNeverExemptsRasterOrInvalidValues) {
    HybridShadowResult sample{
        glm::vec3(0.0F), {0.0F, 1.0F / 255.0F, 0.0F}, ShadowSource::ReferenceRay};
    const auto edge = EvaluateShadowParity(sample);
    EXPECT_EQ(edge.bound, 1.0F / 255.0F);
    EXPECT_EQ(edge.max_channel_error, edge.bound);
    EXPECT_EQ(edge.verdict, Verdict::WithinBounds);
    sample.transmission.b = 0.01F;
    EXPECT_EQ(EvaluateShadowParity(sample).verdict, Verdict::OutsideBounds);
    EXPECT_EQ(EvaluateShadowParity(sample, ShadowRegion::Penumbra).verdict,
              Verdict::ExcludedRegion);
    sample.source = ShadowSource::RasterBudget;
    EXPECT_EQ(EvaluateShadowParity(sample, ShadowRegion::Penumbra).verdict, Verdict::OutsideBounds);
    sample.source = ShadowSource::ReferenceRay;
    sample.transmission.r = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(EvaluateShadowParity(sample, ShadowRegion::GlassTint).verdict,
              Verdict::OutsideBounds);
}

} // namespace
