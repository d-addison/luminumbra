#include "luminumbra_client/rendering/RasterReflections.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Rendering {
namespace {

constexpr float kEnergyEpsilon = 1.0e-5f;
constexpr float kWeightEpsilon = 1.0e-4f;
constexpr float kWeightConservationTolerance = 1.0e-3f;
constexpr float kEdgeGuardMargin = 0.012f;

bool IsFiniteVec3(const glm::vec3& value) {
    return std::isfinite(value.r) && std::isfinite(value.g) && std::isfinite(value.b);
}

glm::vec3 SanitizeColor(const glm::vec3& color) {
    const float r = std::isfinite(color.r) ? std::max(color.r, 0.0f) : 0.0f;
    const float g = std::isfinite(color.g) ? std::max(color.g, 0.0f) : 0.0f;
    const float b = std::isfinite(color.b) ? std::max(color.b, 0.0f) : 0.0f;
    return {r, g, b};
}

bool HasEnergy(const glm::vec3& color) {
    const glm::vec3 safe = SanitizeColor(color);
    return safe.r > kEnergyEpsilon || safe.g > kEnergyEpsilon || safe.b > kEnergyEpsilon;
}

float SanitizeRoughness(float roughness) {
    if (!std::isfinite(roughness)) {
        return 1.0f;
    }
    return std::clamp(roughness, 0.0f, 1.0f);
}

float SanitizeConfidence(float confidence) {
    if (!std::isfinite(confidence)) {
        return 0.0f;
    }
    return std::clamp(confidence, 0.0f, 1.0f);
}

float ComputeScreenEdgeFactor(const glm::vec2& uv, float edge_blend_width) {
    if (!std::isfinite(uv.x) || !std::isfinite(uv.y)) {
        return 0.0f;
    }
    const float dist_x = std::min(uv.x, 1.0f - uv.x);
    const float dist_y = std::min(uv.y, 1.0f - uv.y);
    const float edge_dist = std::min(dist_x, dist_y);
    if (edge_dist <= kEdgeGuardMargin) {
        return 0.0f;
    }
    const float safe_width = std::max(edge_blend_width, kEdgeGuardMargin + 1.0e-4f);
    if (edge_dist >= safe_width) {
        return 1.0f;
    }
    const float t = (edge_dist - kEdgeGuardMargin) / (safe_width - kEdgeGuardMargin);
    return t * t * (3.0f - 2.0f * t);
}

struct FallbackSample {
    glm::vec3 color{0.0f, 0.0f, 0.0f};
    ReflectionSource source = ReflectionSource::ProbeFallback;
    bool has_energy = false;
};

FallbackSample ResolveFallbackSample(const ReflectionSampleInput& input) {
    FallbackSample fallback;
    if (input.disable_probe_fallback_for_testing) {
        return fallback;
    }
    if (HasEnergy(input.probe_color)) {
        fallback.color = SanitizeColor(input.probe_color);
        fallback.source = ReflectionSource::ProbeFallback;
        fallback.has_energy = true;
        return fallback;
    }
    if (HasEnergy(input.sky_fallback_color)) {
        fallback.color = SanitizeColor(input.sky_fallback_color);
        fallback.source = ReflectionSource::SkyFallback;
        fallback.has_energy = true;
        return fallback;
    }
    fallback.source = ReflectionSource::SkyFallback;
    return fallback;
}

} // namespace

ReflectionTierPolicy GetReflectionTierPolicy(ReflectionQualityTier tier) {
    switch (tier) {
        case ReflectionQualityTier::Low:
            return {16U, false, 0.35f, 1.0f, 0.16f};
        case ReflectionQualityTier::High:
            return {48U, true, 0.55f, 0.5f, 0.12f};
        case ReflectionQualityTier::Ultra:
            return {96U, true, 0.75f, 0.0f, 0.08f};
    }
    return {16U, false, 0.35f, 1.0f, 0.16f};
}

