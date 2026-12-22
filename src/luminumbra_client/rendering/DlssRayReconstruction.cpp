#include "rendering/DlssRayReconstruction.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include <glm/geometric.hpp>

namespace Luminumbra::Rendering {
namespace {

SelectionReason CheckSupport(const LightingTierPlan& plan,
                             DlssRrCapabilities capabilities,
                             const DlssRrRuntime& runtime) noexcept {
    const auto& hardware = plan.capabilities;
    if (plan.force_rt_off || plan.requested_tier != LightingTier::UltraRt) {
        return SelectionReason::DisabledByTier;
    }
    if (hardware.vendor != GpuVendor::Nvidia) {
        return SelectionReason::NonNvidiaAdapter;
    }
    if (hardware.driver_rt_blocklisted || capabilities.driver_version == 0) {
        return SelectionReason::DriverUnsupported;
    }
    if (!capabilities.rtx_device || !capabilities.ray_reconstruction_supported ||
        !hardware.supports_compute || !IsHardwareRtEligible(hardware)) {
        return SelectionReason::UnsupportedDevice;
    }
    if (plan.effective_tier != LightingTier::UltraRt || !plan.any_rt_effective() ||
        !VerifyTruthfulCapabilityReport(plan)) {
        return SelectionReason::DisabledByTier;
    }
    if (runtime.library == nullptr || runtime.feature == nullptr) {
        return SelectionReason::SdkNotLinked;
    }
    if (!runtime.license_reviewed) {
        return SelectionReason::LicenseNotCleared;
    }
    if (runtime.minimum_driver_version == 0 ||
        capabilities.driver_version < runtime.minimum_driver_version) {
        return SelectionReason::DriverUnsupported;
    }
    return SelectionReason::Ready;
}

bool FiniteColor(const glm::vec3& color) {
    return std::isfinite(color.r) && std::isfinite(color.g) && std::isfinite(color.b);
}

bool UnitInterval(float value) {
    return value >= 0.0F && value <= 1.0F;
}

bool ValidPixel(const DlssRrPixel& pixel) {
    return FiniteColor(pixel.noisy_radiance) && std::isfinite(pixel.motion_px.x) &&
           std::isfinite(pixel.motion_px.y) && UnitInterval(pixel.reversed_depth) &&
           std::abs(glm::dot(pixel.world_normal, pixel.world_normal) - 1.0F) <= 0.001F &&
           UnitInterval(pixel.roughness) && UnitInterval(pixel.albedo.r) &&
           UnitInterval(pixel.albedo.g) && UnitInterval(pixel.albedo.b);
}

bool ValidFrame(const DlssRrFrame& frame) {
    const auto size = frame.render_size;
    return size.x > 0 && size.y > 0 &&
           static_cast<std::uint64_t>(size.x) * static_cast<std::uint64_t>(size.y) ==
               frame.pixels.size() &&
           std::abs(frame.jitter_px.x) <= 0.5 && std::abs(frame.jitter_px.y) <= 0.5 &&
           frame.near_plane > 0.0F && frame.far_plane > frame.near_plane &&
           std::isfinite(frame.far_plane) && frame.exposure > 0.0F &&
           std::isfinite(frame.exposure) &&
           std::all_of(frame.pixels.begin(), frame.pixels.end(), ValidPixel);
}

} // namespace

bool DenoiserQualityGate::Accepts(std::span<const glm::vec3> output) const {
    if (!measure || output.empty() || !std::isfinite(limits.noise_rmse) ||
        !std::all_of(output.begin(), output.end(), FiniteColor)) {
        return false;
    }
    const auto measured = measure(output);
    return measured && measured->noise_rmse >= 0.0 && measured->noise_rmse <= limits.noise_rmse &&
           measured->ghosting.trail_px >= 0 && measured->ghosting.max_error >= 0 &&
           measured->ghosting.within(limits.ghosting);
}

std::string_view SelectionReasonText(SelectionReason reason) noexcept {
    switch (reason) {
        case SelectionReason::DisabledByTier:
            return "Ray reconstruction requires an active Ultra-RT effect.";
        case SelectionReason::NonNvidiaAdapter:
            return "The active adapter is not an NVIDIA device.";
        case SelectionReason::UnsupportedDevice:
            return "The device lacks RTX, compute or ray reconstruction support.";
        case SelectionReason::DriverUnsupported:
            return "The driver is blocked or does not meet the reviewed SDK minimum.";
        case SelectionReason::SdkNotLinked:
            return "The SDK library is unavailable or ray reconstruction is uninitialized.";
        case SelectionReason::LicenseNotCleared:
            return "The SDK license review has not cleared this runtime.";
        case SelectionReason::Ready:
            return "DLSS Ray Reconstruction is eligible for evaluation.";
        case SelectionReason::InvalidInput:
            return "The reconstruction inputs are invalid.";
        case SelectionReason::EvaluationFailed:
            return "The SDK failed to evaluate the frame.";
        case SelectionReason::QualityRejected:
            return "The output failed the NRD noise or ghosting gate.";
        case SelectionReason::Evaluated:
            return "DLSS Ray Reconstruction produced an accepted frame.";
    }
    return "Unknown ray reconstruction selection reason.";
}

SelectionReason DlssRrSelector::Select(const LightingTierPlan& plan,
                                       DlssRrCapabilities capabilities) const noexcept {
    return CheckSupport(plan, capabilities, m_adapter ? m_adapter->Runtime() : DlssRrRuntime{});
}

DlssRrResult DlssRrSelector::Evaluate(const LightingTierPlan& plan,
                                      DlssRrCapabilities capabilities,
                                      const RenderHistory& history,
                                      const DlssRrFrame& frame,
                                      const DenoiserQualityGate& nrd_quality) {
    // Every refusal breaks continuity, even if the renderer publishes an NRD frame.
    const auto previous = std::exchange(m_previous, std::nullopt);
    const auto runtime = m_adapter ? m_adapter->Runtime() : DlssRrRuntime{};
    const auto reason = CheckSupport(plan, capabilities, runtime);
    if (reason != SelectionReason::Ready) {
        return {reason};
    }
    if (!ValidFrame(frame)) {
        return {SelectionReason::InvalidInput};
    }

    const bool reset = !previous || runtime.feature != m_previous_feature ||
                       frame.render_size != m_previous_size ||
                       history.read(HistoryResource::Color) != previous ||
                       history.read(HistoryResource::Motion) != previous ||
                       history.read(HistoryResource::Depth) != previous;
    const DlssRrEvaluation evaluation{
        .frame = frame,
        .key = history.next_write(),
        .motion_to_uv = glm::dvec2(1.0) / glm::dvec2(frame.render_size),
        .previous_jitter_px = reset ? glm::dvec2(0.0) : m_previous_jitter_px,
        .reset_history = reset,
    };
    // A partially written frame must fail the finite-output check.
    std::vector<glm::vec3> output(frame.pixels.size(),
                                  glm::vec3(std::numeric_limits<float>::quiet_NaN()));
    if (!m_adapter->Evaluate(evaluation, output)) {
        return {SelectionReason::EvaluationFailed};
    }
    if (!nrd_quality.Accepts(output)) {
        return {SelectionReason::QualityRejected};
    }
    m_previous = evaluation.key;
    m_previous_jitter_px = frame.jitter_px;
    m_previous_size = frame.render_size;
    m_previous_feature = runtime.feature;
    return {SelectionReason::Evaluated, std::move(output)};
}

} // namespace Luminumbra::Rendering
