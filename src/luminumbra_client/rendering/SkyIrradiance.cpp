#include "luminumbra_client/rendering/SkyIrradiance.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;
constexpr double kFourPi = 4.0 * kPi;
constexpr double kGoldenAngle = kPi * (3.0 - 2.23606797749978969641);

// Orthonormal real spherical harmonic basis constants for bands L0..L2.
constexpr double kShC0 = 0.28209479177387814347;  // 0.5 * sqrt(1 / pi)
constexpr double kShC1 = 0.48860251190291992159;  // sqrt(3 / (4 * pi))
constexpr double kShC2A = 1.09254843059207907054; // 0.5 * sqrt(15 / pi)
constexpr double kShC2B = 0.31539156525252000603; // 0.25 * sqrt(5 / pi)
constexpr double kShC2C = 0.54627421529603953527; // 0.25 * sqrt(15 / pi)

// Ramamoorthi-Hanrahan Lambertian cosine-lobe zonal convolution factors.
constexpr double kCosineConvL0 = kPi;
constexpr double kCosineConvL1 = (2.0 * kPi) / 3.0;
constexpr double kCosineConvL2 = kPi * 0.25;

constexpr auto kCosineConvWeights = std::to_array<double>({
    kCosineConvL0,
    kCosineConvL1,
    kCosineConvL1,
    kCosineConvL1,
    kCosineConvL2,
    kCosineConvL2,
    kCosineConvL2,
    kCosineConvL2,
    kCosineConvL2,
});
static_assert(kCosineConvWeights.size() == kSkyIrradianceSHBandCount);

constexpr std::size_t kQuadratureSampleCount = 512;
constexpr float kCaveBounceDecayMeters = 16.0f;
constexpr float kPortalBounceAlbedo = 0.22f;
constexpr float kRec709Red = 0.2126f;
constexpr float kRec709Green = 0.7152f;
constexpr float kRec709Blue = 0.0722f;

constexpr std::uint64_t kFnv1aOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnv1aPrime = 1099511628211ULL;

