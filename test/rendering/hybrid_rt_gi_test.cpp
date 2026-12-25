#include "luminumbra_client/rendering/HybridRtGi.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>

namespace {

using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Rhi;

constexpr auto kPaths = HybridRtGiFrame::kPathsPerPixel;
constexpr auto kPixelLimit = kPaths * HybridRtGiFrame::kMaxBounces;

HybridRtGiLookup UniformSurface(const HybridRtGiSurface& surface) {
    return [surface](const ReferenceRayHit&, const glm::dvec3&) {
        return surface;
    };
}

class HybridRtGiTest : public testing::Test {
protected:
    const HardwareCapabilities hardware{.vendor = GpuVendor::Amd,
                                        .vram_mib = kRtVramMinMiB,
                                        .has_acceleration_structures = true,
                                        .has_inline_ray_query = true,
                                        .supports_compute = true};
    const LightingTierPlan plan = ResolveLightingTier(hardware, LightingTier::UltraRt);
    const LightingTierPlan off = ResolveLightingTier(hardware, LightingTier::UltraRt, true);
    AccelerationStructureManager manager{plan};
    TlasHandle scene;
    HybridRtGiPixel pixel;
    SkyIrradianceSH sky{};
    HybridRtGiSurface white{.irradiance = glm::vec3(1.0F)};

    // Two facing panels enclose all sampled directions. For foliage use only the upper
    // panel and cut out half of it so neighboring points have different sky coverage.
    void BuildScene(AccelerationGeometry kind) {
        const bool walls = kind == AccelerationGeometry::StaticProp;
        const bool canopy = kind == AccelerationGeometry::AlphaTestedFoliage;
        auto vertices = std::to_array<glm::vec3>({
            {-32, 0, -32},
            {32, 0, -32},
            {32, 0, 32},
            {-32, 0, 32},
        });
        if (walls) {
            for (auto& vertex : vertices) {
                std::swap(vertex.x, vertex.y);
            }
        }
        const auto triangles = std::to_array<AccelerationTriangle>({
            {{0, 1, 2}, true},
            {{0, 2, 3}, !canopy},
        });
        BlasHandle mesh;
        ASSERT_EQ(manager.CommitBlas(mesh, {kind, vertices, triangles}),
                  AccelerationUpdate::FullRebuild);
        const auto placement = [&](float offset) {
            const auto shift = walls ? glm::vec3(offset, 0, 0) : glm::vec3(0, offset, 0);
            return TlasInstance{mesh, glm::translate(glm::mat4(1.0F), shift)};
        };
        const auto panels = std::to_array({placement(1.0F), placement(-1.0F)});
        ASSERT_EQ(manager.CommitTlas(scene, std::span(panels).first(canopy ? 1U : 2U)),
                  AccelerationUpdate::FullRebuild);
    }

    glm::vec3 Ambient() const {
        return EvaluateAmbientWithCaveIndirect(sky, pixel.normal, pixel.cave);
    }

    void ExpectInteriorFallback(float floor) {
        HybridRtGiFrame frame(off, manager, scene, UniformSurface(white));
        const auto color = frame.Evaluate(pixel, sky);
        EXPECT_EQ(color, Ambient());
        EXPECT_GE(ComputeIrradianceLuminance(color), floor);
        EXPECT_LT(ComputeIrradianceLuminance(color), 1.2F * floor);
        EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
        EXPECT_EQ(frame.Telemetry().ray_budget, 0U);
        EXPECT_EQ(frame.Telemetry().ambient_fallbacks, 1U);
        EXPECT_TRUE(frame.Telemetry().used_fallback_only);
        EXPECT_EQ(frame.Telemetry().refusal_reason, off.rt_global_illumination.refusal_reason);

        // Negative control with all ambient energy removed must fail the same lower bound.
        auto dark = pixel;
        dark.cave.night_readability_floor = 0.0F;
        const auto unlit = frame.Evaluate(dark, SkyIrradianceSH{});
        EXPECT_LT(ComputeIrradianceLuminance(unlit), floor);
    }
};

TEST_F(HybridRtGiTest, DeepCaveStaysDimAndReadableWithTracingOnOrOff) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    sky = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0F));
    pixel.cave.sky_visibility = 0.001F;
    pixel.cave.cave_depth_meters = 120.0F;
    ExpectInteriorFallback(0.035F);

    const HybridRtGiSurface rock{.albedo = glm::vec3(0.75F), .irradiance = glm::vec3(0.06F)};
    HybridRtGiFrame frame(plan, manager, scene, UniformSurface(rock));
    const auto color = frame.Evaluate(pixel, sky);
    EXPECT_NEAR(ComputeIrradianceLuminance(color), 0.039375F, 1.0e-6F);
    EXPECT_NE(color, Ambient());
    EXPECT_EQ(frame.Telemetry().rays_traced, kPixelLimit);
    EXPECT_FALSE(frame.Telemetry().used_fallback_only);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, 0U);
}

