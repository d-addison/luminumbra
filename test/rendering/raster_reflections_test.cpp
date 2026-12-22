#include "luminumbra_client/rendering/RasterReflections.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <glm/common.hpp>
#include <gtest/gtest.h>
#include <limits>

namespace {

using Luminumbra::Rendering::GetReflectionTierPolicy;
using Luminumbra::Rendering::ReflectionQualityTier;
using Luminumbra::Rendering::ReflectionResolveResult;
using Luminumbra::Rendering::ReflectionSampleInput;
using Luminumbra::Rendering::ReflectionSource;
using Luminumbra::Rendering::ReflectionSurfaceKind;
using Luminumbra::Rendering::ReflectionTierPolicy;
using Luminumbra::Rendering::ResolveRasterReflection;
using Luminumbra::Rendering::VerifyReflectionFallbackChain;

constexpr std::array<ReflectionQualityTier, 3> kAllTiers = {
    ReflectionQualityTier::Low,
    ReflectionQualityTier::High,
    ReflectionQualityTier::Ultra,
};

constexpr std::array<ReflectionSurfaceKind, 3> kAllSurfaces = {
    ReflectionSurfaceKind::Water,
    ReflectionSurfaceKind::WetSurface,
    ReflectionSurfaceKind::Glass,
};

ReflectionSampleInput MakeBaseInput(ReflectionSurfaceKind surface_kind) {
    ReflectionSampleInput input;
    input.surface_kind = surface_kind;
    input.roughness = 0.10f;
    input.screen_uv = {0.50f, 0.50f};
    input.ssr_hit = true;
    input.ssr_confidence = 1.0f;
    input.ssr_color = {0.72f, 0.64f, 0.52f};
    input.planar_available = false;
    input.planar_color = {0.28f, 0.48f, 0.68f};
    input.probe_color = {0.18f, 0.30f, 0.46f};
    input.sky_fallback_color = {0.12f, 0.22f, 0.40f};
    input.disable_probe_fallback_for_testing = false;
    return input;
}

void ExpectVec3Near(const glm::vec3& actual, const glm::vec3& expected, float tol = 1.0e-4f) {
    EXPECT_NEAR(actual.r, expected.r, tol);
    EXPECT_NEAR(actual.g, expected.g, tol);
    EXPECT_NEAR(actual.b, expected.b, tol);
}

TEST(RasterReflections, TierPoliciesScaleMonotonicallyAcrossQualityTiers) {
    const ReflectionTierPolicy low = GetReflectionTierPolicy(ReflectionQualityTier::Low);
    const ReflectionTierPolicy high = GetReflectionTierPolicy(ReflectionQualityTier::High);
    const ReflectionTierPolicy ultra = GetReflectionTierPolicy(ReflectionQualityTier::Ultra);

    EXPECT_GT(low.max_trace_steps, 0U);
    EXPECT_LT(low.max_trace_steps, high.max_trace_steps);
    EXPECT_LT(high.max_trace_steps, ultra.max_trace_steps);

    EXPECT_FALSE(low.allow_planar_water);
    EXPECT_TRUE(high.allow_planar_water);
    EXPECT_TRUE(ultra.allow_planar_water);

    EXPECT_GT(low.max_roughness, 0.0f);
    EXPECT_LT(low.max_roughness, high.max_roughness);
    EXPECT_LT(high.max_roughness, ultra.max_roughness);
    EXPECT_LT(ultra.max_roughness, 1.0f);

    EXPECT_GT(low.probe_mip_bias, high.probe_mip_bias);
    EXPECT_GT(high.probe_mip_bias, ultra.probe_mip_bias);
    EXPECT_GE(ultra.probe_mip_bias, 0.0f);

    EXPECT_GT(low.edge_blend_width, high.edge_blend_width);
    EXPECT_GT(high.edge_blend_width, ultra.edge_blend_width);
    EXPECT_GT(ultra.edge_blend_width, 0.0f);
}

TEST(RasterReflections, WaterUsesPlanarOnHighAndUltraAndSsrFallbackOnLow) {
    ReflectionSampleInput water = MakeBaseInput(ReflectionSurfaceKind::Water);
    water.planar_available = true;

    const ReflectionResolveResult low_res =
        ResolveRasterReflection(ReflectionQualityTier::Low, water);
    EXPECT_EQ(low_res.source_used, ReflectionSource::ScreenSpace);
    ExpectVec3Near(low_res.color, water.ssr_color);
    EXPECT_NEAR(low_res.ssr_weight, 1.0f, 1.0e-4f);
    EXPECT_NEAR(low_res.probe_weight, 0.0f, 1.0e-4f);
    EXPECT_FALSE(low_res.fell_back_to_probe);
    EXPECT_FALSE(low_res.is_black_miss);
    EXPECT_TRUE(VerifyReflectionFallbackChain(low_res, water));

    for (const ReflectionQualityTier tier :
         {ReflectionQualityTier::High, ReflectionQualityTier::Ultra}) {
        const ReflectionResolveResult res = ResolveRasterReflection(tier, water);
        EXPECT_EQ(res.source_used, ReflectionSource::Planar);
        ExpectVec3Near(res.color, water.planar_color);
        EXPECT_NEAR(res.ssr_weight, 0.0f, 1.0e-4f);
        EXPECT_NEAR(res.probe_weight, 0.0f, 1.0e-4f);
        EXPECT_FALSE(res.fell_back_to_probe);
        EXPECT_FALSE(res.is_black_miss);
        EXPECT_TRUE(VerifyReflectionFallbackChain(res, water));
    }

    // Empty planar buffer must not produce black when probe/SSR energy exists.
    ReflectionSampleInput zero_planar = water;
    zero_planar.planar_color = {0.0f, 0.0f, 0.0f};
    zero_planar.ssr_hit = false;
    const ReflectionResolveResult recovered =
        ResolveRasterReflection(ReflectionQualityTier::Ultra, zero_planar);
    EXPECT_EQ(recovered.source_used, ReflectionSource::ProbeFallback);
    ExpectVec3Near(recovered.color, zero_planar.probe_color);
    EXPECT_TRUE(recovered.fell_back_to_probe);
    EXPECT_FALSE(recovered.is_black_miss);
    EXPECT_TRUE(VerifyReflectionFallbackChain(recovered, zero_planar));

    // Wet surfaces and glass never select the water planar pass.
    for (const ReflectionSurfaceKind surface :
         {ReflectionSurfaceKind::WetSurface, ReflectionSurfaceKind::Glass}) {
        ReflectionSampleInput input = MakeBaseInput(surface);
        input.planar_available = true;
        const ReflectionResolveResult res =
            ResolveRasterReflection(ReflectionQualityTier::Ultra, input);
        EXPECT_EQ(res.source_used, ReflectionSource::ScreenSpace);
        ExpectVec3Near(res.color, input.ssr_color);
        EXPECT_TRUE(VerifyReflectionFallbackChain(res, input));
    }
}

TEST(RasterReflections, EdgeFadeMaintainsEnergyAndColorContinuityAcrossTiersAndSurfaces) {
    constexpr auto kSweepU = std::to_array<float>(
        {0.50f, 0.80f, 0.85f, 0.89f, 0.92f, 0.94f, 0.96f, 0.975f, 0.985f, 0.99f, 1.00f});

    for (const ReflectionQualityTier tier : kAllTiers) {
        for (const ReflectionSurfaceKind surface : kAllSurfaces) {
            ReflectionSampleInput input = MakeBaseInput(surface);
            input.planar_available = false;

            const glm::vec3 min_bound = glm::min(input.ssr_color, input.probe_color);
            const glm::vec3 max_bound = glm::max(input.ssr_color, input.probe_color);

            float prev_ssr_weight = 1.0f;
            float prev_probe_weight = 0.0f;
            glm::vec3 prev_color = input.ssr_color;

            for (const float u : kSweepU) {
                input.screen_uv = {u, 0.50f};
                const ReflectionResolveResult res = ResolveRasterReflection(tier, input);

                EXPECT_TRUE(VerifyReflectionFallbackChain(res, input));
                EXPECT_FALSE(res.is_black_miss);
                EXPECT_NEAR(res.ssr_weight + res.probe_weight, 1.0f, 1.0e-4f);
                EXPECT_LE(res.ssr_weight, prev_ssr_weight + 1.0e-5f);
                EXPECT_GE(res.probe_weight, prev_probe_weight - 1.0e-5f);

                EXPECT_GE(res.color.r, min_bound.r - 1.0e-4f);
                EXPECT_GE(res.color.g, min_bound.g - 1.0e-4f);
                EXPECT_GE(res.color.b, min_bound.b - 1.0e-4f);
                EXPECT_LE(res.color.r, max_bound.r + 1.0e-4f);
                EXPECT_LE(res.color.g, max_bound.g + 1.0e-4f);
                EXPECT_LE(res.color.b, max_bound.b + 1.0e-4f);

                // Smoothstep transition keeps per-step color change bounded.
                const float delta_r = std::abs(res.color.r - prev_color.r);
                const float delta_g = std::abs(res.color.g - prev_color.g);
                const float delta_b = std::abs(res.color.b - prev_color.b);
                EXPECT_LT(std::max({delta_r, delta_g, delta_b}), 0.30f);

                prev_ssr_weight = res.ssr_weight;
                prev_probe_weight = res.probe_weight;
                prev_color = res.color;
            }

            // At 0.99 UV (border guard band), fallback to probe is complete.
            input.screen_uv = {0.99f, 0.50f};
            const ReflectionResolveResult edge_res = ResolveRasterReflection(tier, input);
            EXPECT_EQ(edge_res.source_used, ReflectionSource::ProbeFallback);
            EXPECT_NEAR(edge_res.ssr_weight, 0.0f, 1.0e-4f);
            EXPECT_NEAR(edge_res.probe_weight, 1.0f, 1.0e-4f);
            EXPECT_TRUE(edge_res.fell_back_to_probe);
            EXPECT_FALSE(edge_res.is_black_miss);
            ExpectVec3Near(edge_res.color, input.probe_color);
            EXPECT_TRUE(VerifyReflectionFallbackChain(edge_res, input));
        }
    }

    // Tighter edge_blend_width on higher tiers retains more SSR inside the blend band.
    ReflectionSampleInput blend_input = MakeBaseInput(ReflectionSurfaceKind::WetSurface);
    blend_input.screen_uv = {0.95f, 0.50f};
    const ReflectionResolveResult low_blend =
        ResolveRasterReflection(ReflectionQualityTier::Low, blend_input);
    const ReflectionResolveResult high_blend =
        ResolveRasterReflection(ReflectionQualityTier::High, blend_input);
    const ReflectionResolveResult ultra_blend =
        ResolveRasterReflection(ReflectionQualityTier::Ultra, blend_input);
    EXPECT_GT(low_blend.ssr_weight, 0.0f);
    EXPECT_LT(low_blend.ssr_weight, high_blend.ssr_weight);
    EXPECT_LT(high_blend.ssr_weight, ultra_blend.ssr_weight);
    EXPECT_LT(ultra_blend.ssr_weight, 1.0f);
    EXPECT_TRUE(low_blend.fell_back_to_probe);
    EXPECT_TRUE(high_blend.fell_back_to_probe);
    EXPECT_TRUE(ultra_blend.fell_back_to_probe);
}

TEST(RasterReflections, ScreenSpaceMissAndBorderUvsFallBackToProbeOrSkyNeverBlack) {
    constexpr std::array<glm::vec2, 6> kBorderUvs = {
        glm::vec2{0.99f, 0.50f},
        glm::vec2{0.01f, 0.50f},
        glm::vec2{0.50f, 0.99f},
        glm::vec2{0.50f, 0.01f},
        glm::vec2{-0.15f, 0.50f},
        glm::vec2{1.10f, 0.50f},
    };

    for (const ReflectionQualityTier tier : kAllTiers) {
        for (const ReflectionSurfaceKind surface : kAllSurfaces) {
            // Direct screen-space miss falls back to probe.
            ReflectionSampleInput miss = MakeBaseInput(surface);
            miss.ssr_hit = false;
            const ReflectionResolveResult probe_res = ResolveRasterReflection(tier, miss);
            EXPECT_EQ(probe_res.source_used, ReflectionSource::ProbeFallback);
            ExpectVec3Near(probe_res.color, miss.probe_color);
            EXPECT_NEAR(probe_res.ssr_weight, 0.0f, 1.0e-4f);
            EXPECT_NEAR(probe_res.probe_weight, 1.0f, 1.0e-4f);
            EXPECT_TRUE(probe_res.fell_back_to_probe);
            EXPECT_FALSE(probe_res.is_black_miss);
            EXPECT_TRUE(VerifyReflectionFallbackChain(probe_res, miss));

            // Absent/zero probe falls back to sky color.
            ReflectionSampleInput sky_only = miss;
            sky_only.probe_color = {0.0f, 0.0f, 0.0f};
            const ReflectionResolveResult sky_res = ResolveRasterReflection(tier, sky_only);
            EXPECT_EQ(sky_res.source_used, ReflectionSource::SkyFallback);
            ExpectVec3Near(sky_res.color, sky_only.sky_fallback_color);
            EXPECT_NEAR(sky_res.ssr_weight, 0.0f, 1.0e-4f);
            EXPECT_NEAR(sky_res.probe_weight, 1.0f, 1.0e-4f);
            EXPECT_TRUE(sky_res.fell_back_to_probe);
            EXPECT_FALSE(sky_res.is_black_miss);
            EXPECT_TRUE(VerifyReflectionFallbackChain(sky_res, sky_only));

            // Border and off-screen UVs fall back to probe even when ssr_hit is true.
            for (const glm::vec2& uv : kBorderUvs) {
                ReflectionSampleInput edge = MakeBaseInput(surface);
                edge.screen_uv = uv;
                const ReflectionResolveResult edge_res = ResolveRasterReflection(tier, edge);
                EXPECT_EQ(edge_res.source_used, ReflectionSource::ProbeFallback);
                ExpectVec3Near(edge_res.color, edge.probe_color);
                EXPECT_TRUE(edge_res.fell_back_to_probe);
                EXPECT_FALSE(edge_res.is_black_miss);
                EXPECT_TRUE(VerifyReflectionFallbackChain(edge_res, edge));
            }
        }
    }

    // Partial confidence smoothly blends SSR and probe energy.
    ReflectionSampleInput partial = MakeBaseInput(ReflectionSurfaceKind::Glass);
    partial.ssr_confidence = 0.40f;
    const ReflectionResolveResult blended =
        ResolveRasterReflection(ReflectionQualityTier::High, partial);
    EXPECT_NEAR(blended.ssr_weight, 0.40f, 1.0e-4f);
    EXPECT_NEAR(blended.probe_weight, 0.60f, 1.0e-4f);
    EXPECT_EQ(blended.source_used, ReflectionSource::ProbeFallback);
    EXPECT_TRUE(blended.fell_back_to_probe);
    EXPECT_FALSE(blended.is_black_miss);
    ExpectVec3Near(blended.color, partial.ssr_color * 0.40f + partial.probe_color * 0.60f);
    EXPECT_TRUE(VerifyReflectionFallbackChain(blended, partial));
}

TEST(RasterReflections, RoughSurfacesAboveTierCutoffSkipSsrDirectlyToProbe) {
    for (const ReflectionQualityTier tier : kAllTiers) {
        const ReflectionTierPolicy policy = GetReflectionTierPolicy(tier);
        for (const ReflectionSurfaceKind surface : kAllSurfaces) {
            ReflectionSampleInput at_cutoff = MakeBaseInput(surface);
            at_cutoff.roughness = policy.max_roughness;
            const ReflectionResolveResult hit_res = ResolveRasterReflection(tier, at_cutoff);
            EXPECT_EQ(hit_res.source_used, ReflectionSource::ScreenSpace);
            EXPECT_NEAR(hit_res.ssr_weight, 1.0f, 1.0e-4f);
            EXPECT_NEAR(hit_res.probe_weight, 0.0f, 1.0e-4f);
            EXPECT_FALSE(hit_res.fell_back_to_probe);
            EXPECT_TRUE(VerifyReflectionFallbackChain(hit_res, at_cutoff));

            ReflectionSampleInput above_cutoff = MakeBaseInput(surface);
            above_cutoff.roughness = policy.max_roughness + 0.02f;
            const ReflectionResolveResult probe_res = ResolveRasterReflection(tier, above_cutoff);
            EXPECT_EQ(probe_res.source_used, ReflectionSource::ProbeFallback);
            EXPECT_NEAR(probe_res.ssr_weight, 0.0f, 1.0e-4f);
            EXPECT_NEAR(probe_res.probe_weight, 1.0f, 1.0e-4f);
            EXPECT_TRUE(probe_res.fell_back_to_probe);
            EXPECT_FALSE(probe_res.is_black_miss);
            ExpectVec3Near(probe_res.color, above_cutoff.probe_color);
            EXPECT_TRUE(VerifyReflectionFallbackChain(probe_res, above_cutoff));
        }
    }

    // Intermediate roughness distinguishes tier cutoffs deterministically.
    ReflectionSampleInput medium_rough = MakeBaseInput(ReflectionSurfaceKind::WetSurface);
    medium_rough.roughness = 0.45f;
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::Low, medium_rough).source_used,
              ReflectionSource::ProbeFallback);
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::High, medium_rough).source_used,
              ReflectionSource::ScreenSpace);
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::Ultra, medium_rough).source_used,
              ReflectionSource::ScreenSpace);

    medium_rough.roughness = 0.65f;
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::Low, medium_rough).source_used,
              ReflectionSource::ProbeFallback);
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::High, medium_rough).source_used,
              ReflectionSource::ProbeFallback);
    EXPECT_EQ(ResolveRasterReflection(ReflectionQualityTier::Ultra, medium_rough).source_used,
              ReflectionSource::ScreenSpace);
}