struct Vec3d {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

[[nodiscard]] float SanitizeFinite(float value, float fallback) noexcept {
    return std::isfinite(value) ? value : fallback;
}

[[nodiscard]] glm::vec3 SanitizeNonNegativeColor(const glm::vec3& color) noexcept {
    return {
        std::max(0.0f, SanitizeFinite(color.x, 0.0f)),
        std::max(0.0f, SanitizeFinite(color.y, 0.0f)),
        std::max(0.0f, SanitizeFinite(color.z, 0.0f)),
    };
}

[[nodiscard]] glm::vec3 SanitizeFiniteVec3(const glm::vec3& v) noexcept {
    return {
        SanitizeFinite(v.x, 0.0f),
        SanitizeFinite(v.y, 0.0f),
        SanitizeFinite(v.z, 0.0f),
    };
}

[[nodiscard]] double WrapHours24(float hours) noexcept {
    const double finite_hours = static_cast<double>(SanitizeFinite(hours, 12.0f));
    double wrapped = std::fmod(finite_hours, 24.0);
    if (wrapped < 0.0) {
        wrapped += 24.0;
    }
    return wrapped;
}

[[nodiscard]] glm::vec3 SunDirectionForHours(float time_of_day_hours) noexcept {
    // Tilted solar great circle: 6h = east horizon, 12h = high noon, 18h = west horizon.
    constexpr double kArcRadius = 0.92;
    constexpr double kTiltZ = 0.39191835884530846; // sqrt(1 - 0.92^2)
    const double hours = WrapHours24(time_of_day_hours);
    const double angle = ((hours - 6.0) / 24.0) * kTwoPi;
    return {
        static_cast<float>(std::cos(angle) * kArcRadius),
        static_cast<float>(std::sin(angle) * kArcRadius),
        static_cast<float>(kTiltZ),
    };
}

[[nodiscard]] Vec3d NormalizeOrFallback(const glm::vec3& v, const Vec3d& fallback) noexcept {
    const double x = static_cast<double>(SanitizeFinite(v.x, 0.0f));
    const double y = static_cast<double>(SanitizeFinite(v.y, 0.0f));
    const double z = static_cast<double>(SanitizeFinite(v.z, 0.0f));
    const double len_sq = x * x + y * y + z * z;
    if (len_sq <= 1e-12 || !std::isfinite(len_sq)) {
        return fallback;
    }
    const double inv_len = 1.0 / std::sqrt(len_sq);
    return {x * inv_len, y * inv_len, z * inv_len};
}

[[nodiscard]] double SmoothstepDouble(double edge0, double edge1, double x) noexcept {
    if (edge1 <= edge0) {
        return (x >= edge1) ? 1.0 : 0.0;
    }
    const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

[[nodiscard]] float SmoothstepFloat(float edge0, float edge1, float x) noexcept {
    if (edge1 <= edge0) {
        return (x >= edge1) ? 1.0f : 0.0f;
    }
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

[[nodiscard]] glm::vec3 MixVec3(const glm::vec3& a, const glm::vec3& b, float t) noexcept {
    return a + (b - a) * t;
}

[[nodiscard]] Vec3d MixVec3d(const Vec3d& a, const Vec3d& b, double t) noexcept {
    return {
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t,
    };
}

[[nodiscard]] Vec3d ToVec3d(const glm::vec3& v) noexcept {
    return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)};
}

[[nodiscard]] std::array<double, kSkyIrradianceSHBandCount>
EvaluateShBasis(const Vec3d& dir) noexcept {
    std::array<double, kSkyIrradianceSHBandCount> basis{};
    basis[0] = kShC0;
    basis[1] = kShC1 * dir.y;
    basis[2] = kShC1 * dir.z;
    basis[3] = kShC1 * dir.x;
    basis[4] = kShC2A * dir.x * dir.y;
    basis[5] = kShC2A * dir.y * dir.z;
    basis[6] = kShC2B * (3.0 * dir.z * dir.z - 1.0);
    basis[7] = kShC2A * dir.x * dir.z;
    basis[8] = kShC2C * (dir.x * dir.x - dir.y * dir.y);
    return basis;
}

[[nodiscard]] std::uint32_t CanonicalFloatWord(float value) noexcept {
    static_assert(sizeof(float) == sizeof(std::uint32_t));
    if (!std::isfinite(value) || value == 0.0f) {
        return 0u;
    }
    return std::bit_cast<std::uint32_t>(value);
}

void HashFloatWord(std::uint64_t& state, float value) noexcept {
    const std::uint32_t word = CanonicalFloatWord(value);
    for (unsigned shift = 0u; shift < 32u; shift += 8u) {
        const auto byte = static_cast<std::uint8_t>((word >> shift) & 0xffu);
        state ^= static_cast<std::uint64_t>(byte);
        state *= kFnv1aPrime;
    }
}

void HashVec3(std::uint64_t& state, const glm::vec3& v) noexcept {
    HashFloatWord(state, v.x);
    HashFloatWord(state, v.y);
    HashFloatWord(state, v.z);
}

struct EffectiveDomeColors {
    Vec3d zenith{};
    Vec3d horizon{};
    Vec3d ground{};
    Vec3d sun{};
    Vec3d sun_dir{};
    double sun_scatter_scale = 0.0;
};

[[nodiscard]] EffectiveDomeColors PrepareDomeColors(const SkyAtmosphereSample& sample) noexcept {
    const glm::vec3 zenith_raw = SanitizeNonNegativeColor(sample.zenith_color);
    const glm::vec3 horizon_raw = SanitizeNonNegativeColor(sample.horizon_color);
    const glm::vec3 ground_raw = SanitizeNonNegativeColor(sample.ground_bounce_color);
    const glm::vec3 sun_raw = SanitizeNonNegativeColor(sample.sun_color);
    const float overcast = std::clamp(SanitizeFinite(sample.overcast_factor, 0.0f), 0.0f, 1.0f);

    const glm::vec3 cloud_deck =
        MixVec3(horizon_raw, (horizon_raw + zenith_raw) * 0.5f, 0.35f) * 0.85f;
    const glm::vec3 eff_zenith = MixVec3(zenith_raw, cloud_deck, overcast * 0.80f);
    const glm::vec3 eff_horizon = MixVec3(horizon_raw, cloud_deck, overcast * 0.45f);
    const glm::vec3 eff_ground = MixVec3(ground_raw, ground_raw * 0.80f, overcast);

    const glm::vec3 fallback_sun = SunDirectionForHours(sample.time_of_day_hours);
    const Vec3d sun_dir = NormalizeOrFallback(sample.sun_direction, ToVec3d(fallback_sun));
    const double sun_elev_weight = SmoothstepDouble(-0.15, 0.20, sun_dir.y);
    const double sun_scatter_scale = sun_elev_weight * (1.0 - 0.85 * static_cast<double>(overcast));

    return {
        ToVec3d(eff_zenith),
        ToVec3d(eff_horizon),
        ToVec3d(eff_ground),
        ToVec3d(sun_raw),
        sun_dir,
        sun_scatter_scale,
    };
}

[[nodiscard]] Vec3d SampleSkyDomeRadiance(const EffectiveDomeColors& dome,
                                          const Vec3d& direction) noexcept {
    if (direction.y >= 0.0) {
        const double zenith_t = std::pow(std::clamp(direction.y, 0.0, 1.0), 0.65);
        Vec3d radiance = MixVec3d(dome.horizon, dome.zenith, zenith_t);
        if (dome.sun_scatter_scale > 0.0) {
            const double dot_sun = direction.x * dome.sun_dir.x + direction.y * dome.sun_dir.y +
                                   direction.z * dome.sun_dir.z;
            const double cos_sun = std::max(0.0, dot_sun);
            const double cos_sun_sq = cos_sun * cos_sun;
            const double scatter_lobe =
                (0.25 * cos_sun_sq * cos_sun_sq + 0.08 * cos_sun) * dome.sun_scatter_scale;
            radiance.x += dome.sun.x * scatter_lobe;
            radiance.y += dome.sun.y * scatter_lobe;
            radiance.z += dome.sun.z * scatter_lobe;
        }
        return radiance;
    }

    const double ground_t = std::pow(std::clamp(-direction.y, 0.0, 1.0), 0.55);
    return MixVec3d(dome.horizon, dome.ground, ground_t);
}

} // namespace

