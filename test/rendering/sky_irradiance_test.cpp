#include "luminumbra_client/rendering/SkyIrradiance.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

namespace {

using Luminumbra::Rendering::CaveIndirectParams;
using Luminumbra::Rendering::ComputeIrradianceLuminance;
using Luminumbra::Rendering::EvaluateAmbientWithCaveIndirect;
using Luminumbra::Rendering::EvaluateIrradiance;
using Luminumbra::Rendering::kSkyIrradianceSHBandCount;
using Luminumbra::Rendering::ProjectSkyIrradianceSH;
using Luminumbra::Rendering::SampleSkyAtmosphereForTimeOfDay;
using Luminumbra::Rendering::SkyAtmosphereSample;
using Luminumbra::Rendering::SkyIrradianceSH;

constexpr float kPi = 3.14159265358979323846f;

void ExpectFiniteNonNegative(const glm::vec3& rgb) {
    EXPECT_TRUE(std::isfinite(rgb.x));
    EXPECT_TRUE(std::isfinite(rgb.y));
    EXPECT_TRUE(std::isfinite(rgb.z));
    EXPECT_GE(rgb.x, 0.0f);
    EXPECT_GE(rgb.y, 0.0f);
    EXPECT_GE(rgb.z, 0.0f);
}

void ExpectBitIdenticalVec3(const glm::vec3& lhs, const glm::vec3& rhs) {
    EXPECT_EQ(std::bit_cast<std::uint32_t>(lhs.x), std::bit_cast<std::uint32_t>(rhs.x));
    EXPECT_EQ(std::bit_cast<std::uint32_t>(lhs.y), std::bit_cast<std::uint32_t>(rhs.y));
    EXPECT_EQ(std::bit_cast<std::uint32_t>(lhs.z), std::bit_cast<std::uint32_t>(rhs.z));
}

TEST(SkyIrradiance, FixedTimeOfDayProducesBitIdenticalShAndHash) {
    const auto sample_hours = std::to_array<float>({0.0f, 6.0f, 12.0f, 18.0f});

    for (const float hours : sample_hours) {
        const SkyAtmosphereSample sample_a = SampleSkyAtmosphereForTimeOfDay(hours, 0.15f);
        const SkyIrradianceSH first = ProjectSkyIrradianceSH(sample_a);
        const std::uint64_t first_hash = first.deterministic_hash();
        EXPECT_NE(first_hash, 0u);

        for (int repeat = 0; repeat < 4; ++repeat) {
            const SkyAtmosphereSample sample_b = SampleSkyAtmosphereForTimeOfDay(hours, 0.15f);
            const SkyIrradianceSH again = ProjectSkyIrradianceSH(sample_b);
            EXPECT_EQ(again.deterministic_hash(), first_hash);
            ExpectBitIdenticalVec3(again.horizon_color, first.horizon_color);
            for (std::size_t band = 0; band < kSkyIrradianceSHBandCount; ++band) {
                ExpectBitIdenticalVec3(again.coefficients[band], first.coefficients[band]);
            }
        }
    }

    // Signed zero must canonicalize to the same hash as positive zero.
    SkyIrradianceSH zero_pos{};
    SkyIrradianceSH zero_neg{};
    zero_neg.coefficients[0] = glm::vec3(-0.0f, -0.0f, -0.0f);
    zero_neg.horizon_color = glm::vec3(-0.0f, 0.0f, -0.0f);
    EXPECT_EQ(zero_pos.deterministic_hash(), zero_neg.deterministic_hash());

    // Perturbing any coefficient or horizon_color must alter the hash.
    SkyIrradianceSH perturbed = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));
    const std::uint64_t baseline_hash = perturbed.deterministic_hash();
    perturbed.coefficients[4].x += 1e-4f;
    EXPECT_NE(perturbed.deterministic_hash(), baseline_hash);
}

