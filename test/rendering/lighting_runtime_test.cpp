#include "rendering/LightingReport.h"
#include "rendering/LightingRuntime.h"
#include "rendering/SubmittedLights.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

namespace Luminumbra::Rendering {
namespace {
using Code = LightingRefusalCode;
using Tier = LightingTierPreset;

constexpr RendererLightingState kShipped{.bloom = true, .volumetric_lighting = true};

std::vector<LightingCapabilities> CapabilitySets() {
    HardwareCapabilities strong{.vendor = GpuVendor::Nvidia,
                                .vram_mib = 16384,
                                .has_acceleration_structures = true,
                                .has_inline_ray_query = true,
                                .has_ray_pipelines = true,
                                .supports_compute = true};
    auto small = strong;
    small.vram_mib = 4096;
    return {{},
            {.hardware = GlLightingHardware("Mesa", true, std::nullopt)},
            {.hardware = GlLightingHardware("NVIDIA Corporation", false, 12ull << 30)},
            {.hardware = small, .nrd = true},
            {.hardware = strong, .nrd = true, .dlss_rr = true},
            {.hardware = strong, .nrd = true, .dlss_rr = true, .force_rt_off = true}};
}

ResolvedRuntimeLighting Resolve(const LightingOverrides& scene,
                                const RendererLightingState& state = kShipped,
                                Tier preset = Tier::High,
                                const LookParameters& look = {}) {
    return ResolveRuntimeLighting(CapabilitySets()[2], {.preset = preset}, scene, look, state);
}

TEST(LightingRuntime, NoRequestLeavesTheShippedPicture) {
    for (const auto& caps : CapabilitySets()) {
        const auto resolved = ResolveRuntimeLighting(caps, {}, {}, {}, kShipped);
        EXPECT_EQ(resolved.values, RuntimeLighting{});
        EXPECT_FALSE(resolved.values.has_display_look());
        EXPECT_TRUE(resolved.report.bloom_intensity.applied);
        EXPECT_FLOAT_EQ(resolved.report.bloom_intensity.effective, kShipped.bloom_intensity);
    }
}

// The plan can promise a feature the device supports. The report may only name
// what the passes draw, on every device, preset and graphics setting.
TEST(LightingRuntime, ReportNeverClaimsWhatThePassesDoNotDraw) {
    for (const auto& caps : CapabilitySets()) {
        for (const auto preset : {Tier::Low, Tier::High, Tier::UltraRt}) {
            for (const auto state : {kShipped, RendererLightingState{}}) {
                for (const bool ask : {false, true}) {
                    const LightingOverrides scene{.cascaded_shadows = ask,
                                                  .screen_space_ao = ask,
                                                  .local_shadows = ask,
                                                  .screen_space_reflections = ask,
                                                  .volumetric_lighting = ask,
                                                  .rt_shadows = ask,
                                                  .rt_reflections = ask,
                                                  .rt_global_illumination = ask,
                                                  .denoiser = ask ? LightingDenoiser::DlssRr
                                                                  : LightingDenoiser::Off,
                                                  .bloom_intensity = ask ? 1.0f : 0.0f};
                    const auto [values, report] =
                        ResolveRuntimeLighting(caps, {.preset = preset}, scene, {}, state);
                    EXPECT_EQ(report.tier.effective, Tier::Low);
                    EXPECT_EQ(report.cascaded_shadows.effective, ask);
                    EXPECT_EQ(report.screen_space_ao.effective, ask);
                    EXPECT_EQ(values.cascaded_shadows, ask);
                    EXPECT_EQ(values.screen_space_ao, ask);
                    EXPECT_FALSE(report.local_shadows.effective);
                    EXPECT_FALSE(report.screen_space_reflections.effective);
                    EXPECT_FALSE(report.rt_shadows.effective);
                    EXPECT_FALSE(report.rt_reflections.effective);
                    EXPECT_FALSE(report.rt_global_illumination.effective);
                    EXPECT_EQ(report.denoiser.effective, LightingDenoiser::Off);
                    EXPECT_EQ(report.volumetric_lighting.effective,
                              values.volumetric_lighting && state.volumetric_lighting);
                    EXPECT_EQ(report.bloom_intensity.effective, values.bloom_intensity);
                    if (!state.bloom) {
                        EXPECT_EQ(values.bloom_intensity, 0.0f);
                    }
                    for (const auto& entry : DescribeLighting(report)) {
                        SCOPED_TRACE(entry.name);
                        EXPECT_EQ(entry.applied, entry.requested == entry.effective);
                        EXPECT_EQ(entry.applied, entry.refusal == "none");
                        EXPECT_EQ(entry.applied, entry.reason.empty());
                    }
                }
            }
        }
    }
}

TEST(LightingRuntime, DirectionControlsReachThePasses) {
    const auto resolved = Resolve({.exposure_bias = -1.0f,
                                   .contrast = 1.5f,
                                   .shadow_tint = ShadowTint{0.5f, 0.75f, 1.0f},
                                   .shadow_fill = 0.5f,
                                   .atmospheric_scatter_scale = 2.0f,
                                   .bloom_intensity = 0.3f});
    const auto& values = resolved.values;
    EXPECT_FLOAT_EQ(values.exposure_scale, 0.5f);
    EXPECT_FLOAT_EQ(values.contrast, 1.5f);
    EXPECT_EQ(values.shadow_tint, (RuntimeLighting::Rgb{0.5f, 0.75f, 1.0f}));
    EXPECT_EQ(values.ambient, (RuntimeLighting::Rgb{1.5f, 1.5f, 1.5f}));
    EXPECT_FLOAT_EQ(values.scatter_scale, 2.0f);
    EXPECT_FLOAT_EQ(values.bloom_intensity, 0.3f);

    // Clamped and invalid requests: the pass value is the reported one.
    const auto bad =
        Resolve({.contrast = 9.0f, .bloom_intensity = std::numeric_limits<float>::quiet_NaN()});
    EXPECT_FLOAT_EQ(bad.values.contrast, 2.0f);
    EXPECT_EQ(bad.report.contrast.refusal_code, Code::OutOfRange);
    EXPECT_FLOAT_EQ(bad.values.bloom_intensity, kShipped.bloom_intensity);
    EXPECT_FLOAT_EQ(bad.report.bloom_intensity.effective, kShipped.bloom_intensity);
    EXPECT_EQ(bad.report.bloom_intensity.refusal_code, Code::InvalidValue);
}

TEST(LightingRuntime, GraphicsSettingsKeepTheLastWord) {
    const auto off = Resolve({.volumetric_lighting = true, .bloom_intensity = 1.0f}, {});
    EXPECT_EQ(off.report.volumetric_lighting.refusal_code, Code::DisabledByGraphicsSettings);
    EXPECT_EQ(off.report.bloom_intensity.refusal_code, Code::DisabledByGraphicsSettings);
    EXPECT_FLOAT_EQ(off.values.bloom_intensity, 0.0f);

    EXPECT_FALSE(Resolve({.volumetric_lighting = false}).values.volumetric_lighting);
    EXPECT_FALSE(Resolve({}, kShipped, Tier::Low).values.volumetric_lighting);
}

TEST(LightingRuntime, LookIsTheBaseLayerUnderSettings) {
    LookParameters look;
    look.exposure_bias_ev = 1.0;
    look.contrast = 1.2;
    look.shadow_tint = {0.9, 1.0, 1.1};
    look.ambient_tint = {0.5, 1.0, 1.0};
    look.ambient_intensity = 2.0;
    look.tone_curve = 0.85;
    look.quantization = 0.5;
    const auto values =
        Resolve({.exposure_bias = 1.0f, .contrast = 0.5f}, kShipped, Tier::High, look).values;
    EXPECT_FLOAT_EQ(values.exposure_scale, 4.0f);
    EXPECT_FLOAT_EQ(values.contrast, 0.6f);
    EXPECT_FLOAT_EQ(values.shadow_tint[2], 1.1f);
    EXPECT_EQ(values.ambient, (RuntimeLighting::Rgb{1.0f, 2.0f, 2.0f}));
    EXPECT_FLOAT_EQ(values.tone_curve, 0.85f);
    EXPECT_FLOAT_EQ(values.quantization, 0.5f);
    EXPECT_TRUE(values.has_display_look());
}

TEST(LightingRuntime, LocalShadowsFollowTheTierPlan) {
    auto state = kShipped;
    state.local_shadows = true;
    const auto high = Resolve({}, state);
    EXPECT_TRUE(high.values.local_shadows);
    EXPECT_TRUE(high.report.local_shadows.applied);
    // The tier as a whole still needs reflections that this renderer does not draw.
    EXPECT_EQ(high.report.tier.effective, Tier::Low);

    const auto low = Resolve({}, state, Tier::Low);
    EXPECT_FALSE(low.values.local_shadows);
    EXPECT_FALSE(low.report.local_shadows.effective);
    EXPECT_FALSE(Resolve({.local_shadows = false}, state).values.local_shadows);
    EXPECT_FALSE(Resolve({.local_shadows = true}, state, Tier::Low).values.local_shadows);

    // Too little memory for the tier: refused with the reason of the plan.
    const auto poor = ResolveRuntimeLighting(CapabilitySets()[3], {}, {}, {}, state);
    EXPECT_FALSE(poor.values.local_shadows);
    EXPECT_FALSE(poor.report.local_shadows.refusal_reason.empty());

    const auto missing = Resolve({});
    EXPECT_FALSE(missing.values.local_shadows);
    EXPECT_EQ(missing.report.local_shadows.refusal_code, Code::RendererFeatureMissing);
}

TEST(LightingRuntime, OnlyTheHostsLightsMayCastShadows) {
    LightAndEffectSubmissionQueue queue(RendererSubmissionLimits());
    const auto submit = queue.for_mod(0);
    LightAndEffectRequest fire{.source_id = 1, .radius_m = 6.0f, .casts_shadow = true};
    for (fire.source_id = 1; fire.source_id <= 8; ++fire.source_id)
        ASSERT_EQ(submit(fire), RejectionReason::None) << fire.source_id;
    EXPECT_EQ(submit(fire), RejectionReason::FrameShadows);
    EXPECT_EQ(queue.for_mod(3)(fire), RejectionReason::FrameShadows);
    fire.casts_shadow = false;
    EXPECT_EQ(submit(fire), RejectionReason::None);

    std::vector<PointLightCandidate> candidates;
    AppendSubmittedLights(queue.accepted(), glm::vec3(0.0f), candidates);
    ASSERT_EQ(candidates.size(), 9u);
    EXPECT_TRUE(candidates[0].light.casts_shadow);
    EXPECT_EQ(candidates[1].light.source_id, 2u);
    EXPECT_FALSE(candidates[8].light.casts_shadow);
    queue.reset_frame();
    fire.casts_shadow = true;
    EXPECT_EQ(submit(fire), RejectionReason::None);
}

TEST(LightingRuntime, SubmissionsAreDrawnOrRefused) {
    LightAndEffectSubmissionQueue queue(RendererSubmissionLimits());
    const auto submit = queue.for_mod(3);
    const LightAndEffectRequest lamp{.position = {3.0f, 0.0f, 4.0f},
                                     .color = {1.0f, 0.5f, 0.25f},
                                     .radius_m = 6.0f,
                                     .intensity = 2.0f};
    EXPECT_EQ(submit(lamp), RejectionReason::None);
    auto caster = lamp;
    caster.casts_shadow = true;
    EXPECT_EQ(submit(caster), RejectionReason::FrameShadows);
    for (std::size_t kind = 1; kind < LightAndEffectLimits::kKinds; ++kind) {
        auto other = lamp;
        other.kind = static_cast<LightAndEffectKind>(kind);
        EXPECT_EQ(submit(other), RejectionReason::Disallowed) << kind;
    }

    std::vector<PointLightCandidate> candidates;
    AppendSubmittedLights(queue.accepted(), glm::vec3(0.0f), candidates);
    ASSERT_EQ(candidates.size(), 1u);
    EXPECT_FLOAT_EQ(candidates[0].d2, 25.0f);
    std::vector<PointLight> drawn;
    GatherFramePointLights(candidates, {}, drawn);
    ASSERT_EQ(drawn.size(), 1u);
    EXPECT_EQ(drawn[0].position, glm::vec3(3.0f, 0.0f, 4.0f));
    EXPECT_EQ(drawn[0].color, glm::vec3(1.0f, 0.5f, 0.25f));
    EXPECT_FLOAT_EQ(drawn[0].radius, 6.0f);
    EXPECT_FLOAT_EQ(drawn[0].intensity, 2.0f);
}

TEST(LightingRuntime, ReportTextFitsACaptureManifest) {
    const auto all = Resolve({.cascaded_shadows = false,
                              .screen_space_ao = false,
                              .rt_shadows = true,
                              .rt_reflections = true,
                              .rt_global_illumination = true,
                              .denoiser = LightingDenoiser::Nrd,
                              .exposure_bias = 99.0f,
                              .contrast = 99.0f,
                              .shadow_tint = ShadowTint{9.0f, 9.0f, 9.0f},
                              .shadow_fill = 99.0f,
                              .atmospheric_scatter_scale = 99.0f,
                              .bloom_intensity = 99.0f},
                             {});
    EXPECT_EQ(DescribeLighting(all.report).size(), 16u);
    const auto refused = RefusedLightingNames(all.report);
    EXPECT_TRUE(refused.starts_with("tier,"));
    EXPECT_NE(refused.find("rt_shadows"), std::string::npos);
    EXPECT_EQ(refused.find("cascaded_shadows"), std::string::npos);
    EXPECT_LE(refused.size(), 256u);
    EXPECT_LE(DescribeSceneValues(all.values).size(), 256u);
    EXPECT_LE(DescribeLookValues(all.values).size(), 256u);
}

TEST(LightingRuntime, PresetNamesAndHardwareAreRead) {
    EXPECT_EQ(ParseLightingPreset("ultra-rt"), Tier::UltraRt);
    EXPECT_FALSE(ParseLightingPreset("ultra"));
    EXPECT_EQ(GlLightingHardware("ATI Technologies Inc.", false, {}).vendor, GpuVendor::Amd);
    EXPECT_EQ(GlLightingHardware("NVIDIA Corporation", false, 8ull << 30).vram_mib, 8192u);
    EXPECT_FALSE(GlLightingHardware("Intel", false, {}).has_rt_execution());
}

} // namespace
} // namespace Luminumbra::Rendering
