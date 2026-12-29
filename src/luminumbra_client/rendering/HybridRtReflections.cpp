#include "rendering/HybridRtReflections.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <glm/geometric.hpp>

namespace Luminumbra::Rendering {
namespace {

ReflectionQualityTier RasterTier(LightingTier tier) {
    switch (tier) {
        case LightingTier::Low:
            return ReflectionQualityTier::Low;
        case LightingTier::High:
            return ReflectionQualityTier::High;
        case LightingTier::UltraRt:
            return ReflectionQualityTier::Ultra;
    }
    return ReflectionQualityTier::Low;
}

float NormalReflectance(ReflectionSurfaceKind surface) {
    switch (surface) {
        case ReflectionSurfaceKind::Water:
            return 0.02F;
        case ReflectionSurfaceKind::WetSurface:
        case ReflectionSurfaceKind::Glass:
            return 0.04F;
        case ReflectionSurfaceKind::Metal:
            return 0.9F;
    }
    return 0.0F;
}

float Fresnel(ReflectionSurfaceKind surface, double view_cosine) {
    const float f0 = NormalReflectance(surface);
    const float grazing = 1.0F - static_cast<float>(std::clamp(std::abs(view_cosine), 0.0, 1.0));
    const float squared = grazing * grazing;
    return f0 + (1.0F - f0) * squared * squared * grazing;
}

bool Finite(const glm::dvec3& vector) {
    return std::isfinite(vector.x) && std::isfinite(vector.y) && std::isfinite(vector.z);
}

} // namespace

HybridRtReflections::HybridRtReflections(const LightingTierPlan& plan,
                                         const Rhi::AccelerationStructureManager& manager,
                                         Rhi::TlasHandle scene,
                                         ShadeHit shade_hit,
                                         std::uint32_t ray_limit)
    : m_manager(manager)
    , m_scene(scene)
    , m_shade_hit(std::move(shade_hit))
    , m_raster_tier(RasterTier(plan.effective_tier))
    , m_refusal(plan.rt_reflections.refusal_code) {
    if (m_refusal != LightingRefusalCode::None) {
        return;
    }
    // A stale active effect must never override a change in device capabilities.
    if (!IsHardwareRtEligible(plan.capabilities, plan.force_rt_off)) {
        m_refusal = ResolveAutoLightingTier(plan.capabilities, plan.force_rt_off)
                        .rt_reflections.refusal_code;
        return;
    }
    if (plan.effective_tier != LightingTier::UltraRt || !plan.rt_reflections.requested ||
        !plan.rt_reflections.effective) {
        m_refusal = LightingRefusalCode::TierDoesNotRequestEffect;
        return;
    }
    m_refusal = manager.RefusalCode();
    if (m_refusal == LightingRefusalCode::None) {
        m_telemetry.ray_budget = std::min(ray_limit, kUltraRtRayBudget);
    }
}

LightingRefusalCode HybridRtReflections::RefusalCode() const noexcept {
    return m_refusal;
}

std::string_view HybridRtReflections::RefusalReason() const noexcept {
    return m_refusal == LightingRefusalCode::None ? std::string_view{}
                                                  : LightingRefusalCodeName(m_refusal);
}

const HybridReflectionTelemetry& HybridRtReflections::Telemetry() const noexcept {
    return m_telemetry;
}

HybridReflectionResult HybridRtReflections::Resolve(const HybridReflectionSample& sample) {
    const auto raster = ResolveRasterReflection(m_raster_tier, sample.raster);
    const auto fallback = [&]() {
        ++m_telemetry.raster_fallbacks;
        return HybridReflectionResult{raster, raster.color, 0.0F};
    };

    const float roughness = sample.raster.roughness;
    const float cutoff = GetReflectionTierPolicy(m_raster_tier).max_roughness;
    if (m_refusal != LightingRefusalCode::None || !std::isfinite(roughness) ||
        roughness >= cutoff || !m_shade_hit || !m_manager.IsLive(m_scene)) {
        return fallback();
    }

    // Shorten the search and fade its contribution together as the specular lobe broadens.
    constexpr double kSelfHitDistance = 1.0e-4;
    constexpr double kMaxDistance = 128.0;
    const float smoothness = 1.0F - std::max(roughness, 0.0F) / cutoff;
    const double distance = kMaxDistance * smoothness;
    const double normal_length = glm::length(sample.normal);
    const double view_length = glm::length(sample.view);
    if (distance <= kSelfHitDistance || !Finite(sample.position) || !std::isfinite(normal_length) ||
        normal_length <= 0.0 || !std::isfinite(view_length) || view_length <= 0.0) {
        return fallback();
    }
    if (m_telemetry.rays_traced >= m_telemetry.ray_budget) {
        ++m_telemetry.budget_clamped_pixels;
        return fallback();
    }

    const auto normal = sample.normal / normal_length;
    const auto view = sample.view / view_length;
    const Rhi::ReferenceRay ray{
        sample.position, glm::reflect(-view, normal), kSelfHitDistance, distance};
    ++m_telemetry.rays_traced;
    const auto hit = m_manager.TraceReferenceRay(m_scene, ray);
    if (!hit) {
        return fallback();
    }
    const auto radiance = m_shade_hit(ray, *hit);
    if (!radiance || !Finite(glm::dvec3(*radiance)) || radiance->r < 0.0F || radiance->g < 0.0F ||
        radiance->b < 0.0F) {
        return fallback();
    }

    const float weight = smoothness * Fresnel(sample.raster.surface_kind, glm::dot(normal, view));
    const glm::vec3 color{std::lerp(raster.color.r, radiance->r, weight),
                          std::lerp(raster.color.g, radiance->g, weight),
                          std::lerp(raster.color.b, radiance->b, weight)};
    return {raster, color, weight};
}

} // namespace Luminumbra::Rendering