TEST(SkyIrradiance, UniformRadianceDomeIntegratesToPiIrradiance) {
    SkyAtmosphereSample uniform_sample;
    uniform_sample.sun_direction = glm::vec3(0.0f, 1.0f, 0.0f);
    uniform_sample.zenith_color = glm::vec3(0.35f, 0.50f, 0.70f);
    uniform_sample.horizon_color = glm::vec3(0.35f, 0.50f, 0.70f);
    uniform_sample.ground_bounce_color = glm::vec3(0.35f, 0.50f, 0.70f);
    uniform_sample.sun_color = glm::vec3(0.0f, 0.0f, 0.0f);
    uniform_sample.overcast_factor = 0.0f;

    const SkyIrradianceSH sh = ProjectSkyIrradianceSH(uniform_sample);
    const glm::vec3 expected = uniform_sample.zenith_color * kPi;

    const auto probe_normals = std::to_array<glm::vec3>({
        {0.0f, 1.0f, 0.0f},
        {0.0f, -1.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {-1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
        {0.0f, 0.0f, -1.0f},
        glm::normalize(glm::vec3(1.0f, 1.0f, 1.0f)),
        glm::normalize(glm::vec3(-0.4f, -0.7f, 0.5f)),
    });

    for (const glm::vec3& normal : probe_normals) {
        const glm::vec3 irradiance = EvaluateIrradiance(sh, normal);
        ExpectFiniteNonNegative(irradiance);
        EXPECT_NEAR(irradiance.x, expected.x, 1e-3f);
        EXPECT_NEAR(irradiance.y, expected.y, 1e-3f);
        EXPECT_NEAR(irradiance.z, expected.z, 1e-3f);
    }
}

TEST(SkyIrradiance, DistinctTimesOfDayProduceDistinctHashesOrderingAndHorizonTint) {
    const SkyIrradianceSH noon_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));
    const SkyIrradianceSH sunset_sh =
        ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(18.0f));
    const SkyIrradianceSH dawn_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(6.0f));
    const SkyIrradianceSH midnight_sh =
        ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(0.0f));

    // Distinct times of day yield distinct deterministic hashes.
    EXPECT_NE(noon_sh.deterministic_hash(), sunset_sh.deterministic_hash());
    EXPECT_NE(noon_sh.deterministic_hash(), midnight_sh.deterministic_hash());
    EXPECT_NE(sunset_sh.deterministic_hash(), midnight_sh.deterministic_hash());
    EXPECT_NE(dawn_sh.deterministic_hash(), sunset_sh.deterministic_hash());

    // Physically sensible luminance ordering: noon > sunset > midnight > 0.
    const glm::vec3 up(0.0f, 1.0f, 0.0f);
    const glm::vec3 side(1.0f, 0.0f, 0.0f);
    const glm::vec3 down(0.0f, -1.0f, 0.0f);

    const float noon_up_luma = ComputeIrradianceLuminance(EvaluateIrradiance(noon_sh, up));
    const float sunset_up_luma = ComputeIrradianceLuminance(EvaluateIrradiance(sunset_sh, up));
    const float midnight_up_luma = ComputeIrradianceLuminance(EvaluateIrradiance(midnight_sh, up));

    EXPECT_GT(noon_up_luma, sunset_up_luma);
    EXPECT_GT(sunset_up_luma, midnight_up_luma);
    EXPECT_GT(midnight_up_luma, 0.0f);

    const float noon_side_luma = ComputeIrradianceLuminance(EvaluateIrradiance(noon_sh, side));
    const float noon_down_luma = ComputeIrradianceLuminance(EvaluateIrradiance(noon_sh, down));
    EXPECT_GT(noon_up_luma, noon_side_luma);
    EXPECT_GT(noon_side_luma, noon_down_luma);

    // Horizon tint reflects each time of day: warm sunset, cool noon, dim cool midnight.
    EXPECT_GT(sunset_sh.horizon_color.x, sunset_sh.horizon_color.y);
    EXPECT_GT(sunset_sh.horizon_color.y, sunset_sh.horizon_color.z);
    EXPECT_GT(noon_sh.horizon_color.z, noon_sh.horizon_color.x);
    EXPECT_GT(midnight_sh.horizon_color.z, midnight_sh.horizon_color.x);
    EXPECT_GT(ComputeIrradianceLuminance(noon_sh.horizon_color),
              ComputeIrradianceLuminance(midnight_sh.horizon_color));

    // Overcast softens directional contrast toward the sun compared to clear sky.
    const SkyAtmosphereSample clear_afternoon = SampleSkyAtmosphereForTimeOfDay(15.0f, 0.0f);
    const SkyAtmosphereSample overcast_afternoon = SampleSkyAtmosphereForTimeOfDay(15.0f, 1.0f);
    const SkyIrradianceSH clear_sh = ProjectSkyIrradianceSH(clear_afternoon);
    const SkyIrradianceSH overcast_sh = ProjectSkyIrradianceSH(overcast_afternoon);
    const glm::vec3 toward_sun =
        glm::normalize(glm::vec3(clear_afternoon.sun_direction.x, 0.0f, 0.0f));
    const glm::vec3 away_from_sun = -toward_sun;
    const float clear_contrast =
        std::abs(ComputeIrradianceLuminance(EvaluateIrradiance(clear_sh, toward_sun)) -
                 ComputeIrradianceLuminance(EvaluateIrradiance(clear_sh, away_from_sun)));
    const float overcast_contrast =
        std::abs(ComputeIrradianceLuminance(EvaluateIrradiance(overcast_sh, toward_sun)) -
                 ComputeIrradianceLuminance(EvaluateIrradiance(overcast_sh, away_from_sun)));
    EXPECT_GT(clear_contrast, overcast_contrast);
}

