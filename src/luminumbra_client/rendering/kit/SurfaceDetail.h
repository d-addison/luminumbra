#pragma once

#include "SurfaceStateModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>

namespace Luminumbra::Rendering::SurfaceStateModel {

enum class Grain : std::uint8_t {
    ClothWeave,
    WoodGrain,
    LeatherGrain,
    StoneGrain,
    None
};

// One wrapping linear RGBA8 array. RG encode tangent normal XY, B is
// roughness centred on 0.5, A is height (white is high). Layer = Grain.
struct GrainDescriptor {
    float repeats_per_metre;
    float normal_scale;
    float roughness_scale;
};

inline constexpr auto kGrains = std::to_array<GrainDescriptor>({
    {16.f, .35f, .12f},
    {4.f, .22f, .08f},
    {10.f, .30f, .10f},
    {3.f, .45f, .16f},
});
static_assert(kGrains.size() == static_cast<std::size_t>(Grain::None));

struct SurfaceView {
    float distance_m = 0;
    unsigned lod = 0;
    bool merged_proxy = false;
};

inline constexpr float kParallaxEnd = 5.f;
inline constexpr float kDetailEnd = 20.f;
inline constexpr float kFinishEnd = 40.f;
inline constexpr int kMaxParallaxSteps = 24;

// LOD1 retains filtered grain and finish. LOD2 and proxies use the base BRDF.
[[nodiscard]] inline float Fade(SurfaceView view, float cutoff) {
    if (view.merged_proxy || view.lod >= 2 || !std::isfinite(view.distance_m) ||
        !std::isfinite(cutoff) || cutoff <= 0)
        return 0;
    return Smooth(4.f * (1.f - std::max(0.f, view.distance_m) / cutoff));
}

struct DetailRequest {
    Grain grain = Grain::None;
    float mask = 1;
    int parallax_steps = 0;
    float height_uv = 0;
};

// Two vec4 lanes in the shader contract. The integral layer and step count
// are exactly representable. A negative layer skips the texture access.
struct alignas(16) DetailParameters {
    float layer = -1, repeats_per_metre = 0, normal_scale = 0, roughness_scale = 0;
    float mip_bias = 0, height_uv = 0, steps = 0, fade = 0;
};
static_assert(sizeof(DetailParameters) == 32);
static_assert(offsetof(DetailParameters, mip_bias) == 16);

[[nodiscard]] inline DetailParameters Detail(SurfaceView view, DetailRequest request) {
    const auto layer = static_cast<std::size_t>(request.grain);
    const float fade = Fade(view, kDetailEnd) * Unit(request.mask);
    if (layer >= kGrains.size() || fade <= 0)
        return {};
    const auto& grain = kGrains.at(layer);
    DetailParameters result;
    result.layer = static_cast<float>(layer);
    result.repeats_per_metre = grain.repeats_per_metre;
    result.normal_scale = grain.normal_scale;
    result.roughness_scale = grain.roughness_scale;
    result.mip_bias = 3.f * Unit(view.distance_m / kDetailEnd) + static_cast<float>(view.lod);
    result.fade = fade;
    if (view.lod == 0 && request.parallax_steps > 0) {
        result.height_uv =
            std::min(.04f, Unit(request.height_uv)) * Unit(request.mask) * Fade(view, kParallaxEnd);
        if (result.height_uv > 0)
            result.steps =
                static_cast<float>(std::clamp(request.parallax_steps, 4, kMaxParallaxSteps));
    }
    return result;
}

struct TangentRoughness {
    float roughness_t;
    float roughness_b;
};

// Reciprocal stretch keeps alpha_t * alpha_b = roughness^4 for GGX.
// Cap stretch before dividing so a wide axis never clips independently.
[[nodiscard]] inline TangentRoughness
Anisotropy(SurfaceView view, float roughness, float strength) {
    const float r = Unit(roughness);
    const float amount = Unit(std::abs(strength)) * Fade(view, kFinishEnd);
    if (r == 0 || amount == 0)
        return {r, r};
    const float wide = std::min(1.f, r * (1.f + amount));
    const float narrow = r * (r / wide);
    return strength < 0 ? TangentRoughness{narrow, wide} : TangentRoughness{wide, narrow};
}

// Normalized GGX distribution for a unit half-vector in the tangent frame.
// Apply a finite width only when evaluating the distribution at mirror limits.
[[nodiscard]] inline float Distribution(TangentRoughness axes, float ht, float hb, float hn) {
    if (!std::isfinite(ht) || !std::isfinite(hb) || !std::isfinite(hn) || hn <= 0)
        return 0;
    const auto alpha = [](float roughness) {
        const float r = Unit(roughness);
        return std::max(.001f, r * r);
    };
    const float at = alpha(axes.roughness_t);
    const float ab = alpha(axes.roughness_b);
    const float x = ht / at;
    const float y = hb / ab;
    const float d = std::max(1.f, x * x + y * y + hn * hn);
    return 1.f / (std::numbers::pi_v<float> * at * ab * d * d);
}

struct MetalFilm {
    float metallic = 0;
    float strength = 0;
    float ior = 1.3f;
    float thickness_nm = 400;
};

// Periodic cubic approximation of (1 - cos(2*pi*cycles))/2. Fold the
// optical path into a half cycle to avoid platform-specific trig.
[[nodiscard]] inline float Interference(float cycles) {
    const float t = cycles - std::floor(cycles);
    return Smooth(2.f * std::min(t, 1.f - t));
}

// Multiply conductor F0 by this linear RGB tint. Destructive interference
// only attenuates reflection, leaving the base diffuse budget untouched.
[[nodiscard]] inline std::array<float, 3>
Iridescence(SurfaceView view, MetalFilm film, float view_cosine) {
    const float amount = Unit(film.metallic) * Unit(film.strength) * Fade(view, kFinishEnd);
    if (amount <= 0 || !std::isfinite(film.ior) || !std::isfinite(film.thickness_nm) ||
        film.thickness_nm <= 0 || !std::isfinite(view_cosine))
        return {1, 1, 1};
    const float n = std::clamp(film.ior, 1.2f, 1.8f);
    const float cosine = Unit(view_cosine);
    const float path = 2.f * std::clamp(film.thickness_nm, 100.f, 800.f) *
                       std::sqrt(n * n - 1.f + cosine * cosine);
    const auto tint = [&](float wavelength) {
        return 1.f - .85f * amount * Interference(path / wavelength);
    };
    return {tint(650), tint(530), tint(460)};
}

} // namespace Luminumbra::Rendering::SurfaceStateModel
