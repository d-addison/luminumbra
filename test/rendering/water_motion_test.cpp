#include "luminumbra_client/rendering/MotionFixtures.h"
#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/WaterMotion.h"

#include <gtest/gtest.h>

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/packing.hpp>
#include <limits>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;

glm::mat4 ReversedZOrtho(float half_width, float half_height, float depth_span) {
    glm::mat4 proj(0.0f);
    proj[0][0] = 1.0f / half_width;
    proj[1][1] = 1.0f / half_height;
    proj[2][2] = 1.0f / depth_span;
    proj[3][2] = 1.0f;
    proj[3][3] = 1.0f;
    return proj;
}

WaterMotionParameters MakeValidOrthoParams() {
    const glm::mat4 view =
        glm::lookAt(glm::vec3(20.0f, 10.0f, 12.0f), glm::vec3(20.0f, 0.0f, 12.0f), {0, 0, -1});
    const glm::mat4 proj = ReversedZOrtho(20.0f, 12.0f, 20.0f);
    const glm::mat4 view_proj = proj * view;
    return {
        .unjittered_view_proj = view_proj,
        .prev_view_proj = view_proj,
        .time_seconds = 2.0f,
        .prev_time_seconds = 1.0f,
        .wave_scale = 0.0f,
        .flow_scale = kWaterFlowAdvectionScale,
        .flow_velocity = {2.0f, 0.0f},
        .history_valid = true,
        .surface_servable = true,
    };
}

TEST(WaterMotion, PolicyAdmitsValidInputsAndRejectsEveryInvalidCase) {
    const WaterMotionParameters valid = MakeValidOrthoParams();
    EXPECT_EQ(EvaluateWaterMotionPolicy(valid), WaterMotionPolicy::EmitVectors);

    // Repeated snapshot (dt == 0) and upper boundary (dt == kMaxWaterMotionDeltaSeconds) are valid.
    WaterMotionParameters zero_dt = valid;
    zero_dt.time_seconds = zero_dt.prev_time_seconds;
    EXPECT_EQ(EvaluateWaterMotionPolicy(zero_dt), WaterMotionPolicy::EmitVectors);

    WaterMotionParameters max_dt = valid;
    max_dt.time_seconds = max_dt.prev_time_seconds + kMaxWaterMotionDeltaSeconds;
    EXPECT_EQ(EvaluateWaterMotionPolicy(max_dt), WaterMotionPolicy::EmitVectors);

    // Independent negative controls: each invalid condition emits kWaterRejectHistoryNdc,
    // never a silent zero vector.
    {
        WaterMotionParameters invalid_history = valid;
        invalid_history.history_valid = false;
        EXPECT_EQ(EvaluateWaterMotionPolicy(invalid_history),
                  WaterMotionPolicy::RejectInvalidHistory);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, invalid_history),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters zero_prev_vp = valid;
        zero_prev_vp.prev_view_proj = glm::mat4(0.0f);
        EXPECT_EQ(EvaluateWaterMotionPolicy(zero_prev_vp), WaterMotionPolicy::RejectInvalidHistory);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, zero_prev_vp),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters backward_dt = valid;
        backward_dt.time_seconds = backward_dt.prev_time_seconds - 0.01f;
        EXPECT_EQ(EvaluateWaterMotionPolicy(backward_dt), WaterMotionPolicy::RejectInvalidTimeStep);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, backward_dt),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters huge_dt = valid;
        huge_dt.time_seconds = huge_dt.prev_time_seconds + kMaxWaterMotionDeltaSeconds + 0.01f;
        EXPECT_EQ(EvaluateWaterMotionPolicy(huge_dt), WaterMotionPolicy::RejectInvalidTimeStep);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, huge_dt),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters nan_time = valid;
        nan_time.time_seconds = std::numeric_limits<float>::quiet_NaN();
        EXPECT_EQ(EvaluateWaterMotionPolicy(nan_time), WaterMotionPolicy::RejectInvalidTimeStep);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, nan_time),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters nan_flow = valid;
        nan_flow.flow_velocity.x = std::numeric_limits<float>::infinity();
        EXPECT_EQ(EvaluateWaterMotionPolicy(nan_flow), WaterMotionPolicy::RejectInvalidTransform);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, nan_flow),
                  kWaterRejectHistoryNdc);
    }
    {
        WaterMotionParameters unservable = valid;
        unservable.surface_servable = false;
        EXPECT_EQ(EvaluateWaterMotionPolicy(unservable),
                  WaterMotionPolicy::RejectUnservableSurface);
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, unservable),
                  kWaterRejectHistoryNdc);
    }
    {
        // Point behind previous camera (prev_clip.w <= 1e-5) must reject history, not emit zero.
        WaterMotionParameters behind = valid;
        behind.prev_view_proj = glm::mat4(1.0f);
        behind.prev_view_proj[3][3] = -1.0f;
        EXPECT_EQ(ComputeWaterMotionNdc({10.0f, 0.0f, 12.0f}, {0.0f, 0.0f}, behind),
                  kWaterRejectHistoryNdc);
    }
}

