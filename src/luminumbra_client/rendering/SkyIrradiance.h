#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

inline constexpr std::size_t kSkyIrradianceSHBandCount = 9;

// Atmospheric sky inputs projected into L2 spherical harmonics irradiance.
// Color fields are linear RGB radiance values; sun_direction is in world space
// (Y-up) and normalized internally during projection.
struct SkyAtmosphereSample {
    glm::vec3 sun_direction{0.0f, 1.0f, 0.0f};
    glm::vec3 zenith_color{0.10f, 0.22f, 0.48f};
    glm::vec3 horizon_color{0.28f, 0.36f, 0.46f};
    glm::vec3 ground_bounce_color{0.07f, 0.065f, 0.055f};
    glm::vec3 sun_color{0.55f, 0.52f, 0.46f};
    float time_of_day_hours = 12.0f;
    float overcast_factor = 0.0f;

    bool operator==(const SkyAtmosphereSample&) const = default;
};

// Nine-band (L0..L2) real spherical harmonic RGB irradiance representation.
// Coefficients store cosine-lobe-convolved irradiance bands ready for direct
// evaluation against world-space surface normals.
struct SkyIrradianceSH {
    std::array<glm::vec3, kSkyIrradianceSHBandCount> coefficients{};
    glm::vec3 horizon_color{0.0f, 0.0f, 0.0f};

    // Bit-exact 64-bit FNV-1a hash over canonicalized IEEE-754 finite words of
    // all 9 SH coefficient vectors and horizon_color.
    [[nodiscard]] std::uint64_t deterministic_hash() const noexcept;

    bool operator==(const SkyIrradianceSH&) const = default;
};

// Surface-local cave and interior indirect lighting parameters.
// Intentionally carries no camera position or view vector so indirect light
// stays strictly camera-invariant across player movement and rotation.
struct CaveIndirectParams {
    float sky_visibility = 1.0f;
    float cave_depth_meters = 0.0f;
    glm::vec3 biome_ambient_tint{0.78f, 0.84f, 0.94f};
    float night_readability_floor = 0.035f;

    bool operator==(const CaveIndirectParams&) const = default;
};

// Builds a deterministic sky sample for the given 24-hour clock time and
// overcast factor in [0, 1].
[[nodiscard]] SkyAtmosphereSample
SampleSkyAtmosphereForTimeOfDay(float time_of_day_hours, float overcast_factor = 0.0f) noexcept;

// Projects a sky/atmosphere sample into L2 SH irradiance using deterministic
// Fibonacci-sphere quadrature over both upper and lower hemispheres.
[[nodiscard]] SkyIrradianceSH ProjectSkyIrradianceSH(const SkyAtmosphereSample& sample) noexcept;

// Evaluates non-negative, NaN-free diffuse sky irradiance for a world-space
// surface normal from projected L2 SH coefficients.
[[nodiscard]] glm::vec3 EvaluateIrradiance(const SkyIrradianceSH& sh,
                                           const glm::vec3& world_normal) noexcept;

// Evaluates camera-invariant ambient irradiance combining SH sky irradiance
// with smooth cave-mouth bounce and a deep-interior night-readability floor.
// Serves as the deterministic raster fallback for ray-traced global illumination.
[[nodiscard]] glm::vec3 EvaluateAmbientWithCaveIndirect(const SkyIrradianceSH& sky,
                                                        const glm::vec3& world_normal,
                                                        const CaveIndirectParams& cave) noexcept;

// Rec.709 linear RGB luminance helper.
[[nodiscard]] float ComputeIrradianceLuminance(const glm::vec3& rgb) noexcept;

} // namespace Luminumbra::Rendering
