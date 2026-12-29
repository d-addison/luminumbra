#include "rendering/LightingSettings.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {
namespace {
using Code = LightingRefusalCode;
using Tier = LightingTierPreset;
using Denoiser = LightingDenoiser;

template<typename T>
LightingSetting<T> Applied(T value) {
    return {.requested = value, .effective = value, .applied = true};
}

template<typename T>
LightingSetting<T> Refused(T requested, T effective, Code code, std::string_view message) {
    return {requested, effective, false, code, std::string(message)};
}

constexpr ShadowTint kNeutralTint{1.0f, 1.0f, 1.0f};

LightingSetting<ShadowTint> ResolveTint(const ShadowTint& tint) {
    auto effective = tint;
    for (auto& channel : effective) {
        if (!std::isfinite(channel)) {
            return Refused(tint, kNeutralTint, Code::InvalidValue, "Tint channels must be finite.");
        }
        channel = std::clamp(channel, 0.0f, 1.0f);
    }
    if (effective != tint) {
        return Refused(
            tint, effective, Code::OutOfRange, "Tint channels must lie between zero and one.");
    }
    return Applied(tint);
}

LightingSetting<bool>
ResolveHighFeature(bool requested, Tier preset, const RtEffectStatus& status) {
    if (!requested) {
        return Applied(false);
    }
    if (preset == Tier::Low) {
        return Refused(
            true, false, Code::TierDoesNotRequestEffect, "This feature requires High or Ultra-RT.");
    }
    if (!status.effective) {
        return Refused(true, false, status.refusal_code, status.refusal_reason);
    }
    return Applied(true);
}

LightingSetting<Denoiser> ResolveDenoiser(const LightingCapabilities& caps,
                                          const LightingTierPlan& plan,
                                          Denoiser requested,
                                          bool any_rays) {
    if (requested == Denoiser::Off) {
        return Applied(requested);
    }
    if (requested != Denoiser::Nrd && requested != Denoiser::DlssRr) {
        return Refused(requested, Denoiser::Off, Code::InvalidValue, "Unknown ray denoiser.");
    }
    if (!plan.rt_shadows.effective) {
        return Refused(
            requested, Denoiser::Off, plan.rt_shadows.refusal_code, plan.rt_shadows.refusal_reason);
    }
    if (!any_rays) {
        return Refused(requested, Denoiser::Off, Code::NoRaySignals, "No ray effects are enabled.");
    }
    if (!caps.hardware.supports_compute) {
        return Refused(requested,
                       Denoiser::Off,
                       Code::MissingComputeSupport,
                       "Ray denoising requires compute support.");
    }
    if (requested == Denoiser::DlssRr && caps.dlss_rr &&
        caps.hardware.vendor == GpuVendor::Nvidia) {
        return Applied(requested);
    }
    if (!caps.nrd && requested == Denoiser::Nrd) {
        return Refused(
            requested, Denoiser::Off, Code::MissingNrd, "NRD is unavailable on this device.");
    }
    if (!caps.nrd) {
        return Refused(requested,
                       Denoiser::Off,
                       Code::MissingDenoiser,
                       "No compatible ray denoiser is available.");
    }
    if (requested == Denoiser::DlssRr) {
        return Refused(requested,
                       Denoiser::Nrd,
                       Code::MissingDlssRr,
                       "DLSS Ray Reconstruction is unavailable on this device.");
    }
    return Applied(requested);
}

LightingSetting<Tier> ResolvePreset(Tier preset,
                                    const LightingTierPlan& plan,
                                    const LightingSetting<Denoiser>& denoiser) {
    if (preset != plan.requested_tier) {
        return Refused(preset, plan.effective_tier, Code::InvalidValue, "Unknown lighting preset.");
    }
    if (plan.downgraded) {
        const auto code = preset == Tier::UltraRt ? plan.rt_shadows.refusal_code
                                                  : plan.screen_space_reflections.refusal_code;
        return Refused(preset, plan.effective_tier, code, plan.downgrade_reason);
    }
    if (preset == Tier::UltraRt && denoiser.effective == Denoiser::Off) {
        if (denoiser.applied) {
            return Refused(preset, Tier::High, Code::MissingDenoiser, "Ray denoising is disabled.");
        }
        return Refused(preset, Tier::High, denoiser.refusal_code, denoiser.refusal_reason);
    }
    return Applied(preset);
}

} // namespace