TEST(WaterMotion, RejectHistorySentinelIsFiniteExactHalfAndUnconditionallyOutOfBounds) {
    EXPECT_TRUE(std::isfinite(kWaterRejectHistoryNdc.x));
    EXPECT_TRUE(std::isfinite(kWaterRejectHistoryNdc.y));
    EXPECT_TRUE(IsWaterRejectHistoryNdc(kWaterRejectHistoryNdc));
    EXPECT_FALSE(IsWaterRejectHistoryNdc({0.0f, 0.0f}));
    EXPECT_FALSE(IsWaterRejectHistoryNdc({2.0f, -2.0f}));
    EXPECT_EQ(glm::unpackHalf2x16(glm::packHalf2x16(kWaterRejectHistoryNdc)),
              kWaterRejectHistoryNdc);

    const glm::dvec2 render_size(40.0, 24.0);
    const glm::vec2 reject_px = WaterMotionNdcToPixels(kWaterRejectHistoryNdc, render_size);
    for (const double u : {0.0, 0.5, 0.999}) {
        for (const double v : {0.0, 0.5, 0.999}) {
            const glm::dvec2 taau_hist_uv =
                glm::dvec2(u, v) - glm::dvec2(kWaterRejectHistoryNdc) * 0.5;
            EXPECT_LT(taau_hist_uv.x, 0.0);
            EXPECT_LT(taau_hist_uv.y, 0.0);

            const glm::dvec2 wrapper_prev_uv = PreviousUv({u, v}, reject_px, render_size);
            EXPECT_TRUE(wrapper_prev_uv.x < 0.0 || wrapper_prev_uv.x >= 1.0 ||
                        wrapper_prev_uv.y < 0.0 || wrapper_prev_uv.y >= 1.0);
        }
    }
}

TEST(WaterMotion, MovingEyeChangesSwellWithFrozenTime) {
    WaterMotionParameters params;
    params.history_valid = true;
    params.eye = {0, 0, 150};
    params.prev_eye = {0, 0, 30};
    const auto previous = EvaluateWaterWaveDisplacement(glm::vec2(0), 0);
    const auto motion = ComputeWaterMotionNdc(glm::vec3(0), glm::vec2(0), params);
    EXPECT_GT(glm::length(motion), 0.001f);
    EXPECT_EQ(motion, glm::unpackHalf2x16(glm::packHalf2x16(-glm::vec2(previous))));
    params.prev_eye = params.eye;
    EXPECT_EQ(ComputeWaterMotionNdc(glm::vec3(0), glm::vec2(0), params), glm::vec2(0));
}

TEST(WaterMotion, StationaryCalmWaterIsExactZero) {
    WaterMotionParameters params = MakeValidOrthoParams();
    params.flow_velocity = {0.0f, 0.0f};
    params.wave_scale = 0.0f;
    const glm::vec2 ndc = ComputeWaterMotionNdc({14.5f, 0.0f, 16.5f}, {0.0f, 0.0f}, params);
    EXPECT_EQ(ndc, glm::vec2(0.0f));
    EXPECT_EQ(WaterMotionNdcToPixels(ndc, {40.0, 24.0}), glm::vec2(0.0f));
}

