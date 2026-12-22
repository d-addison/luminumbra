#pragma once

#include "rendering/LookModel.h"
#include "rendering/SkyIrradiance.h"
#include "rendering/rhi/AccelerationStructure.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

struct HybridRtGiPixel {
    glm::dvec3 position{0.0};
    glm::vec3 normal{0.0F, 1.0F, 0.0F};
    CaveIndirectParams cave{};
    std::uint32_t sample_seed = 0;
};

// Scene-linear irradiance estimate before applying the hit's diffuse reflectance.
// Resolve world-space shading data from the committed instance, triangle and hit point.
struct HybridRtGiSurface {
    glm::vec3 normal{0.0F, 1.0F, 0.0F};
    glm::vec3 albedo{1.0F};
    glm::vec3 irradiance{0.0F};
};

using HybridRtGiLookup =
    std::function<std::optional<HybridRtGiSurface>(const Rhi::ReferenceRayHit&, const glm::dvec3&)>;

struct HybridRtGiTelemetry {
    std::uint32_t rays_traced = 0;
    std::uint32_t ray_budget = 0;
    // Count paths completed with ambient, including one per entirely untraced pixel.
    std::uint64_t ambient_fallbacks = 0;
    bool used_fallback_only = true;
    std::string refusal_reason;
};

// One owner per frame. Evaluate each pixel once in stable order against the same live scene.
// Low and High are ambient-only. UltraRt can spend up to one full-HD ray buffer per frame.
class HybridRtGiFrame {
public:
    static constexpr std::uint32_t kPathsPerPixel = 8;
    static constexpr std::uint32_t kMaxBounces = 2;
    static constexpr std::uint32_t kMaxFrameRays = 1920 * 1080;

    HybridRtGiFrame(const LightingTierPlan& plan,
                    const Rhi::AccelerationStructureManager& manager,
                    Rhi::TlasHandle scene,
                    HybridRtGiLookup lookup,
                    std::uint32_t frame_limit = kMaxFrameRays);
    HybridRtGiFrame(const HybridRtGiFrame&) = delete;
    HybridRtGiFrame& operator=(const HybridRtGiFrame&) = delete;

    // Returns diffuse indirect irradiance, before receiver albedo. Supply the parameters
    // resolved by LookModel for this biome and scene. Shaping happens once after integration.
    [[nodiscard]] glm::vec3 Evaluate(const HybridRtGiPixel& pixel,
                                     const SkyIrradianceSH& sky,
                                     const LookParameters& look = {});

    [[nodiscard]] const HybridRtGiTelemetry& Telemetry() const noexcept {
        return m_telemetry;
    }

private:
    // A primary miss can share the pixel's single ambient evaluation.
    std::optional<glm::dvec3>
    TracePath(const HybridRtGiPixel& pixel, const SkyIrradianceSH& sky, std::uint32_t path);

    const Rhi::AccelerationStructureManager& m_manager;
    Rhi::TlasHandle m_scene;
    HybridRtGiLookup m_lookup;
    HybridRtGiTelemetry m_telemetry;
};

} // namespace Luminumbra::Rendering