ReflectionResolveResult ResolveRasterReflection(ReflectionQualityTier tier,
                                                const ReflectionSampleInput& input) {
    const ReflectionTierPolicy policy = GetReflectionTierPolicy(tier);
    const FallbackSample fallback = ResolveFallbackSample(input);
    const glm::vec3 safe_planar = SanitizeColor(input.planar_color);

    if (input.surface_kind == ReflectionSurfaceKind::Water && policy.allow_planar_water &&
        input.planar_available && HasEnergy(safe_planar)) {
        ReflectionResolveResult result;
        result.color = safe_planar;
        result.source_used = ReflectionSource::Planar;
        result.ssr_weight = 0.0f;
        result.probe_weight = 0.0f;
        result.fell_back_to_probe = false;
        result.is_black_miss = false;
        return result;
    }

    const float roughness = SanitizeRoughness(input.roughness);
    const float confidence = SanitizeConfidence(input.ssr_confidence);
    const bool ssr_eligible = input.ssr_hit && roughness <= policy.max_roughness;
    const float edge_factor = ComputeScreenEdgeFactor(input.screen_uv, policy.edge_blend_width);
    const float raw_ssr_weight =
        ssr_eligible ? std::clamp(edge_factor * confidence, 0.0f, 1.0f) : 0.0f;
    const glm::vec3 safe_ssr = SanitizeColor(input.ssr_color);

    ReflectionResolveResult result;
    if (raw_ssr_weight >= 1.0f - kWeightEpsilon) {
        result.color = safe_ssr;
        result.source_used = ReflectionSource::ScreenSpace;
        result.ssr_weight = 1.0f;
        result.probe_weight = 0.0f;
        result.fell_back_to_probe = false;
        result.is_black_miss = false;
        return result;
    }

    if (input.disable_probe_fallback_for_testing) {
        result.ssr_weight = raw_ssr_weight <= kWeightEpsilon ? 0.0f : raw_ssr_weight;
        result.probe_weight = 0.0f;
        result.color = safe_ssr * result.ssr_weight;
        result.source_used = ReflectionSource::ScreenSpace;
        result.fell_back_to_probe = false;
        result.is_black_miss = !HasEnergy(result.color);
        return result;
    }

    if (raw_ssr_weight <= kWeightEpsilon) {
        result.color = fallback.color;
        result.source_used = fallback.source;
        result.ssr_weight = 0.0f;
        result.probe_weight = 1.0f;
        result.fell_back_to_probe = true;
        result.is_black_miss = !HasEnergy(result.color);
        return result;
    }

    result.ssr_weight = raw_ssr_weight;
    result.probe_weight = 1.0f - raw_ssr_weight;
    result.color = safe_ssr * result.ssr_weight + fallback.color * result.probe_weight;
    result.source_used =
        result.ssr_weight >= result.probe_weight ? ReflectionSource::ScreenSpace : fallback.source;
    result.fell_back_to_probe = true;
    result.is_black_miss = !HasEnergy(result.color) && !fallback.has_energy;
    return result;
}

bool VerifyReflectionFallbackChain(const ReflectionResolveResult& res,
                                   const ReflectionSampleInput& input) {
    if (!IsFiniteVec3(res.color) || res.color.r < 0.0f || res.color.g < 0.0f ||
        res.color.b < 0.0f) {
        return false;
    }
    if (!std::isfinite(res.ssr_weight) || !std::isfinite(res.probe_weight) ||
        res.ssr_weight < 0.0f || res.ssr_weight > 1.0f || res.probe_weight < 0.0f ||
        res.probe_weight > 1.0f) {
        return false;
    }

    const bool fallback_energy_available =
        HasEnergy(input.probe_color) || HasEnergy(input.sky_fallback_color);
    if (!fallback_energy_available) {
        return true;
    }

    if (res.is_black_miss) {
        return false;
    }
    if (res.source_used == ReflectionSource::Planar) {
        return HasEnergy(res.color);
    }

    const float total_weight = res.ssr_weight + res.probe_weight;
    if (total_weight < 1.0f - kWeightConservationTolerance ||
        total_weight > 1.0f + kWeightConservationTolerance) {
        return false;
    }

    if (res.ssr_weight <= kWeightEpsilon) {
        return res.fell_back_to_probe && res.probe_weight >= 1.0f - kWeightConservationTolerance &&
               HasEnergy(res.color);
    }

    if (res.ssr_weight < 1.0f - kWeightEpsilon) {
        return res.fell_back_to_probe && res.probe_weight > 0.0f;
    }

    return true;
}

} // namespace Luminumbra::Rendering