TEST_F(HybridRtGiTest, CanopyMixesGreenBounceAndPartialSkyDeterministically) {
    BuildScene(AccelerationGeometry::AlphaTestedFoliage);
    sky.coefficients.front() = glm::vec3(1.0F);
    pixel.cave.sky_visibility = 0.5F;
    pixel.cave.biome_ambient_tint = glm::vec3(1.0F);
    pixel.sample_seed = 42;
    const auto leaves =
        UniformSurface({.albedo = {0.05F, 0.9F, 0.05F}, .irradiance = glm::vec3(1.0F)});
    HybridRtGiFrame raster(off, manager, scene, leaves);
    const auto base = raster.Evaluate(pixel, sky);
    EXPECT_EQ(base, Ambient());
    EXPECT_GT(base.r, 0.0F);
    EXPECT_FLOAT_EQ(base.r, base.g);

    HybridRtGiFrame frame(plan, manager, scene, leaves);
    const auto dappled = frame.Evaluate(pixel, sky);
    EXPECT_GT(dappled.g, base.g);
    EXPECT_LT(dappled.r, base.r);
    EXPECT_GT(frame.Telemetry().rays_traced, kPaths);
    EXPECT_LT(frame.Telemetry().rays_traced, kPixelLimit);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, kPaths);
    EXPECT_FALSE(frame.Telemetry().used_fallback_only);
    EXPECT_TRUE(frame.Telemetry().refusal_reason.empty());

    HybridRtGiFrame replay(plan, manager, scene, leaves);
    EXPECT_EQ(replay.Evaluate(pixel, sky), dappled);
    EXPECT_EQ(replay.Telemetry().rays_traced, frame.Telemetry().rays_traced);

    pixel.position.x = 10.0;
    EXPECT_GT(frame.Evaluate(pixel, sky).g, dappled.g);
    pixel.position.x = -10.0;
    EXPECT_EQ(frame.Evaluate(pixel, sky), base);
}

TEST_F(HybridRtGiTest, LitRoomTransfersWallColorAndAttenuatesSecondBounce) {
    BuildScene(AccelerationGeometry::StaticProp);
    pixel.normal = {1, 0, 0};
    pixel.cave.sky_visibility = 0.0F;
    pixel.cave.night_readability_floor = 0.08F;
    ExpectInteriorFallback(0.08F);

    const auto walls = [](const ReferenceRayHit& hit, const glm::dvec3& point) {
        const bool first = hit.instance == 0;
        EXPECT_NEAR(point.x, first ? 1.0 : -1.0, 1.0e-10);
        return HybridRtGiSurface{
            .normal = {1, 0, 0},
            .albedo = first ? glm::vec3(0.8F, 0.25F, 0.125F) : glm::vec3(0.5F),
            .irradiance = glm::vec3(first ? 1.0F : 0.5F),
        };
    };
    HybridRtGiFrame frame(plan, manager, scene, walls);
    const auto color = frame.Evaluate(pixel, sky);
    // Each channel reflects half the near wall estimate and half the attenuated far wall.
    EXPECT_FLOAT_EQ(color.r, 0.5F);
    EXPECT_FLOAT_EQ(color.g, 0.15625F);
    EXPECT_FLOAT_EQ(color.b, 0.078125F);
    EXPECT_GT(ComputeIrradianceLuminance(color), ComputeIrradianceLuminance(Ambient()));
    EXPECT_EQ(frame.Telemetry().rays_traced, kPixelLimit);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, 0U);
}