TEST(SkyIrradiance, CaveIndirectIsStrictlyCameraInvariant) {
    // Compile-time API guarantee: takes only sky SH, surface normal, and surface-local
    // cave parameters — zero camera position or view vector arguments.
    static_assert(std::is_same_v<decltype(&EvaluateAmbientWithCaveIndirect),
                                 glm::vec3 (*)(const SkyIrradianceSH&,
                                               const glm::vec3&,
                                               const CaveIndirectParams&) noexcept>);

    const SkyIrradianceSH noon_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));

    CaveIndirectParams cave_mouth;
    cave_mouth.sky_visibility = 0.35f;
    cave_mouth.cave_depth_meters = 8.0f;
    cave_mouth.biome_ambient_tint = glm::vec3(0.70f, 0.82f, 0.96f);
    cave_mouth.night_readability_floor = 0.035f;

    CaveIndirectParams deep_interior;
    deep_interior.sky_visibility = 0.0f;
    deep_interior.cave_depth_meters = 48.0f;
    deep_interior.biome_ambient_tint = glm::vec3(0.70f, 0.82f, 0.96f);
    deep_interior.night_readability_floor = 0.035f;

    const auto surface_normals = std::to_array<glm::vec3>({
        {0.0f, 1.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, -1.0f},
        {0.0f, -1.0f, 0.0f},
    });

    // Simulated camera orbits/translations never enter evaluation; repeated queries
    // for identical surface & sky-visibility data yield bit-identical irradiance.
    const auto simulated_camera_positions = std::to_array<glm::vec3>({
        {0.0f, 2.0f, 0.0f},
        {12.5f, 1.8f, -4.0f},
        {-30.0f, 6.0f, 22.0f},
        {128.0f, -14.0f, 64.0f},
    });

    const auto cave_cases = std::to_array<const CaveIndirectParams*>({&cave_mouth, &deep_interior});
    for (const CaveIndirectParams* params : cave_cases) {
        for (const glm::vec3& normal : surface_normals) {
            const glm::vec3 reference = EvaluateAmbientWithCaveIndirect(noon_sh, normal, *params);
            ExpectFiniteNonNegative(reference);
            for (const glm::vec3& camera_pos : simulated_camera_positions) {
                (void)camera_pos;
                const glm::vec3 evaluated =
                    EvaluateAmbientWithCaveIndirect(noon_sh, normal, *params);
                ExpectBitIdenticalVec3(evaluated, reference);
            }
        }
    }

    // Surface orientation still gives stable, camera-free 3D relief inside deep caves.
    const float floor_luma = ComputeIrradianceLuminance(
        EvaluateAmbientWithCaveIndirect(noon_sh, glm::vec3(0.0f, 1.0f, 0.0f), deep_interior));
    const float wall_luma = ComputeIrradianceLuminance(
        EvaluateAmbientWithCaveIndirect(noon_sh, glm::vec3(1.0f, 0.0f, 0.0f), deep_interior));
    const float ceiling_luma = ComputeIrradianceLuminance(
        EvaluateAmbientWithCaveIndirect(noon_sh, glm::vec3(0.0f, -1.0f, 0.0f), deep_interior));
    EXPECT_GT(floor_luma, wall_luma);
    EXPECT_GT(wall_luma, ceiling_luma);
}

