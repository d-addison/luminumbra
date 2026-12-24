#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

inline constexpr std::uint32_t kLowVramMaxMiB = 4096u;
inline constexpr std::uint32_t kFloorVramMinMiB = 6144u;
inline constexpr std::uint32_t kRtVramMinMiB = 8192u;
inline constexpr std::uint32_t kHighVramMinMiB = 12288u;

enum class GpuVendor : std::uint8_t {
    Nvidia,
    Amd,
    Intel,
    Software,
    Unknown
};

enum class VramClass : std::uint8_t {
    Low,
    Floor6GiB,
    Mid8GiB,
    High12GiBPlus
};

enum class LightingTier : std::uint8_t {
    Low,
    High,
    UltraRt
};

enum class LightingRefusalCode : std::uint8_t {
    None,
    TierDoesNotRequestEffect,
    ForcedRtOff,
    DriverRtBlocklisted,
    SoftwareRenderer,
    MissingAccelerationStructures,
    MissingRayExecution,
    InsufficientVramForRt,
    InsufficientVramForHighTier,
    MissingComputeSupport,
    MissingDenoiser,
    MissingDlssRr,
    MissingNrd,
    NoRaySignals,
    InvalidValue,
    OutOfRange,
    RendererFeatureMissing,
    DisabledByGraphicsSettings
};

[[nodiscard]] std::string_view GpuVendorName(GpuVendor vendor) noexcept;
[[nodiscard]] VramClass ClassifyVram(std::uint32_t vram_mib) noexcept;
[[nodiscard]] std::string_view VramClassName(VramClass vram_class) noexcept;
[[nodiscard]] std::string_view LightingTierName(LightingTier tier) noexcept;
[[nodiscard]] std::string_view LightingRefusalCodeName(LightingRefusalCode code) noexcept;

// GL-free hardware capability snapshot used to select a truthful lighting tier.
struct HardwareCapabilities {
    GpuVendor vendor = GpuVendor::Unknown;
    std::uint32_t vram_mib = 0;
    bool has_acceleration_structures = false;
    bool has_inline_ray_query = false;
    bool has_ray_pipelines = false;
    bool supports_compute = false;
    bool driver_rt_blocklisted = false;

    [[nodiscard]] VramClass vram_class() const noexcept {
        return ClassifyVram(vram_mib);
    }

    [[nodiscard]] bool has_rt_execution() const noexcept {
        return has_inline_ray_query || has_ray_pipelines;
    }

    [[nodiscard]] bool supports_rt_hardware() const noexcept {
        return has_acceleration_structures && has_rt_execution();
    }

    bool operator==(const HardwareCapabilities&) const = default;
};

// Per-effect truthful state. Active effects carry an empty refusal_reason;
// disabled RT effects and refused non-RT features always carry an explicit reason.
struct RtEffectStatus {
    bool requested = false;
    bool effective = false;
    LightingRefusalCode refusal_code = LightingRefusalCode::None;
    std::string refusal_reason;

    bool operator==(const RtEffectStatus&) const = default;
};

struct LightingTierPlan {
    HardwareCapabilities capabilities{};
    VramClass vram_class = VramClass::Low;
    LightingTier requested_tier = LightingTier::Low;
    LightingTier effective_tier = LightingTier::Low;
    bool force_rt_off = false;
    bool downgraded = false;
    std::string downgrade_reason;

    // Ray-traced effects (effective only on UltraRt with verified RT hardware).
    RtEffectStatus rt_shadows{};
    RtEffectStatus rt_reflections{};
    RtEffectStatus rt_global_illumination{};

    // Non-RT lighting features active according to the resolved tier.
    RtEffectStatus cascaded_shadows{};
    RtEffectStatus screen_space_ao{};
    RtEffectStatus local_shadows{};
    RtEffectStatus screen_space_reflections{};
    RtEffectStatus volumetric_lighting{};

    [[nodiscard]] bool any_rt_effective() const noexcept {
        return rt_shadows.effective || rt_reflections.effective || rt_global_illumination.effective;
    }

    [[nodiscard]] bool all_rt_effective() const noexcept {
        return rt_shadows.effective && rt_reflections.effective && rt_global_illumination.effective;
    }

    bool operator==(const LightingTierPlan&) const = default;
};

[[nodiscard]] bool IsHardwareRtEligible(const HardwareCapabilities& caps,
                                        bool force_rt_off = false) noexcept;

[[nodiscard]] LightingTier RecommendLightingTier(const HardwareCapabilities& caps,
                                                 bool force_rt_off = false) noexcept;

[[nodiscard]] LightingTierPlan ResolveLightingTier(const HardwareCapabilities& caps,
                                                   LightingTier requested_tier,
                                                   bool force_rt_off = false);

[[nodiscard]] LightingTierPlan ResolveAutoLightingTier(const HardwareCapabilities& caps,
                                                       bool force_rt_off = false);

[[nodiscard]] bool VerifyTruthfulCapabilityReport(const LightingTierPlan& plan) noexcept;

} // namespace Luminumbra::Rendering
