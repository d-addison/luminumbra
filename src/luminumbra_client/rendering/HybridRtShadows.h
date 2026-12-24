#pragma once

#include "rendering/LightingCapabilities.h"
#include "rendering/ShadowCascadeSchedule.h"
#include "rendering/rhi/AccelerationStructure.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

// Bind thin panes by generation-checked mesh handle. Their triangles have coverage
// in the acceleration structure, so each intersection can attenuate the light.
struct ShadowGlassPane {
    Rhi::BlasHandle blas;
    glm::vec3 unit_tint{1.0F};
    float thickness = 1.0F;
};

struct HybridShadowScene {
    const Rhi::AccelerationStructureManager& manager;
    // Supply an empty handle for a receiver outside streamed ray coverage.
    Rhi::TlasHandle tlas;
    std::span<const ShadowGlassPane> glass{};
};

// Pre-sampled linear RGB transmission (visibility times tint). Supply the selected
// cascade's sample from its matching depth layer and matrix. Only the scheduled
// member is read. An index past the last split selects distant terrain alone.
struct RasterSunShadow {
    std::size_t cascade = 0;
    glm::vec3 refreshed{1.0F};
    glm::vec3 cached{1.0F};
    float encoded_surface_ao = 1.0F;
    // Independent terrain occlusion beyond ray coverage, shared by both paths.
    float distant_visibility = 1.0F;
};

struct ShadowRayCounters {
    std::uint32_t rays_cast = 0;
    std::uint32_t ray_budget = 0;
    bool budget_exceeded = false;
};

enum class ShadowSource : std::uint8_t {
    RasterTier,
    RasterDistant,
    RasterMissingScene,
    RasterInvalidInput,
    RasterBudget,
    ReferenceRay
};

struct HybridShadowResult {
    glm::vec3 raster{1.0F};
    glm::vec3 transmission{1.0F};
    ShadowSource source = ShadowSource::RasterTier;

    [[nodiscard]] bool RtApplied() const noexcept {
        return source == ShadowSource::ReferenceRay;
    }
};

// Label intended differences from the scene fixture independently of measured error.
enum class ShadowRegion : std::uint8_t {
    Standard,
    Penumbra,
    AlphaTestedFoliage,
    GlassTint
};

enum class ShadowParityVerdict : std::uint8_t {
    WithinBounds,
    OutsideBounds,
    ExcludedRegion
};

struct ShadowParity {
    float max_channel_error = 0.0F;
    float bound = 0.0F;
    ShadowParityVerdict verdict = ShadowParityVerdict::OutsideBounds;
};

// Raster fallback must be exact everywhere. Allow one 8-bit transmission step on
// traced samples outside the explicitly marked improvement regions.
[[nodiscard]] ShadowParity
EvaluateShadowParity(const HybridShadowResult& result,
                     ShadowRegion region = ShadowRegion::Standard) noexcept;

// One evaluator per frame. Sun and local lights share the cap, including every
// continuation through glass. UltraRt allows one ray per 1080p pixel by default.
// A device limit can lower the cap. Low and High always have zero ray budget.
class HybridRtShadows {
public:
    static constexpr std::uint32_t kUltraRayBudget = 1920u * 1080u;

    HybridRtShadows(const LightingTierPlan& plan,
                    ShadowCascadeSchedule& schedule,
                    const ShadowCascadeSchedule::Inputs& frame,
                    std::uint32_t ray_limit = kUltraRayBudget);

    [[nodiscard]] std::string_view RefusalReason() const noexcept {
        return m_refusal_reason;
    }
    [[nodiscard]] ShadowRayCounters Counters() const noexcept {
        return m_counters;
    }
    [[nodiscard]] ShadowCascadeSchedule::Mask CascadeUpdates() const noexcept {
        return m_updates;
    }

    [[nodiscard]] HybridShadowResult EvaluateSun(const HybridShadowScene& scene,
                                                 const glm::dvec3& receiver,
                                                 const RasterSunShadow& raster);

    // Use white for lights without a raster atlas tile.
    [[nodiscard]] HybridShadowResult EvaluateLocal(const HybridShadowScene& scene,
                                                   const glm::dvec3& receiver,
                                                   const glm::dvec3& light_position,
                                                   const glm::vec3& atlas_transmission);

private:
    [[nodiscard]] HybridShadowResult
    Trace(const HybridShadowScene& scene, Rhi::ReferenceRay ray, const glm::vec3& raster);

    ShadowCascadeSchedule::Mask m_updates;
    glm::dvec3 m_toward_sun;
    bool m_rt_enabled = false;
    std::string m_refusal_reason;
    ShadowRayCounters m_counters;
};

} // namespace Luminumbra::Rendering
