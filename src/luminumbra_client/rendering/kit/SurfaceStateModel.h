#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace Luminumbra::Rendering::SurfaceStateModel {

[[nodiscard]] inline float Unit(float value) {
    return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
}

[[nodiscard]] inline float Smooth(float value) {
    const float x = Unit(value);
    return x * x * (3.f - 2.f * x);
}

struct CombustionResponse {
    float char_fraction = 0;
    float ember_glow = 0;
};

// Heat is temperature relative to the material's maximum.
// Scale a bounded emissive colour by relative radiated power. Residual heat
// already decays in the simulation, so the countdown only gates emission.
[[nodiscard]] inline CombustionResponse
Combustion(float heat, float char_progress, bool burning, bool embers) {
    const float temperature = Unit(heat);
    const float squared = temperature * temperature;
    return {Unit(char_progress), burning || embers ? squared * squared : 0.f};
}

struct ColdExposure {
    float ambient_c = 0;
    float sky_visibility = 1;
    float normal_up = 1;
    float collection = 1;
    float snow_cover = 0;
    float film = 0;
    float pores = 0;
};

// Lying snow is the renderer's only sign of freezing air. A thin cover
// already implies it, and no snow means no frost.
[[nodiscard]] inline float FreezingFromSnow(float snow_cover) {
    return Smooth(4.f * Unit(snow_cover));
}

struct FrozenCover {
    float snow = 0;
    float frost = 0;
    float ice = 0;
};

// Sample the existing accumulated snow and water reservoirs. Use the same
// collection-before-occlusion order as localSnowCover. Ice needs a level film.
// The three masks composite in order (ice, frost, snow), never additively.
[[nodiscard]] inline FrozenCover Freeze(const ColdExposure& exposure) {
    const float up = Unit(exposure.normal_up);
    const float cold = Smooth(-exposure.ambient_c / 5.f);
    const float visible = Unit(exposure.sky_visibility) * up * cold;
    const auto deposit = [&](float reservoir) {
        return visible * Unit(Unit(reservoir) * exposure.collection);
    };
    return {deposit(exposure.snow_cover), deposit(exposure.pores), deposit(exposure.film) * up};
}

struct SurfaceModulation {
    float albedo_scale = 1;
    float roughness_gain = 0; // fraction of remaining headroom to matte
    float char_fraction = 0;
};

// FNV-1a, so a named material keeps its zone in every build.
[[nodiscard]] constexpr std::uint32_t ZoneId(std::string_view material) {
    std::uint32_t hash = 2166136261u;
    for (const char character : material)
        hash = (hash ^ static_cast<unsigned char>(character)) * 16777619u;
    return hash;
}

// Zone IDs are stable across UV seams, LODs and frames. Integer mixing keeps
// neighbouring zones distinct without noise textures or a mutable RNG.
[[nodiscard]] inline SurfaceModulation
Modulate(std::uint32_t zone, float grime, float wear, float char_progress) {
    auto bits = zone * 0x9e3779b9u;
    bits ^= bits >> 16;
    const float weight = .75f + static_cast<float>(bits & 0xffffu) * (.25f / 65535.f);
    const float soil = weight * Unit(grime);
    const float scuff = weight * Unit(wear);
    const float charred = Unit(char_progress);
    return {1.f - .28f * soil - .12f * scuff,
            1.f - (1.f - .25f * soil - .15f * scuff) * (1.f - .65f * charred),
            charred};
}

struct ContactSample {
    bool grounded = false;
    float height_above_ground = 0; // signed metres
    float blend_band = 0;          // metres, zero disables the skirt
    float terrain_up = 1;
    float normal_agreement = 1; // dot of geometric prop and terrain normals
};

struct ContactWeights {
    float material = 0;
    float normal = 0;
};

// Cellars and caves lie under the terrain surface. Its soil stays outside.
inline constexpr float kContactCellar = 2.5f;

[[nodiscard]] inline ContactWeights Contact(const ContactSample& sample) {
    if (!sample.grounded || !std::isfinite(sample.height_above_ground) ||
        !std::isfinite(sample.blend_band) || sample.blend_band <= 0 ||
        sample.height_above_ground >= sample.blend_band)
        return {};
    const float height = std::max(0.f, sample.height_above_ground);
    const float outside = Smooth(sample.height_above_ground + kContactCellar);
    const float skirt =
        Smooth(1.f - height / sample.blend_band) * Unit(sample.terrain_up) * outside;
    return {skirt, skirt * Smooth(sample.normal_agreement)};
}

} // namespace Luminumbra::Rendering::SurfaceStateModel
