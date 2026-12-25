#include "rendering/LightingCapabilities.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {
namespace {

struct RefusalDetail {
    LightingRefusalCode code = LightingRefusalCode::None;
    std::string reason;
};

bool IsValidTier(LightingTier tier) noexcept {
    return tier == LightingTier::Low || tier == LightingTier::High || tier == LightingTier::UltraRt;
}

int TierRank(LightingTier tier) noexcept {
    switch (tier) {
        case LightingTier::Low:
            return 0;
        case LightingTier::High:
            return 1;
        case LightingTier::UltraRt:
            return 2;
    }
    return 0;
}

bool HasNonWhitespace(std::string_view text) noexcept {
    for (const char ch : text) {
        if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
            return true;
        }
    }
    return false;
}

void AppendReason(RefusalDetail& detail, LightingRefusalCode code, std::string_view message) {
    if (detail.code == LightingRefusalCode::None) {
        detail.code = code;
    }
    if (!detail.reason.empty()) {
        detail.reason += "; ";
    }
    detail.reason += LightingRefusalCodeName(code);
    detail.reason += ": ";
    detail.reason += message;
}

std::string
FormatVramDeficit(std::uint32_t vram_mib, std::uint32_t minimum_mib, std::string_view tier_label) {
    std::string message = std::to_string(vram_mib);
    message += " MiB VRAM is below the ";
    message += std::to_string(minimum_mib);
    message += " MiB ";
    message += tier_label;
    message += " minimum.";
    return message;
}

RefusalDetail BuildRtRefusal(const HardwareCapabilities& caps, bool force_rt_off) {
    RefusalDetail detail;
    if (force_rt_off) {
        AppendReason(detail,
                     LightingRefusalCode::ForcedRtOff,
                     "Ray tracing is disabled by the forced-off fallback override.");
    }
    if (caps.driver_rt_blocklisted) {
        AppendReason(detail,
                     LightingRefusalCode::DriverRtBlocklisted,
                     "GPU driver is blocklisted for hardware ray tracing.");
    }
    if (caps.vendor == GpuVendor::Software) {
        AppendReason(detail,
                     LightingRefusalCode::SoftwareRenderer,
                     "Hardware ray tracing is unavailable on software renderers.");
    }
    if (!caps.has_acceleration_structures) {
        AppendReason(detail,
                     LightingRefusalCode::MissingAccelerationStructures,
                     "GPU lacks hardware ray-tracing acceleration structures.");
    }
    if (!caps.has_rt_execution()) {
        AppendReason(detail,
                     LightingRefusalCode::MissingRayExecution,
                     "GPU lacks both inline ray query and ray-tracing pipelines.");
    }
    if (caps.vram_mib < kRtVramMinMiB) {
        const std::string deficit = FormatVramDeficit(caps.vram_mib, kRtVramMinMiB, "Ultra-RT");
        AppendReason(detail, LightingRefusalCode::InsufficientVramForRt, deficit);
    }
    return detail;
}

RefusalDetail BuildHighTierVramRefusal(std::uint32_t vram_mib) {
    RefusalDetail detail;
    const std::string deficit = FormatVramDeficit(vram_mib, kFloorVramMinMiB, "High-tier");
    AppendReason(detail, LightingRefusalCode::InsufficientVramForHighTier, deficit);
    return detail;
}

RtEffectStatus MakeActiveEffect() {
    return RtEffectStatus{
        .requested = true,
        .effective = true,
        .refusal_code = LightingRefusalCode::None,
        .refusal_reason = {},
    };
}

RtEffectStatus MakeRefusedEffect(bool requested, const RefusalDetail& detail) {
    return RtEffectStatus{
        .requested = requested,
        .effective = false,
        .refusal_code = detail.code,
        .refusal_reason = detail.reason,
    };
}

RtEffectStatus MakeUnrequestedEffect(std::string_view message) {
    RefusalDetail detail;
    AppendReason(detail, LightingRefusalCode::TierDoesNotRequestEffect, message);
    return MakeRefusedEffect(false, detail);
}

