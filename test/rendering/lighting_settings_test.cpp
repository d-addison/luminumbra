#include "rendering/LightingCapabilities.h"
#include "rendering/LightingSettings.h"
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>

namespace {
using namespace Luminumbra::Rendering;
using Code = LightingRefusalCode;
using Tier = LightingTierPreset;
using Denoiser = LightingDenoiser;

LightingCapabilities RasterLow() {
    return {.hardware = {.vendor = GpuVendor::Intel, .vram_mib = 4096, .supports_compute = true}};
}

LightingCapabilities RasterHigh() {
    return {.hardware = {.vendor = GpuVendor::Amd, .vram_mib = 8192, .supports_compute = true}};
}

LightingCapabilities HybridRt() {
    auto caps = RasterHigh();
    caps.hardware.has_acceleration_structures = true;
    caps.hardware.has_inline_ray_query = true;
    caps.nrd = true;
    return caps;
}

LightingCapabilities UltraRtWithDlssRr() {
    auto caps = HybridRt();
    caps.hardware.vendor = GpuVendor::Nvidia;
    caps.dlss_rr = true;
    return caps;
}

template<typename T>
bool Matches(const LightingSetting<T>& setting,
             T requested,
             T effective,
             Code code = Code::None,
             std::string_view reason = {}) {
    return setting.requested == requested && setting.effective == effective &&
           setting.applied == (requested == effective) && setting.refusal_code == code &&
           setting.refusal_reason == reason;
}

constexpr std::string_view kNoRt =
    "missing_acceleration_structures: GPU lacks hardware ray-tracing acceleration structures.; "
    "missing_ray_execution: GPU lacks both inline ray query and ray-tracing pipelines.";
constexpr std::string_view kNoHigh =
    "insufficient_vram_for_high_tier: 4096 MiB VRAM is below the 6144 MiB High-tier minimum.";
constexpr std::string_view kNoRr = "DLSS Ray Reconstruction is unavailable on this device.";

void CheckPreset(const LightingCapabilities& caps,
                 Tier preset,
                 Tier tier,
                 Denoiser denoiser,
                 std::string_view rt_reason = {}) {
    SCOPED_TRACE(LightingTierName(preset));
    SCOPED_TRACE(caps.hardware.vram_mib);
    SCOPED_TRACE(GpuVendorName(caps.hardware.vendor));
    const auto report = ResolveLightingSettings(caps, {.preset = preset});
    const bool wants_rt = preset == Tier::UltraRt;
    const bool wants_high = preset != Tier::Low;
    const bool rt = tier == Tier::UltraRt;
    const bool high = tier != Tier::Low;
    const auto rt_code = wants_rt && !rt ? Code::MissingAccelerationStructures : Code::None;
    const auto high_code = wants_high && !high ? Code::InsufficientVramForHighTier : Code::None;
    const auto high_reason = wants_high && !high ? kNoHigh : std::string_view{};
    std::string tier_reason(rt_reason);
    if (!high_reason.empty()) {
        if (!tier_reason.empty()) {
            tier_reason += "; ";
        }
        tier_reason += high_reason;
    }
    EXPECT_TRUE(Matches(report.tier, preset, tier, wants_rt ? rt_code : high_code, tier_reason));
    EXPECT_TRUE(Matches(report.cascaded_shadows, true, true));
    EXPECT_TRUE(Matches(report.screen_space_ao, true, true));
    EXPECT_TRUE(Matches(report.local_shadows, wants_high, high, high_code, high_reason));
    EXPECT_TRUE(Matches(report.screen_space_reflections, wants_high, high, high_code, high_reason));
    EXPECT_TRUE(Matches(report.volumetric_lighting, wants_high, high, high_code, high_reason));
    EXPECT_TRUE(Matches(report.rt_shadows, wants_rt, rt, rt_code, rt_reason));
    EXPECT_TRUE(Matches(report.rt_reflections, wants_rt, rt, rt_code, rt_reason));
    EXPECT_TRUE(Matches(report.rt_global_illumination, wants_rt, rt, rt_code, rt_reason));
    const bool fallback = denoiser == Denoiser::Nrd;
    EXPECT_TRUE(Matches(report.denoiser,
                        wants_rt ? Denoiser::DlssRr : Denoiser::Off,
                        denoiser,
                        fallback ? Code::MissingDlssRr : rt_code,
                        fallback ? kNoRr : rt_reason));
    EXPECT_TRUE(Matches(report.exposure_bias, 0.0f, 0.0f));
    EXPECT_TRUE(Matches(report.contrast, 1.0f, 1.0f));
    const ShadowTint neutral{1.0f, 1.0f, 1.0f};
    EXPECT_TRUE(Matches(report.shadow_tint, neutral, neutral));
    EXPECT_TRUE(Matches(report.shadow_fill, 0.0f, 0.0f));
    EXPECT_TRUE(Matches(report.atmospheric_scatter_scale, 1.0f, 1.0f));
    EXPECT_TRUE(Matches(report.bloom_intensity, 0.1f, 0.1f));
}

TEST(LightingSettingsContract, EverySettingAcrossPresetsAndScriptedDevices) {
    const auto devices =
        std::to_array({RasterLow(), RasterHigh(), HybridRt(), UltraRtWithDlssRr()});
    for (const auto& device : devices) {
        CheckPreset(device, Tier::Low, Tier::Low, Denoiser::Off);
    }
    CheckPreset(RasterLow(), Tier::High, Tier::Low, Denoiser::Off);
    CheckPreset(RasterHigh(), Tier::High, Tier::High, Denoiser::Off);
    CheckPreset(HybridRt(), Tier::High, Tier::High, Denoiser::Off);
    CheckPreset(UltraRtWithDlssRr(), Tier::High, Tier::High, Denoiser::Off);
    CheckPreset(
        RasterLow(),
        Tier::UltraRt,
        Tier::Low,
        Denoiser::Off,
        std::string(kNoRt) +
            "; insufficient_vram_for_rt: 4096 MiB VRAM is below the 8192 MiB Ultra-RT minimum.");
    CheckPreset(RasterHigh(), Tier::UltraRt, Tier::High, Denoiser::Off, kNoRt);
    CheckPreset(HybridRt(), Tier::UltraRt, Tier::UltraRt, Denoiser::Nrd);
    CheckPreset(UltraRtWithDlssRr(), Tier::UltraRt, Tier::UltraRt, Denoiser::DlssRr);
}

TEST(LightingSettingsContract, RejectsClaimThatRefusedRequestWasApplied) {
    auto report = ResolveLightingSettings(RasterHigh(), {.preset = Tier::UltraRt});
    const auto truthful = [&] {
        return Matches(report.rt_shadows, true, false, Code::MissingAccelerationStructures, kNoRt);
    };
    ASSERT_TRUE(truthful());
    report.rt_shadows.effective = report.rt_shadows.requested;
    EXPECT_FALSE(truthful());
    report.rt_shadows.applied = true;
    EXPECT_FALSE(truthful());
}

TEST(LightingSettingsContract, SceneOverridesAreSparseBoundedAndLocal) {
    const LightingSettings settings{.preset = Tier::High, .overrides = {.contrast = 1.2f}};
    const auto caps = UltraRtWithDlssRr();
    const ShadowTint blue{0.3f, 0.5f, 1.0f};
    const auto report = ResolveLightingSettings(caps,
                                                settings,
                                                {.local_shadows = false,
                                                 .rt_reflections = true,
                                                 .exposure_bias = -1.0f,
                                                 .shadow_tint = blue,
                                                 .shadow_fill = 0.2f,
                                                 .atmospheric_scatter_scale = 1.4f,
                                                 .bloom_intensity = 9.0f});
    EXPECT_TRUE(Matches(report.local_shadows, false, false));
    EXPECT_TRUE(Matches(report.rt_reflections,
                        true,
                        false,
                        Code::TierDoesNotRequestEffect,
                        "Ray tracing requires the Ultra-RT preset."));
    EXPECT_TRUE(Matches(report.exposure_bias, -1.0f, -1.0f));
    EXPECT_TRUE(Matches(report.contrast, 1.2f, 1.2f));
    EXPECT_TRUE(Matches(report.shadow_tint, blue, blue));
    EXPECT_TRUE(Matches(report.shadow_fill, 0.2f, 0.2f));
    EXPECT_TRUE(Matches(report.atmospheric_scatter_scale, 1.4f, 1.4f));
    EXPECT_TRUE(Matches(report.bloom_intensity,
                        9.0f,
                        4.0f,
                        Code::OutOfRange,
                        "Value exceeds the supported range."));
    const auto after = ResolveLightingSettings(caps, settings);
    EXPECT_TRUE(Matches(after.local_shadows, true, true));
    EXPECT_TRUE(Matches(after.rt_reflections, false, false));
    EXPECT_TRUE(Matches(after.bloom_intensity, 0.1f, 0.1f));
    EXPECT_TRUE(Matches(after.denoiser, Denoiser::Off, Denoiser::Off));
}

TEST(LightingSettingsContract, LowAndUnavailableEffectsCannotBeOverstated) {
    const auto low =
        ResolveLightingSettings(HybridRt(), {.preset = Tier::Low}, {.volumetric_lighting = true});
    EXPECT_TRUE(Matches(low.tier, Tier::Low, Tier::Low));
    EXPECT_TRUE(Matches(low.screen_space_reflections, false, false));
    EXPECT_TRUE(Matches(low.local_shadows, false, false));
    EXPECT_TRUE(Matches(low.volumetric_lighting,
                        true,
                        false,
                        Code::TierDoesNotRequestEffect,
                        "This feature requires High or Ultra-RT."));
    auto caps = HybridRt();
    caps.nrd = false;
    const auto raster = ResolveLightingSettings(caps, {.preset = Tier::UltraRt});
    EXPECT_TRUE(Matches(raster.tier,
                        Tier::UltraRt,
                        Tier::High,
                        Code::MissingDenoiser,
                        "No compatible ray denoiser is available."));
    EXPECT_EQ(raster.rt_shadows.refusal_code, Code::MissingDenoiser);
    EXPECT_FALSE(raster.rt_shadows.effective);
    EXPECT_TRUE(raster.local_shadows.effective);
    EXPECT_EQ(raster.denoiser.effective, Denoiser::Off);
    caps.force_rt_off = true;
    EXPECT_EQ(ResolveLightingSettings(caps, {.preset = Tier::UltraRt}).tier.refusal_code,
              Code::ForcedRtOff);
    caps.hardware.supports_compute = false;
    const auto high = ResolveLightingSettings(
        caps, {.preset = Tier::High}, {.contrast = std::numeric_limits<float>::quiet_NaN()});
    EXPECT_EQ(high.volumetric_lighting.refusal_code, Code::MissingComputeSupport);
    EXPECT_FALSE(high.contrast.applied);
    EXPECT_EQ(high.contrast.effective, 1.0f);
    EXPECT_EQ(high.contrast.refusal_code, Code::InvalidValue);
}

TEST(LightingSettingsContract, RayOverridesRequireAnActiveSignalAndCompatibleDenoiser) {
    const LightingSettings settings{.preset = Tier::UltraRt};
    auto caps = UltraRtWithDlssRr();
    caps.nrd = false;
    const auto nrd = ResolveLightingSettings(caps, settings, {.denoiser = Denoiser::Nrd});
    EXPECT_TRUE(Matches(nrd.denoiser,
                        Denoiser::Nrd,
                        Denoiser::Off,
                        Code::MissingNrd,
                        "NRD is unavailable on this device."));
    EXPECT_FALSE(nrd.rt_reflections.effective);
    EXPECT_TRUE(nrd.screen_space_reflections.effective);
    const auto partial = ResolveLightingSettings(caps, settings, {.rt_shadows = false});
    EXPECT_TRUE(Matches(partial.rt_shadows, false, false));
    EXPECT_TRUE(Matches(partial.rt_reflections, true, true));
    EXPECT_TRUE(Matches(partial.denoiser, Denoiser::DlssRr, Denoiser::DlssRr));
    const auto off = ResolveLightingSettings(
        caps,
        settings,
        {.rt_shadows = false, .rt_reflections = false, .rt_global_illumination = false});
    EXPECT_TRUE(Matches(off.denoiser,
                        Denoiser::DlssRr,
                        Denoiser::Off,
                        Code::NoRaySignals,
                        "No ray effects are enabled."));
    EXPECT_EQ(off.tier.effective, Tier::High);
}

TEST(LightingSettingsContract, AdmissionUsesEffectiveSettingsAndPreservesHostRestrictions) {
    const auto report = ResolveLightingSettings(RasterLow(), {.preset = Tier::UltraRt});
    LightAndEffectLimits host;
    host.disabled.at(static_cast<std::size_t>(LightAndEffectKind::Particle)) = true;
    LightAndEffectSubmissionQueue queue(LightingSubmissionLimits(report, host));
    const auto submit = queue.for_mod(5);
    EXPECT_EQ(submit({.kind = LightAndEffectKind::VolumetricFog}), RejectionReason::Disallowed);
    EXPECT_EQ(submit({.kind = LightAndEffectKind::Particle}), RejectionReason::Disallowed);
    EXPECT_EQ(submit({.casts_shadow = true}), RejectionReason::FrameShadows);
    EXPECT_EQ(submit({}), RejectionReason::None);
}
} // namespace