std::uint64_t SkyIrradianceSH::deterministic_hash() const noexcept {
    std::uint64_t state = kFnv1aOffsetBasis;
    for (const glm::vec3& band : coefficients) {
        HashVec3(state, band);
    }
    HashVec3(state, horizon_color);
    return state;
}

SkyAtmosphereSample SampleSkyAtmosphereForTimeOfDay(float time_of_day_hours,
                                                    float overcast_factor) noexcept {
    const float wrapped_hours = static_cast<float>(WrapHours24(time_of_day_hours));
    const float clamped_overcast = std::clamp(SanitizeFinite(overcast_factor, 0.0f), 0.0f, 1.0f);
    const glm::vec3 sun_dir = SunDirectionForHours(wrapped_hours);

    const float day_weight = SmoothstepFloat(0.02f, 0.48f, sun_dir.y);
    const float twilight_weight = SmoothstepFloat(-0.22f, 0.02f, sun_dir.y) *
                                  (1.0f - SmoothstepFloat(0.08f, 0.42f, sun_dir.y));

    constexpr glm::vec3 kNightZenith{0.004f, 0.007f, 0.016f};
    constexpr glm::vec3 kNightHorizon{0.008f, 0.012f, 0.022f};
    constexpr glm::vec3 kNightGround{0.002f, 0.0025f, 0.004f};
    constexpr glm::vec3 kNightSun{0.0f, 0.0f, 0.0f};

    constexpr glm::vec3 kDayZenith{0.10f, 0.22f, 0.48f};
    constexpr glm::vec3 kDayHorizon{0.28f, 0.36f, 0.46f};
    constexpr glm::vec3 kDayGround{0.07f, 0.065f, 0.055f};
    constexpr glm::vec3 kDaySun{0.55f, 0.52f, 0.46f};

    constexpr glm::vec3 kTwilightZenith{0.045f, 0.070f, 0.16f};
    constexpr glm::vec3 kTwilightHorizon{0.34f, 0.16f, 0.075f};
    constexpr glm::vec3 kTwilightGround{0.040f, 0.028f, 0.020f};
    constexpr glm::vec3 kTwilightSun{0.42f, 0.20f, 0.08f};

    SkyAtmosphereSample sample;
    sample.sun_direction = sun_dir;
    sample.zenith_color =
        MixVec3(MixVec3(kNightZenith, kDayZenith, day_weight), kTwilightZenith, twilight_weight);
    sample.horizon_color =
        MixVec3(MixVec3(kNightHorizon, kDayHorizon, day_weight), kTwilightHorizon, twilight_weight);
    sample.ground_bounce_color =
        MixVec3(MixVec3(kNightGround, kDayGround, day_weight), kTwilightGround, twilight_weight);
    sample.sun_color =
        MixVec3(MixVec3(kNightSun, kDaySun, day_weight), kTwilightSun, twilight_weight);
    sample.time_of_day_hours = wrapped_hours;
    sample.overcast_factor = clamped_overcast;
    return sample;
}