bool VerifyRtEffect(const RtEffectStatus& effect,
                    bool rt_eligible,
                    LightingTier effective_tier) noexcept {
    if (effect.effective) {
        return rt_eligible && effect.requested && effective_tier == LightingTier::UltraRt &&
               effect.refusal_code == LightingRefusalCode::None && effect.refusal_reason.empty();
    }
    if (effect.refusal_code == LightingRefusalCode::None ||
        !HasNonWhitespace(effect.refusal_reason)) {
        return false;
    }
    if (!rt_eligible && effect.refusal_code == LightingRefusalCode::TierDoesNotRequestEffect) {
        return false;
    }
    return true;
}

bool VerifyNonRtFeature(const RtEffectStatus& feature) noexcept {
    if (feature.effective) {
        return feature.requested && feature.refusal_code == LightingRefusalCode::None &&
               feature.refusal_reason.empty();
    }
    if (feature.requested) {
        return feature.refusal_code != LightingRefusalCode::None &&
               HasNonWhitespace(feature.refusal_reason);
    }
    if (feature.refusal_code != LightingRefusalCode::None) {
        return HasNonWhitespace(feature.refusal_reason);
    }
    return true;
}

} // namespace

std::string_view GpuVendorName(GpuVendor vendor) noexcept {
    switch (vendor) {
        case GpuVendor::Nvidia:
            return "nvidia";
        case GpuVendor::Amd:
            return "amd";
        case GpuVendor::Intel:
            return "intel";
        case GpuVendor::Software:
            return "software";
        case GpuVendor::Unknown:
            return "unknown";
    }
    return "unknown";
}

VramClass ClassifyVram(std::uint32_t vram_mib) noexcept {
    if (vram_mib >= kHighVramMinMiB) {
        return VramClass::High12GiBPlus;
    }
    if (vram_mib >= kRtVramMinMiB) {
        return VramClass::Mid8GiB;
    }
    if (vram_mib >= kFloorVramMinMiB) {
        return VramClass::Floor6GiB;
    }
    return VramClass::Low;
}

std::string_view VramClassName(VramClass vram_class) noexcept {
    switch (vram_class) {
        case VramClass::Low:
            return "low_4gib";
        case VramClass::Floor6GiB:
            return "floor_6gib";
        case VramClass::Mid8GiB:
            return "mid_8gib";
        case VramClass::High12GiBPlus:
            return "high_12gib_plus";
    }
    return "low_4gib";
}

std::string_view LightingTierName(LightingTier tier) noexcept {
    switch (tier) {
        case LightingTier::Low:
            return "low";
        case LightingTier::High:
            return "high";
        case LightingTier::UltraRt:
            return "ultra_rt";
    }
    return "low";
}

std::string_view LightingRefusalCodeName(LightingRefusalCode code) noexcept {
    switch (code) {
        case LightingRefusalCode::None:
            return "none";
        case LightingRefusalCode::TierDoesNotRequestEffect:
            return "tier_does_not_request_effect";
        case LightingRefusalCode::ForcedRtOff:
            return "forced_rt_off";
        case LightingRefusalCode::DriverRtBlocklisted:
            return "driver_rt_blocklisted";
        case LightingRefusalCode::SoftwareRenderer:
            return "software_renderer";
        case LightingRefusalCode::MissingAccelerationStructures:
            return "missing_acceleration_structures";
        case LightingRefusalCode::MissingRayExecution:
            return "missing_ray_execution";
        case LightingRefusalCode::InsufficientVramForRt:
            return "insufficient_vram_for_rt";
        case LightingRefusalCode::InsufficientVramForHighTier:
            return "insufficient_vram_for_high_tier";
        case LightingRefusalCode::MissingComputeSupport:
            return "missing_compute_support";
        case LightingRefusalCode::MissingDenoiser:
            return "missing_denoiser";
        case LightingRefusalCode::MissingDlssRr:
            return "missing_dlss_rr";
        case LightingRefusalCode::MissingNrd:
            return "missing_nrd";
        case LightingRefusalCode::NoRaySignals:
            return "no_ray_signals";
        case LightingRefusalCode::InvalidValue:
            return "invalid_value";
        case LightingRefusalCode::OutOfRange:
            return "out_of_range";
        case LightingRefusalCode::RendererFeatureMissing:
            return "renderer_feature_missing";
        case LightingRefusalCode::DisabledByGraphicsSettings:
            return "disabled_by_graphics_settings";
    }
    return "none";
}