TEST_F(HybridRtGiTest, WhiteEnclosurePreservesEnergyAndClampsInvalidReflectance) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    HybridRtGiFrame frame(plan, manager, scene, UniformSurface(white));
    EXPECT_EQ(frame.Evaluate(pixel, sky), glm::vec3(1.0F));
    EXPECT_EQ(frame.Telemetry().rays_traced, kPixelLimit);
    white.albedo = {1.5F, -1.0F, std::numeric_limits<float>::quiet_NaN()};
    HybridRtGiFrame clamped(plan, manager, scene, UniformSurface(white));
    EXPECT_EQ(clamped.Evaluate(pixel, sky), glm::vec3(1, 0, 0));
}

TEST_F(HybridRtGiTest, HemisphereStratifiesProjectedDiskAreaAboutReceiverNormal) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    pixel.normal = {0, 5, 0};
    pixel.sample_seed = 12345;
    std::uint32_t hits = 0;
    const auto sample = [&](const ReferenceRayHit& hit, const glm::dvec3& point) {
        EXPECT_EQ(hit.instance, 0U);
        EXPECT_NEAR(glm::length(point), hit.t, 1.0e-10);
        // At unit height cos(theta) = 1/t. Cosine weighting makes sin^2(theta) uniform.
        const double area = 1.0 - 1.0 / (hit.t * hit.t);
        EXPECT_NEAR(area, (static_cast<double>(hits) + 0.5) / kPaths, 1.0e-10);
        ++hits;
        return HybridRtGiSurface{.albedo = glm::vec3(0.0F)};
    };
    HybridRtGiFrame frame(plan, manager, scene, sample);
    EXPECT_EQ(frame.Evaluate(pixel, sky), glm::vec3(0.0F));
    EXPECT_EQ(hits, kPaths);
    EXPECT_EQ(frame.Telemetry().rays_traced, kPaths);
}

TEST_F(HybridRtGiTest, FrameBudgetCoversBothBouncesAndCompletesPartialPixelsWithAmbient) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    sky.coefficients.front() = glm::vec3(1.0F);
    const auto lookup = UniformSurface(white);
    HybridRtGiFrame frame(plan, manager, scene, lookup, kPixelLimit + 1);
    EXPECT_EQ(frame.Telemetry().ray_budget, kPixelLimit + 1);
    EXPECT_EQ(frame.Evaluate(pixel, sky), glm::vec3(1.0F));
    EXPECT_EQ(frame.Telemetry().rays_traced, kPixelLimit);

    pixel.position.z = 1.0;
    const auto partial = frame.Evaluate(pixel, sky);
    // One hit, then ambient for its continuation and all remaining primary samples.
    const float ambient = Ambient().r;
    EXPECT_NEAR(partial.r, ambient + (1.0F - ambient) / (2.0F * kPaths), 1.0e-6F);
    EXPECT_EQ(frame.Telemetry().rays_traced, frame.Telemetry().ray_budget);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, kPaths);
    EXPECT_FALSE(frame.Telemetry().refusal_reason.empty());
    pixel.position.z = 2.0;
    EXPECT_EQ(frame.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(frame.Telemetry().rays_traced, kPixelLimit + 1);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, kPaths + 1);
    EXPECT_FALSE(frame.Telemetry().used_fallback_only);

    HybridRtGiFrame zero(plan, manager, scene, lookup, 0);
    EXPECT_EQ(zero.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(zero.Telemetry().rays_traced, 0U);
    EXPECT_TRUE(zero.Telemetry().used_fallback_only);
    EXPECT_FALSE(zero.Telemetry().refusal_reason.empty());

    HybridRtGiFrame capped(plan, manager, scene, lookup, std::numeric_limits<std::uint32_t>::max());
    EXPECT_EQ(capped.Telemetry().ray_budget, HybridRtGiFrame::kMaxFrameRays);
}

