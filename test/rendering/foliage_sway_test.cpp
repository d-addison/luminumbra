#include "luminumbra_client/rendering/FoliageSway.h"
#include "luminumbra_client/rendering/MotionVectors.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>

#include <glm/gtc/matrix_transform.hpp>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;

glm::mat4 TestReversedZPerspective(float fov_rad, float aspect, float near_dist, float far_dist) {
    return glm::perspectiveRH_ZO(fov_rad, aspect, far_dist, near_dist);
}

TEST(FoliageSway, RootAndClutterStayStationaryAcrossJitterCycle) {
    const glm::ivec2 render_size(64, 48);
    const glm::mat4 proj =
        TestReversedZPerspective(glm::radians(60.0f), 64.0f / 48.0f, 0.1f, 100.0f);
    const glm::mat4 view =
        glm::lookAt(glm::vec3(0.0f, 0.0f, 4.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 vp = proj * view;

    const glm::vec3 undisplaced(0.4f, -0.8f, 0.0f);
    FoliageSwayParams params{};
    params.wind = {5.0f, -3.0f};
    params.amplitude = 0.35f;
    params.speed = 1.8f;
    params.phase = 0.7f;
    params.height = 2.0f;

    for (std::uint64_t frame = 1; frame <= kJitterPeriod; ++frame) {
        // Root (height_t = 0) never moves regardless of wind or time.
        const glm::vec3 root_curr = EvaluateFoliageSway(undisplaced, 0.0f, params, 2.5f);
        const glm::vec3 root_prev = EvaluateFoliageSway(undisplaced, 0.0f, params, 1.25f);
        EXPECT_EQ(root_curr, undisplaced);
        EXPECT_EQ(root_prev, undisplaced);

        // Non-swaying clutter (sway_scale = 0) never moves even at tip (height_t = 1).
        FoliageSwayParams clutter = params;
        clutter.sway_scale = 0.0f;
        const glm::vec3 clutter_curr = EvaluateFoliageSway(undisplaced, 1.0f, clutter, 2.5f);
        const glm::vec3 clutter_prev = EvaluateFoliageSway(undisplaced, 1.0f, clutter, 1.25f);
        EXPECT_EQ(clutter_curr, undisplaced);
        EXPECT_EQ(clutter_prev, undisplaced);

        // Applying and removing perspective Halton jitter cancels identically to zero.
        const glm::vec2 jitter_ndc = HaltonJitterNdc(frame, render_size);
        const glm::mat4 jittered_proj = ApplyJitterToPerspective(proj, jitter_ndc);
        const glm::vec4 jittered_clip = jittered_proj * (view * glm::vec4(root_curr, 1.0f));
        const glm::vec4 curr_clip = UnjitterPerspectiveClip(jittered_clip, jitter_ndc);
        const glm::vec4 prev_clip = vp * glm::vec4(root_prev, 1.0f);
        const glm::vec2 ndc_delta =
            glm::vec2(curr_clip) / curr_clip.w - glm::vec2(prev_clip) / prev_clip.w;
        const glm::vec2 motion_px = NdcMotionToContractPixels(ndc_delta, render_size);
        EXPECT_EQ(motion_px, glm::vec2(0.0f));
    }
}

TEST(FoliageSway, WindDisplacementMatchesBoundedFormulaAndSignContract) {
    FoliageSwayParams params{};
    params.wind = {10.0f, 0.0f};
    params.amplitude = 1.0f;
    params.speed = 1.0f;
    params.phase = 0.0f;
    params.height = 2.0f;
    params.sway_scale = 1.0f;

    // Max bend cap is 0.45 * height = 0.90.
    const glm::vec3 capped = EvaluateFoliageSway({0.0f, 2.0f, 0.0f}, 1.0f, params, 1.5707963f);
    EXPECT_NEAR(capped.x, 0.90f, 1e-5f);
    EXPECT_FLOAT_EQ(capped.y, 2.0f);
    EXPECT_FLOAT_EQ(capped.z, 0.0f);

    // Uncapped mid-blade sway scales quadratically with height_t.
    params.wind = {1.0f, 0.0f};
    params.amplitude = 0.5f;
    const glm::vec3 mid = EvaluateFoliageSway({1.0f, 1.0f, 2.0f}, 0.5f, params, 0.0f);
    // bend = 0.25, osc = sin(0) = 0 -> 1.0 * 0.5 * 1.0 * 0.25 * 0.6 = 0.075
    EXPECT_NEAR(mid.x, 1.075f, 1e-6f);
    EXPECT_FLOAT_EQ(mid.y, 1.0f);
    EXPECT_FLOAT_EQ(mid.z, 2.0f);

    // Motion sign convention: moving +4 px right and +3 px down stores (-4, -3) px in v1 contract.
    const glm::ivec2 size(64, 48);
    const glm::vec2 ndc_delta(4.0f * 2.0f / 64.0f, -3.0f * 2.0f / 48.0f);
    const glm::vec2 contract_px = NdcMotionToContractPixels(ndc_delta, size);
    EXPECT_EQ(contract_px, glm::vec2(-4.0f, -3.0f));
    const glm::dvec2 round_trip = ContractPixelsToNdcMotion(contract_px, size);
    EXPECT_NEAR(round_trip.x, ndc_delta.x, 1e-6);
    EXPECT_NEAR(round_trip.y, ndc_delta.y, 1e-6);
}

TEST(FoliageSway, PerspectiveUnjitterCancelsSubpixelOffsetExactly) {
    const glm::ivec2 render_size(80, 60);
    const glm::mat4 proj =
        TestReversedZPerspective(glm::radians(45.0f), 80.0f / 60.0f, 0.1f, 500.0f);
    const glm::vec4 view_pos(0.75f, -0.5f, -6.25f, 1.0f);
    const glm::vec4 unjittered_clip = proj * view_pos;

    for (std::uint64_t frame = 0; frame < kJitterPeriod; ++frame) {
        const glm::vec2 jitter_ndc = HaltonJitterNdc(frame, render_size);
        const glm::vec4 jittered_clip = ApplyJitterToPerspective(proj, jitter_ndc) * view_pos;
        const glm::vec4 recovered = UnjitterPerspectiveClip(jittered_clip, jitter_ndc);
        EXPECT_NEAR(recovered.x / recovered.w, unjittered_clip.x / unjittered_clip.w, 1e-6f);
        EXPECT_NEAR(recovered.y / recovered.w, unjittered_clip.y / unjittered_clip.w, 1e-6f);
        EXPECT_FLOAT_EQ(recovered.z, unjittered_clip.z);
        EXPECT_FLOAT_EQ(recovered.w, unjittered_clip.w);
    }
}

TEST(FoliageSway, TreeWindSwayMatchesAuthoredAndProceduralModes) {
    const glm::vec3 rest(2.0f, 3.0f, -1.0f);

    TreeWindParams authored{};
    authored.instance_origin_xz = {2.0f, -1.0f};
    authored.wind_weights = {1.0f, 0.5f, 0.25f, 0.3f};
    authored.wind_strength = 1.5f;
    authored.has_wind = true;

    const glm::vec3 authored_t0 = EvaluateTreeWindSway(rest, authored, 0.5f);
    const glm::vec3 authored_t1 = EvaluateTreeWindSway(rest, authored, 1.25f);
    EXPECT_NE(authored_t0, rest);
    EXPECT_NE(authored_t1, authored_t0);
    EXPECT_FLOAT_EQ(authored_t1.y, rest.y);

    TreeWindParams procedural{};
    procedural.local_y = 3.0f;
    procedural.wind_strength = 1.0f;
    procedural.has_wind = false;

    const glm::vec3 proc_t0 = EvaluateTreeWindSway(rest, procedural, 0.5f);
    const glm::vec3 proc_t1 = EvaluateTreeWindSway(rest, procedural, 1.25f);
    EXPECT_NE(proc_t0, rest);
    EXPECT_NE(proc_t1, proc_t0);
    EXPECT_NEAR(proc_t1.z - rest.z, 0.6f * (proc_t1.x - rest.x), 1e-6f);

    // Zero wind strength leaves position untouched.
    procedural.wind_strength = 0.0f;
    EXPECT_EQ(EvaluateTreeWindSway(rest, procedural, 1.25f), rest);
}

} // namespace