SkyIrradianceSH ProjectSkyIrradianceSH(const SkyAtmosphereSample& sample) noexcept {
    const EffectiveDomeColors dome = PrepareDomeColors(sample);
    std::array<Vec3d, kSkyIrradianceSHBandCount> accum{};

    constexpr double kInvSamples = 1.0 / static_cast<double>(kQuadratureSampleCount);
    constexpr double kSolidAnglePerSample = kFourPi * kInvSamples;

    for (std::size_t index = 0; index < kQuadratureSampleCount; ++index) {
        const double y = 1.0 - 2.0 * (static_cast<double>(index) + 0.5) * kInvSamples;
        const double radius = std::sqrt(std::max(0.0, 1.0 - y * y));
        const double azimuth = static_cast<double>(index) * kGoldenAngle;
        const Vec3d dir{radius * std::cos(azimuth), y, radius * std::sin(azimuth)};

        const Vec3d radiance = SampleSkyDomeRadiance(dome, dir);
        const auto basis = EvaluateShBasis(dir);
        for (std::size_t band = 0; band < kSkyIrradianceSHBandCount; ++band) {
            const double weight = basis[band] * kSolidAnglePerSample;
            accum[band].x += radiance.x * weight;
            accum[band].y += radiance.y * weight;
            accum[band].z += radiance.z * weight;
        }
    }

    SkyIrradianceSH result;
    for (std::size_t band = 0; band < kSkyIrradianceSHBandCount; ++band) {
        const double conv = kCosineConvWeights[band];
        result.coefficients[band] = {
            static_cast<float>(accum[band].x * conv),
            static_cast<float>(accum[band].y * conv),
            static_cast<float>(accum[band].z * conv),
        };
    }
    result.horizon_color = {
        static_cast<float>(dome.horizon.x),
        static_cast<float>(dome.horizon.y),
        static_cast<float>(dome.horizon.z),
    };
    return result;
}

