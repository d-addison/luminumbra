#include "rendering/HybridRtShadows.h"

#include "rendering/FarWorldSurfaceTag.h"
#include "rendering/GlassTintModel.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Rendering {
namespace {

constexpr double kReceiverBiasMeters = 1.0e-4;

bool ValidTransmission(const glm::vec3& rgb) noexcept {
    const auto valid = [](float channel) {
        return channel >= 0.0F && channel <= 1.0F;
    };
    return valid(rgb.r) && valid(rgb.g) && valid(rgb.b);
}

bool FinitePoint(const glm::dvec3& point) noexcept {
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

} // namespace

ShadowParity EvaluateShadowParity(const HybridShadowResult& result, ShadowRegion region) noexcept {
    ShadowParity parity;
    parity.bound = result.RtApplied() ? 1.0F / 255.0F : 0.0F;
    if (!ValidTransmission(result.transmission) || !ValidTransmission(result.raster)) {
        parity.max_channel_error = std::numeric_limits<float>::infinity();
        return parity;
    }

    const auto delta = glm::abs(result.transmission - result.raster);
    parity.max_channel_error = std::max({delta.r, delta.g, delta.b});
    const bool excluded = region == ShadowRegion::Penumbra ||
                          region == ShadowRegion::AlphaTestedFoliage ||
                          region == ShadowRegion::GlassTint;
    if (result.RtApplied() && excluded) {
        parity.verdict = ShadowParityVerdict::ExcludedRegion;
    } else if (parity.max_channel_error <= parity.bound) {
        parity.verdict = ShadowParityVerdict::WithinBounds;
    }
    return parity;
}

HybridRtShadows::HybridRtShadows(const LightingTierPlan& plan,
                                 ShadowCascadeSchedule& schedule,
                                 const ShadowCascadeSchedule::Inputs& frame,
                                 std::uint32_t ray_limit)
    : m_updates(schedule.plan(frame))
    , m_toward_sun(-frame.light_direction) {
    if (!VerifyTruthfulCapabilityReport(plan)) {
        // Even a fabricated effective flag must fail closed. Recover the hardware
        // reason from the snapshot so a forged plan cannot hide missing support.
        m_refusal_reason =
            ResolveLightingTier(plan.capabilities, plan.requested_tier, plan.force_rt_off)
                .rt_shadows.refusal_reason;
        if (m_refusal_reason.empty()) {
            m_refusal_reason = "Inconsistent lighting capability report";
        }
    } else if (!plan.rt_shadows.effective) {
        m_refusal_reason = plan.rt_shadows.refusal_reason;
    } else {
        m_rt_enabled = true;
        m_counters.ray_budget = std::min(ray_limit, kUltraRayBudget);
    }
}

HybridShadowResult HybridRtShadows::EvaluateSun(const HybridShadowScene& scene,
                                                const glm::dvec3& receiver,
                                                const RasterSunShadow& raster) {
    if (IsFarWorldSurface(raster.encoded_surface_ao) || raster.cascade >= m_updates.size()) {
        const glm::vec3 distant(raster.distant_visibility);
        return {distant, distant, ShadowSource::RasterDistant};
    }

    const auto& layer = m_updates.at(raster.cascade) ? raster.refreshed : raster.cached;
    auto result = Trace(scene, {.origin = receiver, .direction = m_toward_sun}, layer);
    result.raster *= raster.distant_visibility;
    result.transmission *= raster.distant_visibility;
    return result;
}

HybridShadowResult HybridRtShadows::EvaluateLocal(const HybridShadowScene& scene,
                                                  const glm::dvec3& receiver,
                                                  const glm::dvec3& light_position,
                                                  const glm::vec3& atlas_transmission) {
    // The RHI interval is inclusive. Stop just before the emitter, keeping
    // direction unnormalized so the light is always at parameter one.
    return Trace(scene,
                 {.origin = receiver,
                  .direction = light_position - receiver,
                  .t_max = std::nextafter(1.0, 0.0)},
                 atlas_transmission);
}

HybridShadowResult HybridRtShadows::Trace(const HybridShadowScene& scene,
                                          Rhi::ReferenceRay ray,
                                          const glm::vec3& raster) {
    const auto fallback = [&](ShadowSource source) {
        return HybridShadowResult{raster, raster, source};
    };
    if (!m_rt_enabled) {
        return fallback(ShadowSource::RasterTier);
    }
    if (!scene.manager.IsLive(scene.tlas)) {
        return fallback(ShadowSource::RasterMissingScene);
    }
    const double length = glm::length(ray.direction);
    if (!FinitePoint(ray.origin) || !std::isfinite(length) || length <= 0.0) {
        return fallback(ShadowSource::RasterInvalidInput);
    }
    ray.t_min = kReceiverBiasMeters / length;
    if (ray.t_min > ray.t_max) {
        return fallback(ShadowSource::RasterInvalidInput);
    }

    glm::vec3 transmission(1.0F);
    while (ray.t_min <= ray.t_max) {
        if (m_counters.rays_cast == m_counters.ray_budget) {
            m_counters.budget_exceeded = true;
            return fallback(ShadowSource::RasterBudget);
        }
        ++m_counters.rays_cast;
        const auto hit = scene.manager.TraceReferenceRay(scene.tlas, ray);
        if (!hit) {
            break;
        }

        // The RHI already discards alpha cutouts. All remaining surfaces block
        // the light unless their mesh has a transmissive material binding.
        const auto pane = std::ranges::find(scene.glass, hit->blas, &ShadowGlassPane::blas);
        if (pane == scene.glass.end()) {
            return {raster, glm::vec3(0.0F), ShadowSource::ReferenceRay};
        }
        if (!std::isfinite(pane->thickness) || !FinitePoint(glm::dvec3(pane->unit_tint))) {
            return fallback(ShadowSource::RasterInvalidInput);
        }
        transmission *= GlassTransmission(pane->unit_tint, pane->thickness);
        // Advance by one representable step so closely spaced panes remain distinct.
        ray.t_min = std::nextafter(hit->t, std::numeric_limits<double>::infinity());
    }
    return {raster, transmission, ShadowSource::ReferenceRay};
}

} // namespace Luminumbra::Rendering