bool IsHardwareRtEligible(const HardwareCapabilities& caps, bool force_rt_off) noexcept {
    return !force_rt_off && !caps.driver_rt_blocklisted && caps.vendor != GpuVendor::Software &&
           caps.has_acceleration_structures && caps.has_rt_execution() &&
           caps.vram_mib >= kRtVramMinMiB;
}

LightingTier RecommendLightingTier(const HardwareCapabilities& caps, bool force_rt_off) noexcept {
    if (IsHardwareRtEligible(caps, force_rt_off)) {
        return LightingTier::UltraRt;
    }
    if (caps.vram_mib >= kFloorVramMinMiB) {
        return LightingTier::High;
    }
    return LightingTier::Low;
}

LightingTierPlan ResolveLightingTier(const HardwareCapabilities& caps,
                                     LightingTier requested_tier,
                                     bool force_rt_off) {
    const LightingTier sanitized_request =
        IsValidTier(requested_tier) ? requested_tier : LightingTier::Low;
    const bool rt_eligible = IsHardwareRtEligible(caps, force_rt_off);
    const bool high_eligible = caps.vram_mib >= kFloorVramMinMiB;

    LightingTier effective_tier = LightingTier::Low;
    if (sanitized_request == LightingTier::UltraRt) {
        if (rt_eligible) {
            effective_tier = LightingTier::UltraRt;
        } else if (high_eligible) {
            effective_tier = LightingTier::High;
        } else {
            effective_tier = LightingTier::Low;
        }
    } else if (sanitized_request == LightingTier::High) {
        effective_tier = high_eligible ? LightingTier::High : LightingTier::Low;
    }

    LightingTierPlan plan;
    plan.capabilities = caps;
    plan.vram_class = ClassifyVram(caps.vram_mib);
    plan.requested_tier = sanitized_request;
    plan.effective_tier = effective_tier;
    plan.force_rt_off = force_rt_off;
    plan.downgraded = TierRank(effective_tier) < TierRank(sanitized_request);

    const RefusalDetail rt_refusal =
        rt_eligible ? RefusalDetail{} : BuildRtRefusal(caps, force_rt_off);
    const RefusalDetail high_vram_refusal =
        high_eligible ? RefusalDetail{} : BuildHighTierVramRefusal(caps.vram_mib);

    if (plan.downgraded) {
        if (sanitized_request == LightingTier::UltraRt) {
            plan.downgrade_reason = rt_refusal.reason;
            if (!high_eligible) {
                if (!plan.downgrade_reason.empty()) {
                    plan.downgrade_reason += "; ";
                }
                plan.downgrade_reason += high_vram_refusal.reason;
            }
        } else {
            plan.downgrade_reason = high_vram_refusal.reason;
        }
    }

    // Ray-traced effects.
    const bool rt_requested = sanitized_request == LightingTier::UltraRt;
    if (effective_tier == LightingTier::UltraRt) {
        plan.rt_shadows = MakeActiveEffect();
        plan.rt_reflections = MakeActiveEffect();
        plan.rt_global_illumination = MakeActiveEffect();
    } else if (!rt_eligible) {
        const RtEffectStatus refused = MakeRefusedEffect(rt_requested, rt_refusal);
        plan.rt_shadows = refused;
        plan.rt_reflections = refused;
        plan.rt_global_illumination = refused;
    } else {
        const RtEffectStatus unrequested =
            MakeUnrequestedEffect("Requested lighting tier does not enable ray-traced effects.");
        plan.rt_shadows = unrequested;
        plan.rt_reflections = unrequested;
        plan.rt_global_illumination = unrequested;
    }

    // Non-RT lighting features.
    plan.cascaded_shadows = MakeActiveEffect();
    plan.screen_space_ao = MakeActiveEffect();

    if (effective_tier == LightingTier::Low) {
        if (sanitized_request == LightingTier::Low) {
            plan.local_shadows =
                MakeUnrequestedEffect("Local shadows are disabled on the Low lighting tier.");
            plan.screen_space_reflections = MakeUnrequestedEffect(
                "Screen-space reflections are disabled on the Low lighting tier.");
            plan.volumetric_lighting =
                MakeUnrequestedEffect("Volumetric lighting is disabled on the Low lighting tier.");
        } else {
            plan.local_shadows = MakeRefusedEffect(true, high_vram_refusal);
            plan.screen_space_reflections = MakeRefusedEffect(true, high_vram_refusal);
            RefusalDetail volumetric_refusal = high_vram_refusal;
            if (!caps.supports_compute) {
                AppendReason(volumetric_refusal,
                             LightingRefusalCode::MissingComputeSupport,
                             "GPU lacks compute shader support required for volumetric lighting.");
            }
            plan.volumetric_lighting = MakeRefusedEffect(true, volumetric_refusal);
        }
    } else {
        plan.local_shadows = MakeActiveEffect();
        plan.screen_space_reflections = MakeActiveEffect();
        if (caps.supports_compute) {
            plan.volumetric_lighting = MakeActiveEffect();
        } else {
            RefusalDetail compute_refusal;
            AppendReason(compute_refusal,
                         LightingRefusalCode::MissingComputeSupport,
                         "GPU lacks compute shader support required for volumetric lighting.");
            plan.volumetric_lighting = MakeRefusedEffect(true, compute_refusal);
        }
    }

    return plan;
}