glm::vec3 EvaluateIrradiance(const SkyIrradianceSH& sh, const glm::vec3& world_normal) noexcept {
    const Vec3d normal = NormalizeOrFallback(world_normal, {0.0, 1.0, 0.0});
    const auto basis = EvaluateShBasis(normal);

    Vec3d irradiance{};
    for (std::size_t band = 0; band < kSkyIrradianceSHBandCount; ++band) {
        const glm::vec3 coeff = SanitizeFiniteVec3(sh.coefficients[band]);
        irradiance.x += static_cast<double>(coeff.x) * basis[band];
        irradiance.y += static_cast<double>(coeff.y) * basis[band];
        irradiance.z += static_cast<double>(coeff.z) * basis[band];
    }

    return {
        std::max(0.0f, static_cast<float>(irradiance.x)),
        std::max(0.0f, static_cast<float>(irradiance.y)),
        std::max(0.0f, static_cast<float>(irradiance.z)),
    };
}

float ComputeIrradianceLuminance(const glm::vec3& rgb) noexcept {
    const glm::vec3 sanitized = SanitizeNonNegativeColor(rgb);
    return sanitized.x * kRec709Red + sanitized.y * kRec709Green + sanitized.z * kRec709Blue;
}

glm::vec3 EvaluateAmbientWithCaveIndirect(const SkyIrradianceSH& sky,
                                          const glm::vec3& world_normal,
                                          const CaveIndirectParams& cave) noexcept {
    const Vec3d normal = NormalizeOrFallback(world_normal, {0.0, 1.0, 0.0});
    const glm::vec3 unit_normal{
        static_cast<float>(normal.x),
        static_cast<float>(normal.y),
        static_cast<float>(normal.z),
    };

    const float sky_vis = std::clamp(SanitizeFinite(cave.sky_visibility, 1.0f), 0.0f, 1.0f);
    const float cave_depth = std::max(0.0f, SanitizeFinite(cave.cave_depth_meters, 0.0f));
    const float floor_luma = std::max(0.0f, SanitizeFinite(cave.night_readability_floor, 0.0f));

    const glm::vec3 tint_raw = SanitizeNonNegativeColor(cave.biome_ambient_tint);
    const float tint_luma = ComputeIrradianceLuminance(tint_raw);
    const glm::vec3 tint_hue = (tint_luma > 1e-6f) ? (tint_raw / tint_luma) : glm::vec3(1.0f);

    const float sky_smooth = sky_vis * sky_vis * (3.0f - 2.0f * sky_vis);
    const float enclosure = 1.0f - sky_smooth;

    const glm::vec3 direct_sky = EvaluateIrradiance(sky, unit_normal) * sky_smooth;

    // Surface-local normal relief keeps 3D cave form legible with zero camera dependence.
    const float normal_relief = 1.0f + 0.15f * (0.5f * (unit_normal.y + 1.0f));

    // Portal-bounced ambient blends isotropic L0 sky energy with horizon radiance
    // and decays exponentially with distance from the cave entrance.
    const glm::vec3 sky_dc =
        SanitizeNonNegativeColor(sky.coefficients[0] * static_cast<float>(kShC0));
    const glm::vec3 horizon_irradiance =
        SanitizeNonNegativeColor(sky.horizon_color) * static_cast<float>(0.5 * kPi);
    const glm::vec3 portal_source = sky_dc * 0.65f + horizon_irradiance * 0.35f;
    const float depth_falloff = std::exp(-cave_depth / kCaveBounceDecayMeters);
    const glm::vec3 portal_bounce =
        (portal_source * tint_hue) * (kPortalBounceAlbedo * depth_falloff * normal_relief);

    glm::vec3 ambient = direct_sky + portal_bounce * enclosure;

    // Guarantee night cave mouths and deep interiors remain readable without crushing
    // to pitch black, while leaving bright sunlit exteriors untouched.
    const float target_floor_luma = floor_luma * normal_relief;
    const float current_luma = ComputeIrradianceLuminance(ambient);
    if (current_luma < target_floor_luma) {
        ambient += tint_hue * (target_floor_luma - current_luma);
    }

    return SanitizeNonNegativeColor(ambient);
}

} // namespace Luminumbra::Rendering