TEST(SkyIrradiance, SmoothTransitionFromOpenSkyThroughCaveMouthToDeepInterior) {
    const SkyIrradianceSH noon_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));
    const glm::vec3 floor_normal(0.0f, 1.0f, 0.0f);

    // Full open sky matches direct SH irradiance without spurious cave tinting.
    CaveIndirectParams open_sky;
    open_sky.sky_visibility = 1.0f;
    open_sky.cave_depth_meters = 0.0f;
    open_sky.biome_ambient_tint = glm::vec3(1.0f, 0.70f, 0.45f);
    open_sky.night_readability_floor = 0.035f;

    const glm::vec3 direct_noon = EvaluateIrradiance(noon_sh, floor_normal);
    const glm::vec3 ambient_open = EvaluateAmbientWithCaveIndirect(noon_sh, floor_normal, open_sky);
    ExpectBitIdenticalVec3(ambient_open, direct_noon);

    // Sweeping from open sky (vis=1, depth=0) into a deep cave (vis=0, depth=40)
    // decays luminance monotonically with no pops or negative jumps.
    float previous_luma = ComputeIrradianceLuminance(ambient_open);
    constexpr int kSteps = 10;
    for (int step = 1; step <= kSteps; ++step) {
        const float progress = static_cast<float>(step) / static_cast<float>(kSteps);
        CaveIndirectParams params = open_sky;
        params.sky_visibility = 1.0f - progress;
        params.cave_depth_meters = progress * 40.0f;
        const glm::vec3 ambient = EvaluateAmbientWithCaveIndirect(noon_sh, floor_normal, params);
        ExpectFiniteNonNegative(ambient);
        const float luma = ComputeIrradianceLuminance(ambient);
        EXPECT_LE(luma, previous_luma + 1e-5f);
        EXPECT_GE(luma, params.night_readability_floor - 1e-5f);
        previous_luma = luma;
    }
}