TEST(RasterReflections, NegativeControlDisabledProbeFallbackOnMissProducesBlackAndFailsVerify) {
    for (const ReflectionQualityTier tier : kAllTiers) {
        for (const ReflectionSurfaceKind surface : kAllSurfaces) {
            ReflectionSampleInput broken = MakeBaseInput(surface);
            broken.ssr_hit = false;
            broken.disable_probe_fallback_for_testing = true;

            const ReflectionResolveResult broken_res = ResolveRasterReflection(tier, broken);
            ExpectVec3Near(broken_res.color, glm::vec3{0.0f, 0.0f, 0.0f});
            EXPECT_TRUE(broken_res.is_black_miss);
            EXPECT_FALSE(broken_res.fell_back_to_probe);
            EXPECT_NEAR(broken_res.probe_weight, 0.0f, 1.0e-4f);
            EXPECT_FALSE(VerifyReflectionFallbackChain(broken_res, broken));

            ReflectionSampleInput fixed = broken;
            fixed.disable_probe_fallback_for_testing = false;
            const ReflectionResolveResult fixed_res = ResolveRasterReflection(tier, fixed);
            ExpectVec3Near(fixed_res.color, fixed.probe_color);
            EXPECT_FALSE(fixed_res.is_black_miss);
            EXPECT_TRUE(fixed_res.fell_back_to_probe);
            EXPECT_NEAR(fixed_res.probe_weight, 1.0f, 1.0e-4f);
            EXPECT_TRUE(VerifyReflectionFallbackChain(fixed_res, fixed));
        }
    }
}

