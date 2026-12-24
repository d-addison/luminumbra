#pragma once

#include "rendering/LightingCapabilities.h"

#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace Luminumbra::Rendering {

using LightingTierPreset = LightingTier;
using ShadowTint = std::array<float, 3>;

enum class LightingDenoiser : std::uint8_t {
    Off,
    Nrd,
    DlssRr
};

// Availability includes the backend, loaded implementation and required signal inputs.
struct LightingCapabilities {
    HardwareCapabilities hardware{};
    bool nrd = false;
    bool dlss_rr = false;
    bool force_rt_off = false;
};

struct LightingOverrides {
    std::optional<bool> cascaded_shadows{};
    std::optional<bool> screen_space_ao{};
    std::optional<bool> local_shadows{};
    std::optional<bool> screen_space_reflections{};
    std::optional<bool> volumetric_lighting{};
    std::optional<bool> rt_shadows{};
    std::optional<bool> rt_reflections{};
    std::optional<bool> rt_global_illumination{};
    std::optional<LightingDenoiser> denoiser{};
    std::optional<float> exposure_bias{};
    std::optional<float> contrast{};
    std::optional<ShadowTint> shadow_tint{};
    std::optional<float> shadow_fill{};
    std::optional<float> atmospheric_scatter_scale{};
    std::optional<float> bloom_intensity{};
};

struct LightingSettings {
    LightingTierPreset preset = LightingTierPreset::High;
    LightingOverrides overrides{};
};

// Applied means the resolved plan accepts the exact request, including an explicit off.
template<typename T>
struct LightingSetting {
    T requested{};
    T effective{};
    bool applied = false;
    LightingRefusalCode refusal_code = LightingRefusalCode::None;
    std::string refusal_reason{};
};

struct ResolvedLightingSettings {
    LightingSetting<LightingTierPreset> tier;
    LightingSetting<bool> cascaded_shadows;
    LightingSetting<bool> screen_space_ao;
    LightingSetting<bool> local_shadows;
    LightingSetting<bool> screen_space_reflections;
    LightingSetting<bool> volumetric_lighting;
    LightingSetting<bool> rt_shadows;
    LightingSetting<bool> rt_reflections;
    LightingSetting<bool> rt_global_illumination;
    LightingSetting<LightingDenoiser> denoiser;
    LightingSetting<float> exposure_bias;
    LightingSetting<float> contrast;
    LightingSetting<ShadowTint> shadow_tint;
    LightingSetting<float> shadow_fill;
    LightingSetting<float> atmospheric_scatter_scale;
    LightingSetting<float> bloom_intensity;
};

[[nodiscard]] ResolvedLightingSettings ResolveLightingSettings(const LightingCapabilities& caps,
                                                               const LightingSettings& settings,
                                                               const LightingOverrides& scene = {});

// Tighten host policy for this scene without raising any host limit.
[[nodiscard]] LightAndEffectLimits
LightingSubmissionLimits(const ResolvedLightingSettings& settings, LightAndEffectLimits host = {});

} // namespace Luminumbra::Rendering