TEST(SkyIrradiance, CaveInteriorFailsReadabilityWithoutCaveIndirectTermAndPassesWithIt) {
    const SkyIrradianceSH noon_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));
    const SkyIrradianceSH midnight_sh =
        ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(0.0f));

    constexpr float kReadabilityFloor = 0.035f;
    CaveIndirectParams deep_cave;
    deep_cave.sky_visibility = 0.0f;
    deep_cave.cave_depth_meters = 48.0f;
    deep_cave.biome_ambient_tint = glm::vec3(0.62f, 0.80f, 1.0f);
    deep_cave.night_readability_floor = kReadabilityFloor;

    const auto normals = std::to_array<glm::vec3>({
        {0.0f, 1.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {0.0f, -1.0f, 0.0f},
    });

    const auto sky_cases = std::to_array<const SkyIrradianceSH*>({&noon_sh, &midnight_sh});
    for (const SkyIrradianceSH* sky : sky_cases) {
        for (const glm::vec3& normal : normals) {
            // Red-before negative control: sky-only ambient without the cave indirect term
            // collapses to exact 0 luminance at sky_visibility == 0, failing readability.
            const glm::vec3 sky_only_ambient =
                EvaluateIrradiance(*sky, normal) * deep_cave.sky_visibility;
            const float sky_only_luma = ComputeIrradianceLuminance(sky_only_ambient);
            EXPECT_FLOAT_EQ(sky_only_luma, 0.0f);
            EXPECT_LT(sky_only_luma, kReadabilityFloor);

            // Green-after: EvaluateAmbientWithCaveIndirect satisfies the readability floor
            // and preserves cool cavern tint (B > G > R) without blowing out to daylight.
            const glm::vec3 cave_ambient = EvaluateAmbientWithCaveIndirect(*sky, normal, deep_cave);
            ExpectFiniteNonNegative(cave_ambient);
            const float cave_luma = ComputeIrradianceLuminance(cave_ambient);
            EXPECT_GE(cave_luma, kReadabilityFloor - 1e-5f);
            EXPECT_LT(cave_luma, 0.25f);
            EXPECT_GT(cave_ambient.z, cave_ambient.y);
            EXPECT_GT(cave_ambient.y, cave_ambient.x);
        }
    }
}

TEST(SkyIrradiance, MidnightCaveMouthFailsReadabilityWithoutFloorAndPassesWithIt) {
    const SkyIrradianceSH midnight_sh =
        ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(0.0f));
    const glm::vec3 wall_normal(1.0f, 0.0f, 0.0f);
    constexpr float kReadabilityThreshold = 0.035f;

    CaveIndirectParams mouth_no_floor;
    mouth_no_floor.sky_visibility = 0.35f;
    mouth_no_floor.cave_depth_meters = 8.0f;
    mouth_no_floor.biome_ambient_tint = glm::vec3(0.72f, 0.84f, 1.0f);
    mouth_no_floor.night_readability_floor = 0.0f;

    // Red-before negative control: disabling the readability floor lets a midnight
    // cave mouth drop below the night readability threshold.
    const glm::vec3 unfloored =
        EvaluateAmbientWithCaveIndirect(midnight_sh, wall_normal, mouth_no_floor);
    EXPECT_LT(ComputeIrradianceLuminance(unfloored), kReadabilityThreshold);

    // Green-after: enabling the readability floor guarantees the midnight cave mouth
    // stays readable with cool tint intact.
    CaveIndirectParams mouth_with_floor = mouth_no_floor;
    mouth_with_floor.night_readability_floor = kReadabilityThreshold;
    const glm::vec3 floored =
        EvaluateAmbientWithCaveIndirect(midnight_sh, wall_normal, mouth_with_floor);
    ExpectFiniteNonNegative(floored);
    EXPECT_GE(ComputeIrradianceLuminance(floored), kReadabilityThreshold - 1e-5f);
    EXPECT_GT(floored.z, floored.x);
}