TEST(RasterReflections, NegativeControlDisabledProbeFallbackAtEdgeAndRoughCutoffFailsVerify) {
    // Border UV (0.99) with probe fallback disabled produces black miss and fails verify.
    ReflectionSampleInput edge_broken = MakeBaseInput(ReflectionSurfaceKind::Glass);
    edge_broken.screen_uv = {0.99f, 0.50f};
    edge_broken.disable_probe_fallback_for_testing = true;
    const ReflectionResolveResult edge_broken_res =
        ResolveRasterReflection(ReflectionQualityTier::Ultra, edge_broken);
    ExpectVec3Near(edge_broken_res.color, glm::vec3{0.0f, 0.0f, 0.0f});
    EXPECT_TRUE(edge_broken_res.is_black_miss);
    EXPECT_FALSE(VerifyReflectionFallbackChain(edge_broken_res, edge_broken));

    ReflectionSampleInput edge_fixed = edge_broken;
    edge_fixed.disable_probe_fallback_for_testing = false;
    EXPECT_TRUE(VerifyReflectionFallbackChain(
        ResolveRasterReflection(ReflectionQualityTier::Ultra, edge_fixed), edge_fixed));

    // Partial edge blend (0.95) with probe fallback disabled drops energy and fails verify.
    ReflectionSampleInput blend_broken = MakeBaseInput(ReflectionSurfaceKind::WetSurface);
    blend_broken.screen_uv = {0.95f, 0.50f};
    blend_broken.disable_probe_fallback_for_testing = true;
    const ReflectionResolveResult blend_broken_res =
        ResolveRasterReflection(ReflectionQualityTier::High, blend_broken);
    EXPECT_GT(blend_broken_res.ssr_weight, 0.0f);
    EXPECT_LT(blend_broken_res.ssr_weight, 1.0f);
    EXPECT_NEAR(blend_broken_res.probe_weight, 0.0f, 1.0e-4f);
    EXPECT_FALSE(VerifyReflectionFallbackChain(blend_broken_res, blend_broken));

    ReflectionSampleInput blend_fixed = blend_broken;
    blend_fixed.disable_probe_fallback_for_testing = false;
    EXPECT_TRUE(VerifyReflectionFallbackChain(
        ResolveRasterReflection(ReflectionQualityTier::High, blend_fixed), blend_fixed));

    // Rough surface above cutoff with probe fallback disabled produces black miss and fails verify.
    ReflectionSampleInput rough_broken = MakeBaseInput(ReflectionSurfaceKind::WetSurface);
    rough_broken.roughness = 0.90f;
    rough_broken.disable_probe_fallback_for_testing = true;
    const ReflectionResolveResult rough_broken_res =
        ResolveRasterReflection(ReflectionQualityTier::High, rough_broken);
    ExpectVec3Near(rough_broken_res.color, glm::vec3{0.0f, 0.0f, 0.0f});
    EXPECT_TRUE(rough_broken_res.is_black_miss);
    EXPECT_FALSE(VerifyReflectionFallbackChain(rough_broken_res, rough_broken));

    ReflectionSampleInput rough_fixed = rough_broken;
    rough_fixed.disable_probe_fallback_for_testing = false;
    EXPECT_TRUE(VerifyReflectionFallbackChain(
        ResolveRasterReflection(ReflectionQualityTier::High, rough_fixed), rough_fixed));
}

