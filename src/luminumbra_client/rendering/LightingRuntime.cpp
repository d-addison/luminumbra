#include "rendering/LightingRuntime.h"

#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>

namespace Luminumbra::Rendering {
namespace {
using Code = LightingRefusalCode;

template<typename T>
void Refuse(LightingSetting<T>& setting, T effective, Code code, std::string_view reason) {
    setting.effective = effective;
    setting.applied = false;
    setting.refusal_code = code;
    setting.refusal_reason = reason;
}

// Keep a hardware refusal when there is one. It is the more useful reason.
template<typename T>
void RefuseMissing(LightingSetting<T>& setting, T effective, std::string_view reason) {
    if (setting.effective != effective)
        Refuse(setting, effective, Code::RendererFeatureMissing, reason);
}

RuntimeLighting::Rgb Narrow(const LookRgb& color) {
    return {
        static_cast<float>(color[0]), static_cast<float>(color[1]), static_cast<float>(color[2])};
}

} // namespace

ResolvedRuntimeLighting ResolveRuntimeLighting(const LightingCapabilities& caps,
                                               const LightingSettings& settings,
                                               const LightingOverrides& scene,
                                               const LookParameters& look,
                                               const RendererLightingState& renderer) {
    // An unset bloom request means the shipped strength, not the plan's default.
    auto host = settings;
    if (!host.overrides.bloom_intensity)
        host.overrides.bloom_intensity = renderer.bloom ? renderer.bloom_intensity : 0.0f;

    ResolvedRuntimeLighting result{{}, ResolveLightingSettings(caps, host, scene)};
    auto& report = result.report;
    auto& values = result.values;

    // Drawn on every tier, so only an explicit request turns them off.
    values.cascaded_shadows = report.cascaded_shadows.effective;
    values.screen_space_ao = report.screen_space_ao.effective;
    // Apart from the tier below, which also needs what this renderer lacks.
    if (!renderer.local_shadows)
        RefuseMissing(
            report.local_shadows, false, "Point lights cast no shadows in this renderer.");
    values.local_shadows = report.local_shadows.effective;
    RefuseMissing(report.screen_space_reflections,
                  false,
                  "Screen-space reflections are drawn on water only.");
    RefuseMissing(report.rt_shadows, false, "This renderer has no ray-tracing passes.");
    RefuseMissing(report.rt_reflections, false, "This renderer has no ray-tracing passes.");
    RefuseMissing(report.rt_global_illumination, false, "This renderer has no ray-tracing passes.");
    RefuseMissing(
        report.denoiser, LightingDenoiser::Off, "This renderer has no ray-tracing passes.");
    if (report.tier.effective != LightingTierPreset::Low)
        Refuse(report.tier,
               LightingTierPreset::Low,
               Code::RendererFeatureMissing,
               "This renderer has no local shadows or opaque screen-space reflections.");

    // The froxel pass runs on every supported device, so only the request and
    // the user's quality setting decide. The tier's memory floor does not.
    auto& volumetrics = report.volumetric_lighting;
    values.volumetric_lighting =
        volumetrics.requested && settings.preset != LightingTierPreset::Low;
    const bool drawn = values.volumetric_lighting && renderer.volumetric_lighting;
    if (volumetrics.requested == drawn)
        volumetrics = {.requested = drawn, .effective = drawn, .applied = true};
    else if (values.volumetric_lighting)
        Refuse(volumetrics,
               false,
               Code::DisabledByGraphicsSettings,
               "Volumetric lighting is off in the graphics settings.");

    auto& bloom = report.bloom_intensity;
    if (bloom.refusal_code == Code::InvalidValue)
        bloom.effective = renderer.bloom_intensity; // the shipped strength, as if unset
    if (!renderer.bloom && bloom.effective != 0.0f)
        Refuse(bloom,
               0.0f,
               Code::DisabledByGraphicsSettings,
               "Bloom is off in the graphics settings.");
    values.bloom_intensity = bloom.effective;

    const auto look_shadow = Narrow(look.shadow_tint);
    const auto look_ambient = Narrow(look.ambient_tint);
    const float ambient =
        static_cast<float>(look.ambient_intensity) * (1.0f + report.shadow_fill.effective);
    for (std::size_t i = 0; i < 3; ++i) {
        values.shadow_tint.at(i) = look_shadow.at(i) * report.shadow_tint.effective.at(i);
        values.ambient.at(i) = look_ambient.at(i) * ambient;
    }
    values.exposure_scale =
        std::exp2(static_cast<float>(look.exposure_bias_ev) + report.exposure_bias.effective);
    values.contrast = static_cast<float>(look.contrast) * report.contrast.effective;
    values.scatter_scale = report.atmospheric_scatter_scale.effective;
    values.tone_curve = static_cast<float>(look.tone_curve);
    values.ramp_low = Narrow(look.color_ramp_low);
    values.ramp_high = Narrow(look.color_ramp_high);
    values.quantization = static_cast<float>(look.quantization);
    values.banding = static_cast<float>(look.banding);
    return result;
}

LightAndEffectLimits RendererSubmissionLimits(LightAndEffectLimits host) {
    for (std::size_t kind = 0; kind < LightAndEffectLimits::kKinds; ++kind) {
        if (kind != static_cast<std::size_t>(LightAndEffectKind::Point))
            host.disabled.at(kind) = true;
    }
    // Mods get no shadow maps: refuse a caster instead of drawing it unshadowed.
    host.frame.shadow_casters = 0;
    // The host's own fires only ask. Those that get no shadow are still drawn.
    host.host_shadow_casters = 8;
    return host;
}

} // namespace Luminumbra::Rendering
