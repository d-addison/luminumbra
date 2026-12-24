#pragma once

#include "rendering/LightingCapabilities.h"
#include "rendering/RasterReflections.h"
#include "rendering/rhi/AccelerationStructure.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

struct HybridReflectionSample {
    ReflectionSampleInput raster;
    // World-space inputs. The view vector points from the surface toward the camera.
    glm::dvec3 position{0.0};
    glm::dvec3 normal{0.0, 1.0, 0.0};
    glm::dvec3 view{0.0, 1.0, 0.0};
};

struct HybridReflectionResult {
    // Preserve the entire raster decision, including its source and internal weights.
    ReflectionResolveResult raster;
    glm::vec3 color{0.0F};
    float rt_weight = 0.0F;
};

struct HybridReflectionTelemetry {
    std::uint32_t rays_traced = 0;
    std::uint32_t ray_budget = 0;
    // Count pixels resolved entirely by raster. Clamped pixels are a subset.
    std::uint64_t raster_fallbacks = 0;
    std::uint64_t budget_clamped_pixels = 0;
};

// One serial resolver per frame, shared across all reflective surfaces. The acceleration
// manager must outlive the resolver. Low and High never trace. The UltraRt ceiling equals
// one ray per 2x2 pixels at 1080p and the caller can reduce it for a tighter frame budget.
class HybridRtReflections {
public:
    static constexpr std::uint32_t kUltraRtRayBudget = 960U * 540U;

    // Supply incoming linear radiance for the closest hit, or nullopt for missing shading.
    using ShadeHit = std::function<std::optional<glm::vec3>(const Rhi::ReferenceRay&,
                                                            const Rhi::ReferenceRayHit&)>;

    HybridRtReflections(const LightingTierPlan& plan,
                        const Rhi::AccelerationStructureManager& manager,
                        Rhi::TlasHandle scene,
                        ShadeHit shade_hit,
                        std::uint32_t ray_limit = kUltraRtRayBudget);
    HybridRtReflections(const HybridRtReflections&) = delete;
    HybridRtReflections& operator=(const HybridRtReflections&) = delete;

    [[nodiscard]] LightingRefusalCode RefusalCode() const noexcept;
    [[nodiscard]] std::string_view RefusalReason() const noexcept;
    [[nodiscard]] const HybridReflectionTelemetry& Telemetry() const noexcept;
    [[nodiscard]] HybridReflectionResult Resolve(const HybridReflectionSample& sample);

private:
    const Rhi::AccelerationStructureManager& m_manager;
    Rhi::TlasHandle m_scene;
    ShadeHit m_shade_hit;
    ReflectionQualityTier m_raster_tier = ReflectionQualityTier::Low;
    LightingRefusalCode m_refusal = LightingRefusalCode::None;
    HybridReflectionTelemetry m_telemetry;
};

} // namespace Luminumbra::Rendering
