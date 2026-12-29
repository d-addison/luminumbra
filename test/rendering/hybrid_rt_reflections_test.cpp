#include "luminumbra_client/rendering/HybridRtReflections.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>

#include <glm/geometric.hpp>

namespace {

using namespace Luminumbra::Rendering;

HardwareCapabilities RtHardware() {
    return HardwareCapabilities{
        .vendor = GpuVendor::Amd,
        .vram_mib = kRtVramMinMiB,
        .has_acceleration_structures = true,
        .has_inline_ray_query = true,
        .supports_compute = true,
    };
}

HybridReflectionSample Surface(ReflectionSurfaceKind kind) {
    HybridReflectionSample sample;
    sample.raster.surface_kind = kind;
    sample.raster.ssr_hit = true;
    sample.raster.ssr_confidence = 1.0F;
    sample.raster.ssr_color = {0.4F, 0.5F, 0.6F};
    sample.raster.planar_color = {0.3F, 0.4F, 0.7F};
    sample.raster.probe_color = {0.1F, 0.2F, 0.3F};
    sample.raster.sky_fallback_color = {0.6F, 0.7F, 0.8F};
    return sample;
}

void ExpectRaster(const HybridReflectionResult& result,
                  const HybridReflectionSample& sample,
                  ReflectionQualityTier tier) {
    const auto expected = ResolveRasterReflection(tier, sample.raster);
    EXPECT_EQ(result.rt_weight, 0.0F);
    EXPECT_EQ(result.color, expected.color);
    EXPECT_EQ(result.raster.color, expected.color);
    EXPECT_EQ(result.raster.source_used, expected.source_used);
    EXPECT_EQ(result.raster.ssr_weight, expected.ssr_weight);
    EXPECT_EQ(result.raster.probe_weight, expected.probe_weight);
    EXPECT_EQ(result.raster.fell_back_to_probe, expected.fell_back_to_probe);
    EXPECT_EQ(result.raster.is_black_miss, expected.is_black_miss);
}

glm::vec3 Radiance(const Rhi::ReferenceRayHit& hit) {
    return hit.triangle == 0 ? glm::vec3(2.0F, 0.2F, 0.1F) : glm::vec3(0.2F, 1.5F, 0.1F);
}

class HybridRtReflectionsTest : public testing::Test {
protected:
    const LightingTierPlan plan = ResolveLightingTier(RtHardware(), LightingTier::UltraRt);
    Rhi::AccelerationStructureManager manager{plan};
    Rhi::TlasHandle scene;
    std::uint32_t shades = 0;
    HybridRtReflections::ShadeHit shade = [this](const Rhi::ReferenceRay&,
                                                 const Rhi::ReferenceRayHit& hit) {
        ++shades;
        return Radiance(hit);
    };

    void SetUp() override {
        // A red light overhead and a green light in front of the reflecting surfaces.
        const auto vertices = std::to_array<glm::vec3>({
            {-12, 3, -6},
            {12, 3, -6},
            {0, 3, 6},
            {-12, -6, 3},
            {12, -6, 3},
            {0, 6, 3},
        });
        const auto triangles = std::to_array<Rhi::AccelerationTriangle>({
            {{0, 1, 2}, true},
            {{3, 4, 5}, true},
        });
        Rhi::BlasHandle mesh;
        ASSERT_EQ(
            manager.CommitBlas(mesh, {Rhi::AccelerationGeometry::StaticProp, vertices, triangles}),
            Rhi::AccelerationUpdate::FullRebuild);
        const auto instances = std::to_array<Rhi::TlasInstance>({{mesh}});
        ASSERT_EQ(manager.CommitTlas(scene, instances), Rhi::AccelerationUpdate::FullRebuild);
    }