LightingTierPlan ResolveAutoLightingTier(const HardwareCapabilities& caps, bool force_rt_off) {
    return ResolveLightingTier(caps, RecommendLightingTier(caps, force_rt_off), force_rt_off);
}

bool VerifyTruthfulCapabilityReport(const LightingTierPlan& plan) noexcept {
    if (!IsValidTier(plan.requested_tier) || !IsValidTier(plan.effective_tier)) {
        return false;
    }
    if (plan.vram_class != ClassifyVram(plan.capabilities.vram_mib)) {
        return false;
    }
    if (TierRank(plan.effective_tier) > TierRank(plan.requested_tier)) {
        return false;
    }

    const bool rt_eligible = IsHardwareRtEligible(plan.capabilities, plan.force_rt_off);
    if (plan.effective_tier == LightingTier::UltraRt && !rt_eligible) {
        return false;
    }
    if (plan.effective_tier == LightingTier::High &&
        plan.capabilities.vram_mib < kFloorVramMinMiB) {
        return false;
    }

    const bool expected_downgraded = TierRank(plan.effective_tier) < TierRank(plan.requested_tier);
    if (plan.downgraded != expected_downgraded) {
        return false;
    }
    if (plan.downgraded && !HasNonWhitespace(plan.downgrade_reason)) {
        return false;
    }
    if (!plan.downgraded && !plan.downgrade_reason.empty()) {
        return false;
    }

    if (!VerifyRtEffect(plan.rt_shadows, rt_eligible, plan.effective_tier) ||
        !VerifyRtEffect(plan.rt_reflections, rt_eligible, plan.effective_tier) ||
        !VerifyRtEffect(plan.rt_global_illumination, rt_eligible, plan.effective_tier)) {
        return false;
    }

    if (!VerifyNonRtFeature(plan.cascaded_shadows) || !VerifyNonRtFeature(plan.screen_space_ao) ||
        !VerifyNonRtFeature(plan.local_shadows) ||
        !VerifyNonRtFeature(plan.screen_space_reflections) ||
        !VerifyNonRtFeature(plan.volumetric_lighting)) {
        return false;
    }

    if (plan.volumetric_lighting.effective && !plan.capabilities.supports_compute) {
        return false;
    }

    return true;
}

} // namespace Luminumbra::Rendering
