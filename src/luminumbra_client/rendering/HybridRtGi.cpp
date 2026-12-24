#include "rendering/HybridRtGi.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Rendering {
namespace {

constexpr auto kBudgetExhausted = "GI ray budget exhausted";

glm::dvec3 UnitNormal(const glm::vec3& normal) {
    const glm::dvec3 n(normal);
    const double length = glm::length(n);
    return std::isfinite(length) && length > 0.0 ? n / length : glm::dvec3(0.0, 1.0, 0.0);
}

glm::dvec3 CosineDirection(const glm::dvec3& normal,
                           std::uint32_t path,
                           std::uint32_t bounce,
                           std::uint32_t seed) {
    const auto axis = std::abs(normal.y) < 0.9 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0);
    const auto tangent = glm::normalize(glm::cross(axis, normal));
    const auto bitangent = glm::cross(normal, tangent);

    // Stratify uniform disk area and lift to the hemisphere for a cos(theta)/pi density.
    // Rotate the spiral per pixel and permute the radial strata at the next bounce.
    constexpr auto count = HybridRtGiFrame::kPathsPerPixel;
    constexpr double golden_angle = 2.0 * std::numbers::pi * (2.0 - std::numbers::phi);
    const double area = (static_cast<double>((path + 3 * bounce) % count) + 0.5) / count;
    const double angle = golden_angle * (path + count * bounce + seed % 65536U);
    return normal * std::sqrt(1.0 - area) +
           (tangent * std::cos(angle) + bitangent * std::sin(angle)) * std::sqrt(area);
}

glm::dvec3 NonNegative(const glm::dvec3& color) {
    const auto channel = [](double value) {
        constexpr double limit = std::numeric_limits<float>::max();
        return std::isfinite(value) ? std::clamp(value, 0.0, limit) : 0.0;
    };
    return {channel(color.r), channel(color.g), channel(color.b)};
}

glm::vec3 Shape(const glm::dvec3& indirect, const LookParameters& look) {
    const auto& [red, green, blue] = look.ambient_tint;
    return glm::vec3(NonNegative(indirect * glm::dvec3(red, green, blue) * look.ambient_intensity));
}

} // namespace

HybridRtGiFrame::HybridRtGiFrame(const LightingTierPlan& plan,
                                 const Rhi::AccelerationStructureManager& manager,
                                 Rhi::TlasHandle scene,
                                 HybridRtGiLookup lookup,
                                 std::uint32_t frame_limit)
    : m_manager(manager)
    , m_scene(scene)
    , m_lookup(std::move(lookup)) {
    const auto& gi = plan.rt_global_illumination;
    if (!gi.requested || !gi.effective || plan.effective_tier != LightingTier::UltraRt ||
        !IsHardwareRtEligible(plan.capabilities, plan.force_rt_off)) {
        m_telemetry.refusal_reason =
            gi.refusal_reason.empty() ? "RT GI disabled" : gi.refusal_reason;
    } else if (manager.RefusalCode() != LightingRefusalCode::None) {
        m_telemetry.refusal_reason = LightingRefusalCodeName(manager.RefusalCode());
    } else if (!m_lookup) {
        m_telemetry.refusal_reason = "Missing GI surface lookup";
    } else {
        m_telemetry.ray_budget = std::min(frame_limit, kMaxFrameRays);
    }
}

glm::vec3 HybridRtGiFrame::Evaluate(const HybridRtGiPixel& pixel,
                                    const SkyIrradianceSH& sky,
                                    const LookParameters& look) {
    if (m_telemetry.refusal_reason.empty()) {
        if (m_telemetry.rays_traced == m_telemetry.ray_budget) {
            m_telemetry.refusal_reason = kBudgetExhausted;
        } else if (!m_manager.IsLive(m_scene)) {
            m_telemetry.refusal_reason = "Missing GI acceleration structure";
        }
    }
    const auto ambient = [&] {
        return glm::dvec3(EvaluateAmbientWithCaveIndirect(sky, pixel.normal, pixel.cave));
    };
    if (!m_telemetry.refusal_reason.empty()) {
        ++m_telemetry.ambient_fallbacks;
        return Shape(ambient(), look);
    }

    glm::dvec3 sum(0.0);
    std::uint32_t ambient_paths = 0;
    for (std::uint32_t path = 0; path < kPathsPerPixel; ++path) {
        if (const auto traced = TracePath(pixel, sky, path)) {
            sum += *traced;
        } else {
            ++ambient_paths;
        }
    }
    if (ambient_paths != 0) {
        sum += ambient() * static_cast<double>(ambient_paths);
    }
    return Shape(sum / static_cast<double>(kPathsPerPixel), look);
}

std::optional<glm::dvec3> HybridRtGiFrame::TracePath(const HybridRtGiPixel& pixel,
                                                     const SkyIrradianceSH& sky,
                                                     std::uint32_t path) {
    auto origin = pixel.position;
    auto normal = UnitNormal(pixel.normal);
    glm::dvec3 throughput(1.0);
    glm::dvec3 indirect(0.0);
    for (std::uint32_t bounce = 0; bounce < kMaxBounces; ++bounce) {
        std::optional<HybridRtGiSurface> surface;
        glm::dvec3 direction(0.0);
        if (m_telemetry.rays_traced < m_telemetry.ray_budget) {
            direction = CosineDirection(normal, path, bounce, pixel.sample_seed);
            constexpr double min_distance = 1.0e-4;
            ++m_telemetry.rays_traced;
            if (const auto hit =
                    m_manager.TraceReferenceRay(m_scene, {origin, direction, min_distance})) {
                origin += direction * hit->t;
                surface = m_lookup(*hit, origin);
            }
        } else if (m_telemetry.refusal_reason.empty()) {
            m_telemetry.refusal_reason = kBudgetExhausted;
        }
        if (!surface) {
            ++m_telemetry.ambient_fallbacks;
            if (bounce == 0) {
                return std::nullopt;
            }
            const auto ambient =
                EvaluateAmbientWithCaveIndirect(sky, glm::vec3(normal), pixel.cave);
            return indirect + throughput * glm::dvec3(ambient);
        }

        m_telemetry.used_fallback_only = false;
        // The cosine PDF cancels the Lambertian cosine/pi factor. Split the remaining
        // energy between the local irradiance estimate and the continuation so a uniform
        // white enclosure stays white even with multiple bounces.
        throughput *= glm::min(NonNegative(glm::dvec3(surface->albedo)), 1.0);
        const double weight = 1.0 / static_cast<double>(kMaxBounces - bounce);
        indirect += throughput * weight * NonNegative(glm::dvec3(surface->irradiance));
        throughput *= 1.0 - weight;
        if (throughput == glm::dvec3(0.0)) {
            break;
        }
        normal = UnitNormal(surface->normal);
        if (glm::dot(normal, direction) > 0.0) {
            normal = -normal;
        }
    }
    return indirect;
}

} // namespace Luminumbra::Rendering