    void CheckScene(const HybridReflectionSample& sample,
                    const glm::dvec3& expected_direction,
                    ReflectionSource fallback,
                    float expected_weight) {
        const Rhi::ReferenceRay ray{.origin = sample.position, .direction = expected_direction};
        const auto oracle = manager.TraceReferenceRay(scene, ray);
        if (!oracle) {
            FAIL() << "The reference ray missed the synthetic light";
        }
        const auto& expected_hit = *oracle;
        const auto incoming = Radiance(expected_hit);

        const auto off_plan = ResolveLightingTier(RtHardware(), LightingTier::UltraRt, true);
        HybridRtReflections off(off_plan, manager, scene, shade);
        const auto disabled = off.Resolve(sample);
        ExpectRaster(disabled, sample, ReflectionQualityTier::High);
        EXPECT_EQ(disabled.raster.source_used, fallback);
        EXPECT_EQ(off.RefusalCode(), LightingRefusalCode::ForcedRtOff);
        EXPECT_EQ(off.Telemetry().rays_traced, 0U);
        EXPECT_EQ(shades, 0U);

        HybridRtReflections on(
            plan,
            manager,
            scene,
            [&](const Rhi::ReferenceRay& traced, const Rhi::ReferenceRayHit& hit) {
                EXPECT_EQ(traced.origin, ray.origin);
                EXPECT_NEAR(glm::length(traced.direction - ray.direction), 0.0, 1.0e-12);
                EXPECT_EQ(hit.blas, expected_hit.blas);
                EXPECT_EQ(hit.instance, expected_hit.instance);
                EXPECT_EQ(hit.triangle, expected_hit.triangle);
                EXPECT_NEAR(hit.t, expected_hit.t, 1.0e-12);
                return Radiance(hit);
            });
        const auto enabled = on.Resolve(sample);
        const auto raster = ResolveRasterReflection(ReflectionQualityTier::Ultra, sample.raster);
        const auto expected = raster.color * (1.0F - expected_weight) + incoming * expected_weight;
        EXPECT_NEAR(enabled.rt_weight, expected_weight, 1.0e-6F);
        EXPECT_NEAR(glm::length(enabled.color - expected), 0.0F, 1.0e-6F);
        EXPECT_LT(glm::length(enabled.color - incoming), glm::length(disabled.color - incoming));
        EXPECT_EQ(on.RefusalCode(), LightingRefusalCode::None);
        EXPECT_TRUE(on.RefusalReason().empty());
        EXPECT_EQ(on.Telemetry().rays_traced, 1U);
        EXPECT_EQ(on.Telemetry().raster_fallbacks, 0U);
    }
};

TEST_F(HybridRtReflectionsTest, WaterEdgeRecoversOffScreenLightWithGrazingFresnel) {
    auto water = Surface(ReflectionSurfaceKind::Water);
    water.raster.screen_uv.x = 0.005F;
    water.normal = {0.0, 2.0, 0.0};
    water.view = {-4.0, 3.0, 0.0};
    // The view cosine is 3/5, so the Schlick factor above F0 is (2/5)^5.
    CheckScene(water, {0.8, 0.6, 0.0}, ReflectionSource::ProbeFallback, 0.02F + 0.98F * 0.01024F);
}

TEST_F(HybridRtReflectionsTest, WetStreetBlendsOverPartialScreenSpaceConfidence) {
    auto street = Surface(ReflectionSurfaceKind::WetSurface);
    street.raster.ssr_confidence = 0.75F;
    street.raster.roughness = 0.1875F;
    CheckScene(street, {0.0, 1.0, 0.0}, ReflectionSource::ScreenSpace, 0.04F * 0.75F);
}

TEST_F(HybridRtReflectionsTest, GlassPaneReflectsTheFacingLight) {
    auto pane = Surface(ReflectionSurfaceKind::Glass);
    pane.normal = {0.0, 0.0, 1.0};
    pane.view = {0.0, 0.0, 1.0};
    pane.position = {1.0, 0.0, 1.0};
    CheckScene(pane, {0.0, 0.0, 1.0}, ReflectionSource::ScreenSpace, 0.04F);
}

TEST_F(HybridRtReflectionsTest, BrushedMetalRetainsSkyAsRoughnessIncreases) {
    auto metal = Surface(ReflectionSurfaceKind::Metal);
    metal.raster.ssr_hit = false;
    metal.raster.probe_color = glm::vec3(0.0F);
    metal.raster.roughness = 0.375F;
    CheckScene(metal, {0.0, 1.0, 0.0}, ReflectionSource::SkyFallback, 0.9F * 0.5F);
}

TEST_F(HybridRtReflectionsTest, RaysStopAtSharedBudgetEvenWhenOneMisses) {
    HybridRtReflections frame(plan, manager, scene, shade, 2U);
    auto water = Surface(ReflectionSurfaceKind::Water);
    water.raster.planar_available = true;
    auto miss = Surface(ReflectionSurfaceKind::Glass);
    miss.position.x = 30.0;
    const auto metal = Surface(ReflectionSurfaceKind::Metal);
    ASSERT_GT(frame.Resolve(water).rt_weight, 0.0F);
    ExpectRaster(frame.Resolve(miss), miss, ReflectionQualityTier::Ultra);
    ASSERT_EQ(frame.Telemetry().rays_traced, 2U);
    EXPECT_EQ(frame.Telemetry().budget_clamped_pixels, 0U);

    // Both would hit. A counter that saturates but keeps tracing would shade them.
    ExpectRaster(frame.Resolve(metal), metal, ReflectionQualityTier::Ultra);
    ExpectRaster(frame.Resolve(water), water, ReflectionQualityTier::Ultra);
    EXPECT_EQ(shades, 1U);
    EXPECT_EQ(frame.Telemetry().ray_budget, 2U);
    EXPECT_EQ(frame.Telemetry().rays_traced, 2U);
    EXPECT_EQ(frame.Telemetry().raster_fallbacks, 3U);
    EXPECT_EQ(frame.Telemetry().budget_clamped_pixels, 2U);

    HybridRtReflections next(plan, manager, scene, shade, 2U);
    ASSERT_GT(next.Resolve(metal).rt_weight, 0.0F);
    EXPECT_EQ(next.Telemetry().rays_traced, 1U);
    EXPECT_EQ(shades, 2U);
}

TEST_F(HybridRtReflectionsTest, FrameLimitCanOnlyReduceTheTierCeiling) {
    HybridRtReflections unlimited(
        plan, manager, scene, shade, std::numeric_limits<std::uint32_t>::max());
    EXPECT_EQ(unlimited.Telemetry().ray_budget, 960U * 540U);
    HybridRtReflections paused(plan, manager, scene, shade, 0U);
    const auto sample = Surface(ReflectionSurfaceKind::Glass);
    ExpectRaster(paused.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(paused.Telemetry().ray_budget, 0U);
    EXPECT_EQ(paused.Telemetry().rays_traced, 0U);
    EXPECT_EQ(paused.Telemetry().raster_fallbacks, 1U);
    EXPECT_EQ(paused.Telemetry().budget_clamped_pixels, 1U);
    EXPECT_EQ(shades, 0U);
}

TEST_F(HybridRtReflectionsTest, LowAndHighNeverTraceEvenWithLiveGeometry) {
    auto water = Surface(ReflectionSurfaceKind::Water);
    water.raster.planar_available = true;
    for (const auto tier : {LightingTier::Low, LightingTier::High}) {
        HybridRtReflections frame(ResolveLightingTier(RtHardware(), tier), manager, scene, shade);
        const auto raster =
            tier == LightingTier::Low ? ReflectionQualityTier::Low : ReflectionQualityTier::High;
        ExpectRaster(frame.Resolve(water), water, raster);
        EXPECT_EQ(frame.RefusalCode(), LightingRefusalCode::TierDoesNotRequestEffect);
        EXPECT_EQ(frame.Telemetry().ray_budget, 0U);
        EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
        EXPECT_EQ(frame.Telemetry().raster_fallbacks, 1U);
        EXPECT_EQ(frame.Telemetry().budget_clamped_pixels, 0U);
    }
    EXPECT_EQ(shades, 0U);
}

TEST_F(HybridRtReflectionsTest, MissingHardwarePreservesAllRasterSourcesAndRefusal) {
    auto water = Surface(ReflectionSurfaceKind::Water);
    water.raster.planar_available = true;
    auto street = Surface(ReflectionSurfaceKind::WetSurface);
    street.raster.ssr_confidence = 0.65F;
    auto glass = Surface(ReflectionSurfaceKind::Glass);
    glass.raster.ssr_hit = false;
    auto metal = Surface(ReflectionSurfaceKind::Metal);
    metal.raster.ssr_hit = false;
    metal.raster.probe_color = glm::vec3(0.0F);
    const auto samples = std::to_array({water, street, glass, metal});

    for (const auto reason : {LightingRefusalCode::MissingAccelerationStructures,
                              LightingRefusalCode::MissingRayExecution}) {
        auto caps = RtHardware();
        caps.has_acceleration_structures =
            reason != LightingRefusalCode::MissingAccelerationStructures;
        caps.has_inline_ray_query = reason != LightingRefusalCode::MissingRayExecution;
        const auto refused = ResolveLightingTier(caps, LightingTier::UltraRt);
        HybridRtReflections frame(refused, manager, scene, shade);
        for (const auto& sample : samples) {
            ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::High);
        }
        EXPECT_EQ(frame.RefusalCode(), reason);
        EXPECT_EQ(frame.RefusalReason(), LightingRefusalCodeName(reason));
        EXPECT_EQ(frame.Telemetry().raster_fallbacks, samples.size());
        EXPECT_EQ(frame.Telemetry().ray_budget, 0U);
        EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
        EXPECT_EQ(frame.Telemetry().budget_clamped_pixels, 0U);
    }
    EXPECT_EQ(shades, 0U);
}

TEST_F(HybridRtReflectionsTest, StaleEffectFlagCannotBypassHardwareOrManagerRefusal) {
    const auto sample = Surface(ReflectionSurfaceKind::Water);
    auto stale = plan;
    stale.capabilities.driver_rt_blocklisted = true;
    HybridRtReflections blocked(stale, manager, scene, shade);
    ExpectRaster(blocked.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(blocked.RefusalCode(), LightingRefusalCode::DriverRtBlocklisted);
    EXPECT_EQ(blocked.Telemetry().ray_budget, 0U);
    EXPECT_EQ(blocked.Telemetry().rays_traced, 0U);

    Rhi::AccelerationStructureManager unavailable(
        ResolveLightingTier(RtHardware(), LightingTier::UltraRt, true));
    HybridRtReflections refused(plan, unavailable, scene, shade);
    ExpectRaster(refused.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(refused.RefusalCode(), LightingRefusalCode::ForcedRtOff);
    EXPECT_EQ(refused.Telemetry().ray_budget, 0U);
    EXPECT_EQ(refused.Telemetry().rays_traced, 0U);
    EXPECT_EQ(shades, 0U);
}

TEST_F(HybridRtReflectionsTest, RoughnessShortensRangeAndCutoffSkipsTraversal) {
    HybridRtReflections frame(plan, manager, scene, shade, 2U);
    auto sample = Surface(ReflectionSurfaceKind::Metal);
    sample.position.y = -80.0;
    for (const float roughness : {0.75F, 0.9F, std::numeric_limits<float>::quiet_NaN()}) {
        sample.raster.roughness = roughness;
        ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    }
    EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
    sample.raster.roughness = 0.375F;
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(frame.Telemetry().rays_traced, 1U);
    sample.raster.roughness = 0.0F;
    EXPECT_GT(frame.Resolve(sample).rt_weight, 0.0F);
    EXPECT_EQ(frame.Telemetry().rays_traced, 2U);
    EXPECT_EQ(frame.Telemetry().raster_fallbacks, 4U);
    EXPECT_EQ(frame.Telemetry().budget_clamped_pixels, 0U);
    EXPECT_EQ(shades, 1U);
}

TEST_F(HybridRtReflectionsTest, InvalidVectorsAndUnloadedSceneSkipTraversal) {
    HybridRtReflections frame(plan, manager, scene, shade);
    auto sample = Surface(ReflectionSurfaceKind::Glass);
    sample.normal = glm::dvec3(0.0);
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    sample.normal = {0.0, 1.0, 0.0};
    sample.view.x = std::numeric_limits<double>::infinity();
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    sample.view.x = 0.0;
    ASSERT_EQ(manager.Unload(scene), Rhi::AccelerationUpdate::EvictOnUnload);
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
    EXPECT_EQ(frame.Telemetry().raster_fallbacks, 3U);
    EXPECT_EQ(shades, 0U);
}

TEST_F(HybridRtReflectionsTest, MissingOrNonFiniteShadingSpendsRayAndKeepsRaster) {
    const auto sample = Surface(ReflectionSurfaceKind::WetSurface);
    std::optional<glm::vec3> radiance;
    HybridRtReflections frame(
        plan, manager, scene, [&](const Rhi::ReferenceRay&, const Rhi::ReferenceRayHit&) {
            return radiance;
        });
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    radiance = glm::vec3(std::numeric_limits<float>::quiet_NaN());
    ExpectRaster(frame.Resolve(sample), sample, ReflectionQualityTier::Ultra);
    EXPECT_EQ(frame.Telemetry().rays_traced, 2U);
    EXPECT_EQ(frame.Telemetry().raster_fallbacks, 2U);
}

} // namespace