TEST(RasterReflections, SanitizesNonFiniteInputsAndRejectsCorruptedResults) {
    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    ReflectionSampleInput input = MakeBaseInput(ReflectionSurfaceKind::Glass);
    input.screen_uv = {nan_val, 0.50f};
    input.roughness = nan_val;
    input.ssr_confidence = nan_val;
    input.ssr_color = {nan_val, -1.0f, 0.5f};

    const ReflectionResolveResult res = ResolveRasterReflection(ReflectionQualityTier::High, input);
    EXPECT_EQ(res.source_used, ReflectionSource::ProbeFallback);
    ExpectVec3Near(res.color, input.probe_color);
    EXPECT_TRUE(VerifyReflectionFallbackChain(res, input));

    ReflectionResolveResult nan_result = res;
    nan_result.color.r = nan_val;
    EXPECT_FALSE(VerifyReflectionFallbackChain(nan_result, input));

    ReflectionResolveResult neg_result = res;
    neg_result.color.g = -0.05f;
    EXPECT_FALSE(VerifyReflectionFallbackChain(neg_result, input));

    ReflectionResolveResult bad_weight = res;
    bad_weight.probe_weight = 1.5f;
    EXPECT_FALSE(VerifyReflectionFallbackChain(bad_weight, input));

    // Zero probe and zero sky is permitted when no fallback energy exists in the scene.
    ReflectionSampleInput dark_scene = MakeBaseInput(ReflectionSurfaceKind::WetSurface);
    dark_scene.ssr_hit = false;
    dark_scene.probe_color = {0.0f, 0.0f, 0.0f};
    dark_scene.sky_fallback_color = {0.0f, 0.0f, 0.0f};
    const ReflectionResolveResult dark_res =
        ResolveRasterReflection(ReflectionQualityTier::Low, dark_scene);
    ExpectVec3Near(dark_res.color, glm::vec3{0.0f, 0.0f, 0.0f});
    EXPECT_TRUE(VerifyReflectionFallbackChain(dark_res, dark_scene));
}

} // namespace