ResolvedLightingSettings ResolveLightingSettings(const LightingCapabilities& caps,
                                                 const LightingSettings& settings,
                                                 const LightingOverrides& scene) {
    const auto plan = ResolveLightingTier(caps.hardware, settings.preset, caps.force_rt_off);
    const auto request = [&](auto member, auto default_value) {
        return (scene.*member).value_or((settings.overrides.*member).value_or(default_value));
    };
    const auto bounded = [&](auto member, float low, float high, float fallback) {
        const float value = request(member, fallback);
        if (!std::isfinite(value)) {
            return Refused(value, fallback, Code::InvalidValue, "Value must be finite.");
        }
        if (value < low || value > high) {
            return Refused(value,
                           std::clamp(value, low, high),
                           Code::OutOfRange,
                           "Value exceeds the supported range.");
        }
        return Applied(value);
    };
    const bool high = plan.requested_tier != Tier::Low;
    const bool ultra = plan.requested_tier == Tier::UltraRt;
    const bool shadows = request(&LightingOverrides::rt_shadows, ultra);
    const bool reflections = request(&LightingOverrides::rt_reflections, ultra);
    const bool gi = request(&LightingOverrides::rt_global_illumination, ultra);
    const auto denoiser = ResolveDenoiser(
        caps,
        plan,
        request(&LightingOverrides::denoiser, ultra ? Denoiser::DlssRr : Denoiser::Off),
        shadows || reflections || gi);
    const auto tier = ResolvePreset(settings.preset, plan, denoiser);
    const auto ray = [&](bool enabled) {
        if (!enabled || tier.effective == Tier::UltraRt) {
            return Applied(enabled);
        }
        if (!ultra) {
            return Refused(true,
                           false,
                           Code::TierDoesNotRequestEffect,
                           "Ray tracing requires the Ultra-RT preset.");
        }
        if (plan.downgraded) {
            return Refused(
                true, false, plan.rt_shadows.refusal_code, plan.rt_shadows.refusal_reason);
        }
        return Refused(true, false, tier.refusal_code, tier.refusal_reason);
    };
    const auto feature = [&](auto member, const RtEffectStatus& status) {
        return ResolveHighFeature(request(member, high), plan.requested_tier, status);
    };
    return {
        .tier = tier,
        .cascaded_shadows = Applied(request(&LightingOverrides::cascaded_shadows, true)),
        .screen_space_ao = Applied(request(&LightingOverrides::screen_space_ao, true)),
        .local_shadows = feature(&LightingOverrides::local_shadows, plan.local_shadows),
        .screen_space_reflections =
            feature(&LightingOverrides::screen_space_reflections, plan.screen_space_reflections),
        .volumetric_lighting =
            feature(&LightingOverrides::volumetric_lighting, plan.volumetric_lighting),
        .rt_shadows = ray(shadows),
        .rt_reflections = ray(reflections),
        .rt_global_illumination = ray(gi),
        .denoiser = denoiser,
        .exposure_bias = bounded(&LightingOverrides::exposure_bias, -8.0f, 8.0f, 0.0f),
        .contrast = bounded(&LightingOverrides::contrast, 0.0f, 2.0f, 1.0f),
        .shadow_tint = ResolveTint(request(&LightingOverrides::shadow_tint, kNeutralTint)),
        .shadow_fill = bounded(&LightingOverrides::shadow_fill, 0.0f, 1.0f, 0.0f),
        .atmospheric_scatter_scale =
            bounded(&LightingOverrides::atmospheric_scatter_scale, 0.0f, 4.0f, 1.0f),
        .bloom_intensity = bounded(&LightingOverrides::bloom_intensity, 0.0f, 4.0f, 0.1f),
    };
}

LightAndEffectLimits LightingSubmissionLimits(const ResolvedLightingSettings& settings,
                                              LightAndEffectLimits host) {
    if (!settings.local_shadows.effective) {
        host.frame.shadow_casters = 0;
    }
    if (!settings.volumetric_lighting.effective) {
        host.disabled.at(static_cast<std::size_t>(LightAndEffectKind::VolumetricFog)) = true;
    }
    return host;
}

} // namespace Luminumbra::Rendering