TEST(SkyIrradiance, BiomeAmbientTintControlsCaveMouthAndDeepInteriorChroma) {
    const SkyIrradianceSH noon_sh = ProjectSkyIrradianceSH(SampleSkyAtmosphereForTimeOfDay(12.0f));
    const glm::vec3 wall_normal(0.0f, 0.0f, 1.0f);

    const glm::vec3 warm_sandstone(1.0f, 0.74f, 0.48f);
    const glm::vec3 cool_slate(0.56f, 0.78f, 1.0f);

    // Deep interior chroma tracks the normalized biome tint directly.
    CaveIndirectParams deep_warm;
    deep_warm.sky_visibility = 0.0f;
    deep_warm.cave_depth_meters = 60.0f;
    deep_warm.biome_ambient_tint = warm_sandstone;
    deep_warm.night_readability_floor = 0.04f;

    CaveIndirectParams deep_cool = deep_warm;
    deep_cool.biome_ambient_tint = cool_slate;

    const glm::vec3 warm_deep_rgb =
        EvaluateAmbientWithCaveIndirect(noon_sh, wall_normal, deep_warm);
    const glm::vec3 cool_deep_rgb =
        EvaluateAmbientWithCaveIndirect(noon_sh, wall_normal, deep_cool);

    EXPECT_GT(warm_deep_rgb.x, warm_deep_rgb.y);
    EXPECT_GT(warm_deep_rgb.y, warm_deep_rgb.z);
    EXPECT_GT(cool_deep_rgb.z, cool_deep_rgb.y);
    EXPECT_GT(cool_deep_rgb.y, cool_deep_rgb.x);

    // Cave mouth tint also shifts chromaticity cleanly in the biome direction.
    CaveIndirectParams mouth_warm = deep_warm;
    mouth_warm.sky_visibility = 0.30f;
    mouth_warm.cave_depth_meters = 6.0f;

    CaveIndirectParams mouth_cool = deep_cool;
    mouth_cool.sky_visibility = 0.30f;
    mouth_cool.cave_depth_meters = 6.0f;

    const glm::vec3 warm_mouth_rgb =
        EvaluateAmbientWithCaveIndirect(noon_sh, wall_normal, mouth_warm);
    const glm::vec3 cool_mouth_rgb =
        EvaluateAmbientWithCaveIndirect(noon_sh, wall_normal, mouth_cool);

    ASSERT_GT(warm_mouth_rgb.z, 0.0f);
    ASSERT_GT(cool_mouth_rgb.z, 0.0f);
    const float warm_rb_ratio = warm_mouth_rgb.x / warm_mouth_rgb.z;
    const float cool_rb_ratio = cool_mouth_rgb.x / cool_mouth_rgb.z;
    EXPECT_GT(warm_rb_ratio, cool_rb_ratio);
}

TEST(SkyIrradiance, NonFiniteAndOutOfRangeInputsStayFiniteAndNonNegative) {
    const float nan_val = std::numeric_limits<float>::quiet_NaN();
    const float inf_val = std::numeric_limits<float>::infinity();

    SkyAtmosphereSample degenerate;
    degenerate.sun_direction = glm::vec3(0.0f, 0.0f, 0.0f);
    degenerate.zenith_color = glm::vec3(nan_val, -1.0f, inf_val);
    degenerate.horizon_color = glm::vec3(-inf_val, 0.2f, nan_val);
    degenerate.ground_bounce_color = glm::vec3(-0.5f, nan_val, 0.1f);
    degenerate.sun_color = glm::vec3(inf_val, nan_val, -2.0f);
    degenerate.time_of_day_hours = nan_val;
    degenerate.overcast_factor = inf_val;

    const SkyIrradianceSH sh = ProjectSkyIrradianceSH(degenerate);
    for (std::size_t band = 0; band < kSkyIrradianceSHBandCount; ++band) {
        EXPECT_TRUE(std::isfinite(sh.coefficients[band].x));
        EXPECT_TRUE(std::isfinite(sh.coefficients[band].y));
        EXPECT_TRUE(std::isfinite(sh.coefficients[band].z));
    }
    ExpectFiniteNonNegative(sh.horizon_color);
    EXPECT_NE(sh.deterministic_hash(), 0u);

    const glm::vec3 eval_nan_normal = EvaluateIrradiance(sh, glm::vec3(nan_val, 0.0f, inf_val));
    ExpectFiniteNonNegative(eval_nan_normal);

    CaveIndirectParams wild_cave;
    wild_cave.sky_visibility = -3.0f;
    wild_cave.cave_depth_meters = -50.0f;
    wild_cave.biome_ambient_tint = glm::vec3(0.0f, 0.0f, 0.0f);
    wild_cave.night_readability_floor = 0.035f;

    const glm::vec3 ambient =
        EvaluateAmbientWithCaveIndirect(sh, glm::vec3(0.0f, 0.0f, 0.0f), wild_cave);
    ExpectFiniteNonNegative(ambient);
    EXPECT_GE(ComputeIrradianceLuminance(ambient), 0.035f - 1e-5f);
}

} // namespace
