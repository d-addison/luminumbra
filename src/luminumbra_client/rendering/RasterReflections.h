#pragma once

#include <cstdint>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

enum class ReflectionQualityTier {
    Low,
    High,
    Ultra
};

enum class ReflectionSurfaceKind {
    Water,
    WetSurface,
    Glass,
    Metal
};

enum class ReflectionSource {
    Planar,
    ScreenSpace,
    ProbeFallback,
    SkyFallback
};

struct ReflectionTierPolicy {
    std::uint32_t max_trace_steps = 0;
    bool allow_planar_water = false;
    float max_roughness = 0.0f;
    float probe_mip_bias = 0.0f;
    float edge_blend_width = 0.0f;
};

struct ReflectionSampleInput {
    ReflectionSurfaceKind surface_kind = ReflectionSurfaceKind::Water;
    float roughness = 0.0f;
    glm::vec2 screen_uv{0.5f, 0.5f};
    bool ssr_hit = false;
    float ssr_confidence = 0.0f;
    glm::vec3 ssr_color{0.0f, 0.0f, 0.0f};
    bool planar_available = false;
    glm::vec3 planar_color{0.0f, 0.0f, 0.0f};
    glm::vec3 probe_color{0.0f, 0.0f, 0.0f};
    glm::vec3 sky_fallback_color{0.0f, 0.0f, 0.0f};
    bool disable_probe_fallback_for_testing = false;
};

struct ReflectionResolveResult {
    glm::vec3 color{0.0f, 0.0f, 0.0f};
    ReflectionSource source_used = ReflectionSource::ProbeFallback;
    float ssr_weight = 0.0f;
    float probe_weight = 0.0f;
    bool fell_back_to_probe = false;
    bool is_black_miss = false;
};

// Returns the deterministic per-tier raster reflection policy used as the
// reference stack for water, wet surfaces, glass, and metals.
ReflectionTierPolicy GetReflectionTierPolicy(ReflectionQualityTier tier);

// Resolves a single reflection sample through the tiered raster stack
// (planar water where enabled -> screen-space reflection with smooth edge and
// confidence fade -> environment probe -> sky fallback).
ReflectionResolveResult ResolveRasterReflection(ReflectionQualityTier tier,
                                                const ReflectionSampleInput& input);

// Verifies the fallback-chain invariant: whenever probe or sky energy is
// present in the input, resolution must remain finite, energy-conserving, and
// must never yield a black miss.
bool VerifyReflectionFallbackChain(const ReflectionResolveResult& res,
                                   const ReflectionSampleInput& input);

} // namespace Luminumbra::Rendering