TEST(WaterMotion, GerstnerWaveDisplacementProducesNonZeroMatchingNdcDelta) {
    const glm::vec3 base_pos(12.0f, 0.0f, -8.0f);
    const glm::vec3 disp_prev = EvaluateWaterWaveDisplacement({base_pos.x, base_pos.z}, 1.0f, 1.0f);
    const glm::vec3 disp_curr =
        EvaluateWaterWaveDisplacement({base_pos.x, base_pos.z}, 1.0f + 1.0f / 30.0f, 1.0f);
    EXPECT_GT(glm::length(disp_curr - disp_prev), 1e-4f);

    const glm::mat4 view =
        glm::lookAt(glm::vec3(12.0f, 8.0f, 6.0f), glm::vec3(12.0f, 0.0f, -8.0f), {0, 1, 0});
    const glm::mat4 proj = glm::perspective(glm::radians(60.0f), 40.0f / 24.0f, 0.1f, 200.0f);
    const glm::mat4 view_proj = proj * view;

    WaterMotionParameters params{};
    params.unjittered_view_proj = view_proj;
    params.prev_view_proj = view_proj;
    params.time_seconds = 1.0f + 1.0f / 30.0f;
    params.prev_time_seconds = 1.0f;
    params.wave_scale = 1.0f;
    params.history_valid = true;

    const glm::vec2 motion_ndc = ComputeWaterMotionNdc(base_pos, {0.0f, 0.0f}, params);
    EXPECT_FALSE(IsWaterRejectHistoryNdc(motion_ndc));
    EXPECT_GT(glm::length(motion_ndc), 1e-5f);

    const glm::vec4 curr_clip = view_proj * glm::vec4(base_pos + disp_curr, 1.0f);
    const glm::vec4 prev_clip = view_proj * glm::vec4(base_pos + disp_prev, 1.0f);
    const glm::vec2 expected =
        glm::vec2(curr_clip) / curr_clip.w - glm::vec2(prev_clip) / prev_clip.w;
    EXPECT_NEAR(motion_ndc.x, expected.x, 1e-6f);
    EXPECT_NEAR(motion_ndc.y, expected.y, 1e-6f);
}

TEST(WaterMotion, FlowMapAndExplicitFlowMatchScrollingWaterFixtureReference) {
    const auto reference = Rasterize(MakeScript({"water", Scene::Water}));
    const WaterMotionParameters explicit_params = MakeValidOrthoParams();
    const glm::vec2 explicit_ndc =
        ComputeWaterMotionNdc({10.5f, 0.0f, 12.5f}, {0.0f, 0.0f}, explicit_params);
    const glm::vec2 explicit_px = WaterMotionNdcToPixels(explicit_ndc, {40.0, 24.0});
    const auto& expected_pixel = reference[1].pixels[reference[1].index({10, 12})];
    EXPECT_NEAR(explicit_px.x, expected_pixel.motion.x, 1.0f / 16.0f);
    EXPECT_NEAR(explicit_px.y, expected_pixel.motion.y, 1.0f / 16.0f);

    // Same +2 px/frame scroll expressed through an RGBA flow-map texel:
    // flow_vector = (-1, 0) with flow_scale = 2.0 yields surface velocity (+2, 0).
    WaterMotionParameters map_params = explicit_params;
    map_params.flow_velocity = {0.0f, 0.0f};
    map_params.flow_scale = 2.0f;
    const glm::vec2 decoded = DecodeWaterFlowMapSample({0.0f, 0.5f, 0.0f, 1.0f});
    EXPECT_NEAR(decoded.x, -1.0f, 1e-6f);
    EXPECT_NEAR(decoded.y, 0.0f, 1e-6f);
    const glm::vec2 map_ndc = ComputeWaterMotionNdc({10.5f, 0.0f, 12.5f}, decoded, map_params);
    const glm::vec2 map_px = WaterMotionNdcToPixels(map_ndc, {40.0, 24.0});
    EXPECT_NEAR(map_px.x, expected_pixel.motion.x, 1.0f / 16.0f);
    EXPECT_NEAR(map_px.y, expected_pixel.motion.y, 1.0f / 16.0f);
}

} // namespace