TEST_F(HybridRtGiTest, RasterTiersAndUnsupportedHardwareRefuseTracingEvenWithLiveGeometry) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    auto unsupported = hardware;
    unsupported.has_inline_ray_query = false;
    const auto plans = std::to_array({
        ResolveLightingTier(hardware, LightingTier::Low),
        ResolveLightingTier(hardware, LightingTier::High),
        ResolveLightingTier(unsupported, LightingTier::UltraRt),
    });
    for (const auto& disabled : plans) {
        HybridRtGiFrame frame(disabled, manager, scene, UniformSurface(white));
        EXPECT_EQ(frame.Evaluate(pixel, sky), Ambient());
        EXPECT_EQ(frame.Telemetry().ray_budget, 0U);
        EXPECT_EQ(frame.Telemetry().rays_traced, 0U);
        EXPECT_TRUE(frame.Telemetry().used_fallback_only);
        EXPECT_FALSE(frame.Telemetry().refusal_reason.empty());
        EXPECT_EQ(frame.Telemetry().refusal_reason, disabled.rt_global_illumination.refusal_reason);
    }

    auto independent = plan;
    independent.rt_global_illumination.effective = false;
    HybridRtGiFrame disabled(independent, manager, scene, UniformSurface(white));
    EXPECT_EQ(disabled.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(disabled.Telemetry().rays_traced, 0U);

    AccelerationStructureManager unavailable(off);
    HybridRtGiFrame refused(plan, unavailable, scene, UniformSurface(white));
    EXPECT_EQ(refused.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(refused.Telemetry().ray_budget, 0U);
    EXPECT_EQ(refused.Telemetry().refusal_reason,
              LightingRefusalCodeName(unavailable.RefusalCode()));
}

TEST_F(HybridRtGiTest, SkyEscapesAndUnloadedScenesPreserveRasterAmbient) {
    ASSERT_EQ(manager.CommitTlas(scene, {}), AccelerationUpdate::FullRebuild);
    sky = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(15.0F));
    HybridRtGiFrame frame(plan, manager, scene, UniformSurface(white));
    EXPECT_EQ(frame.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(frame.Telemetry().rays_traced, kPaths);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, kPaths);
    EXPECT_TRUE(frame.Telemetry().used_fallback_only);
    EXPECT_TRUE(frame.Telemetry().refusal_reason.empty());

    ASSERT_EQ(manager.Unload(scene), AccelerationUpdate::EvictOnUnload);
    EXPECT_EQ(frame.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(frame.Telemetry().rays_traced, kPaths);
    EXPECT_FALSE(frame.Telemetry().refusal_reason.empty());
}

TEST_F(HybridRtGiTest, MissingSurfaceCoverageFallsBackWithoutInventingAReflection) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    const auto missing = [](const ReferenceRayHit&, const glm::dvec3&) {
        return std::optional<HybridRtGiSurface>{};
    };
    HybridRtGiFrame frame(plan, manager, scene, missing);
    EXPECT_EQ(frame.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(frame.Telemetry().rays_traced, kPaths);
    EXPECT_EQ(frame.Telemetry().ambient_fallbacks, kPaths);
    EXPECT_TRUE(frame.Telemetry().used_fallback_only);

    HybridRtGiFrame unavailable(plan, manager, scene, {});
    EXPECT_EQ(unavailable.Evaluate(pixel, sky), Ambient());
    EXPECT_EQ(unavailable.Telemetry().rays_traced, 0U);
    EXPECT_FALSE(unavailable.Telemetry().refusal_reason.empty());
}

TEST_F(HybridRtGiTest, ResolvedAmbientControlsShapeTracedAndRasterEnergyOnce) {
    BuildScene(AccelerationGeometry::StreamedTerrain);
    sky.coefficients.front() = glm::vec3(1.0F);
    std::string error;
    constexpr auto document = R"({
        "schema": "luminumbra.look_model.v1",
        "look_model_version": 1,
        "overrides": {"ambient_intensity": 2, "exposure_bias_ev": 3},
        "biome_overrides": {"forest": {"ambient_tint": [0.25, 1, 1.5]}},
        "scene_overrides": {"cabin": {"ambient_intensity": 0.5}}
    })";
    const auto model = LookModel::Parse(document, error);
    if (!model) {
        FAIL() << "model is missing" << ": " << error;
    }
    const auto look = model->Resolve("forest", "cabin");
    const glm::vec3 expected(0.125F, 0.5F, 0.75F);
    const auto tiers = std::to_array({&plan, &off});
    for (const auto* tier : tiers) {
        const auto lookup = UniformSurface(white);
        HybridRtGiFrame neutral(*tier, manager, scene, lookup);
        const auto base = neutral.Evaluate(pixel, sky, LookModel{}.Resolve());
        EXPECT_EQ(base, tier == &plan ? glm::vec3(1.0F) : Ambient());
        HybridRtGiFrame shaped(*tier, manager, scene, lookup);
        EXPECT_EQ(shaped.Evaluate(pixel, sky, look), base * expected);
        EXPECT_EQ(shaped.Telemetry().rays_traced, neutral.Telemetry().rays_traced);
    }
}

} // namespace
