#include "luminumbra_client/rendering/ShadowCascadeSchedule.h"
#include "luminumbra_common/core/GraphicsPresets.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {
using Luminumbra::Rendering::ShadowCascadeSchedule;
using Luminumbra::Rendering::ShadowMap;
using Mask = ShadowCascadeSchedule::Mask;
using Intervals = ShadowCascadeSchedule::Intervals;
using Inputs = ShadowCascadeSchedule::Inputs;

constexpr Mask kAll{true, true, true, true};
constexpr Intervals kLow{1, 2, 4, 4};
constexpr Intervals kMedium{1, 1, 2, 2};

static_assert(ShadowCascadeSchedule::kCascadeCount == ShadowMap::CASCADE_COUNT);
static_assert(luminumbra::core::GraphicsValues{}.shadow_cascade_update_interval_frames.size() ==
              ShadowCascadeSchedule::kCascadeCount);

Inputs At(std::uint64_t frame) {
    Inputs in;
    in.frame_index = frame;
    in.camera_position = {100.0f, 40.0f, -20.0f};
    in.camera_forward = {0.0f, 0.0f, -1.0f};
    in.light_direction = glm::normalize(glm::vec3(0.3f, -0.8f, 0.2f));
    in.resize_generation = 5;
    return in;
}

// Plans a frame and returns the mask. The first plan of a new schedule is always full.
Mask Plan(ShadowCascadeSchedule& schedule, const Inputs& in) {
    return schedule.plan(in);
}

ShadowCascadeSchedule Warm(const Intervals& intervals, std::uint64_t frame = 100) {
    ShadowCascadeSchedule schedule;
    schedule.set_intervals(intervals);
    EXPECT_EQ(Plan(schedule, At(frame)), kAll);
    return schedule;
}

std::string ReadSource(const char* relative) {
    std::ifstream input(std::string(LUMINUMBRA_SOURCE_ROOT) + "/" + relative);
    std::ostringstream text;
    text << input.rdbuf();
    return text.str();
}

TEST(ShadowCascadeSchedule, LowTableRendersNearCascadeEveryFrameAndFarOnesRoundRobin) {
    auto schedule = Warm(kLow, 100); // frame 100 is the full first refresh
    // Frame f%4: 0 -> {0}, 1 -> {0,1}, 2 -> {0,2}, 3 -> {0,1,3}.
    const std::array<Mask, 4> expected{Mask{true, false, false, false},
                                       Mask{true, true, false, false},
                                       Mask{true, false, true, false},
                                       Mask{true, true, false, true}};
    for (std::uint64_t frame = 101; frame < 133; ++frame)
        EXPECT_EQ(Plan(schedule, At(frame)), expected[frame % 4]) << "frame " << frame;
}

TEST(ShadowCascadeSchedule, MediumTableRendersTheTwoFarCascadesOnAlternateFrames) {
    auto schedule = Warm(kMedium, 100);
    for (std::uint64_t frame = 101; frame < 133; ++frame) {
        const Mask expected{true, true, frame % 2 == 0, frame % 2 == 1};
        EXPECT_EQ(Plan(schedule, At(frame)), expected) << "frame " << frame;
    }
}

TEST(ShadowCascadeSchedule, EveryCascadeIsRefreshedWithinItsInterval) {
    for (const Intervals& intervals : {kLow, kMedium}) {
        auto schedule = Warm(intervals);
        std::array<std::uint64_t, 4> last{100, 100, 100, 100};
        for (std::uint64_t frame = 101; frame < 400; ++frame) {
            const Mask mask = Plan(schedule, At(frame));
            for (std::size_t i = 0; i < mask.size(); ++i) {
                if (mask[i])
                    last[i] = frame;
                EXPECT_LE(frame - last[i], static_cast<std::uint64_t>(intervals[i]) - 1)
                    << "cascade " << i << " frame " << frame;
            }
        }
    }
}

TEST(ShadowCascadeSchedule, SameFrameIndexAlwaysYieldsTheSameMaskInTwoInstances) {
    auto first = Warm(kLow);
    auto second = Warm(kLow);
    for (std::uint64_t frame = 101; frame < 200; ++frame) {
        const Mask a = Plan(first, At(frame));
        EXPECT_EQ(a, Plan(second, At(frame)));
        // Replaying the same frame (far-world replay, parity captures) repeats the mask.
        EXPECT_EQ(a, Plan(first, At(frame)));
    }
}

TEST(ShadowCascadeSchedule, HighAndUltraRenderEveryCascadeEveryFrame) {
    for (const auto preset : {luminumbra::core::GraphicsPreset::High,
                              luminumbra::core::GraphicsPreset::Ultra,
                              luminumbra::core::GraphicsPreset::Low,
                              luminumbra::core::GraphicsPreset::Medium}) {
        luminumbra::core::GraphicsSettings settings;
        ASSERT_TRUE(luminumbra::core::SelectGraphicsPreset(settings, preset));
        luminumbra::core::ResolvedGraphics resolved;
        std::string error;
        ASSERT_TRUE(luminumbra::core::ResolveGraphics(settings, {}, resolved, error)) << error;
        // The packaged tables ship every tier at one until the lower-tier values are approved.
        EXPECT_EQ(resolved.values.shadow_cascade_update_interval_frames,
                  (std::array<int, 4>{1, 1, 1, 1}));
        ShadowCascadeSchedule schedule;
        schedule.set_intervals(resolved.values.shadow_cascade_update_interval_frames);
        EXPECT_FALSE(schedule.amortised());
        for (std::uint64_t frame = 0; frame < 64; ++frame) {
            Inputs in = At(frame);
            in.camera_position.x += static_cast<float>(frame) * 3.0f; // moves, never jumps
            EXPECT_EQ(Plan(schedule, in), kAll) << "frame " << frame;
        }
    }
    for (std::uint32_t revision = 1; revision <= luminumbra::core::kGraphicsPresetRevision;
         ++revision) {
        luminumbra::core::GraphicsSettings settings;
        settings.preset_revision = revision;
        luminumbra::core::ResolvedGraphics resolved;
        std::string error;
        if (luminumbra::core::ResolveGraphics(settings, {}, resolved, error)) {
            EXPECT_EQ(resolved.values.shadow_cascade_update_interval_frames,
                      (std::array<int, 4>{1, 1, 1, 1}))
                << "revision " << revision;
        }
    }
}

TEST(ShadowCascadeSchedule, FirstPlanInvalidateAndIntervalChangeForceAFullRefresh) {
    ShadowCascadeSchedule schedule;
    schedule.set_intervals(kLow);
    EXPECT_TRUE(schedule.refresh_pending());
    EXPECT_EQ(Plan(schedule, At(100)), kAll);
    EXPECT_FALSE(schedule.refresh_pending());
    EXPECT_NE(Plan(schedule, At(101)), kAll);

    schedule.invalidate(); // resize, shader reload and resource recreation
    EXPECT_EQ(Plan(schedule, At(102)), kAll);
    EXPECT_NE(Plan(schedule, At(103)), kAll);

    schedule.set_intervals(kLow); // unchanged: no refresh
    EXPECT_FALSE(schedule.refresh_pending());
    schedule.set_intervals(kMedium); // preset change
    EXPECT_EQ(Plan(schedule, At(104)), kAll);
    EXPECT_NE(Plan(schedule, At(105)), kAll);
}

TEST(ShadowCascadeSchedule, InvalidateRepeatsOnTheSameFrameIndex) {
    auto schedule = Warm(kLow, 100);
    EXPECT_NE(Plan(schedule, At(101)), kAll);
    schedule.invalidate(); // e.g. a resize in the middle of frame 101
    EXPECT_EQ(Plan(schedule, At(101)), kAll);
}

TEST(ShadowCascadeSchedule, ResizeGenerationChangeForcesAFullRefresh) {
    auto schedule = Warm(kLow);
    Inputs in = At(101);
    in.resize_generation += 1;
    EXPECT_EQ(Plan(schedule, in), kAll);
    in = At(102);
    in.resize_generation += 1;
    EXPECT_NE(Plan(schedule, in), kAll);
}

TEST(ShadowCascadeSchedule, TeleportAndSnapTurnForceAFullRefreshButWalkingDoesNot) {
    auto schedule = Warm(kLow);
    Inputs walk = At(101);
    walk.camera_position.x += ShadowCascadeSchedule::kJumpDistanceM * 0.9f;
    EXPECT_NE(Plan(schedule, walk), kAll);

    Inputs teleport = At(102);
    teleport.camera_position = walk.camera_position + glm::vec3(0.0f, 0.0f, 500.0f);
    EXPECT_EQ(Plan(schedule, teleport), kAll);

    Inputs smooth_turn = At(103);
    smooth_turn.camera_position = teleport.camera_position;
    smooth_turn.camera_forward = glm::normalize(glm::vec3(0.2f, 0.0f, -1.0f));
    EXPECT_NE(Plan(schedule, smooth_turn), kAll);

    Inputs snap = At(104);
    snap.camera_position = teleport.camera_position;
    snap.camera_forward = glm::normalize(glm::vec3(1.0f, 0.0f, 0.2f));
    EXPECT_EQ(Plan(schedule, snap), kAll);
}

TEST(ShadowCascadeSchedule, SunMovementBeyondTheThresholdForcesAFullRefresh) {
    auto schedule = Warm(kLow);
    const glm::vec3 base = At(100).light_direction;
    const auto rotated = [&](float degrees) {
        const float radians = glm::radians(degrees);
        const glm::vec3 axis = glm::normalize(glm::cross(base, glm::vec3(0.0f, 0.0f, 1.0f)));
        return glm::normalize(base * std::cos(radians) +
                              glm::cross(axis, base) * std::sin(radians));
    };
    Inputs slight = At(101);
    slight.light_direction = rotated(0.1f);
    EXPECT_NE(Plan(schedule, slight), kAll);

    // Slow drift is measured against the last full refresh, so it cannot creep past the bound.
    Inputs drifted = At(102);
    drifted.light_direction = rotated(0.5f);
    EXPECT_EQ(Plan(schedule, drifted), kAll);
    Inputs after = At(103);
    after.light_direction = rotated(0.55f);
    EXPECT_NE(Plan(schedule, after), kAll);

    // Sun to moon handover flips the direction entirely.
    Inputs night = At(104);
    night.light_direction = -base;
    EXPECT_EQ(Plan(schedule, night), kAll);
}

TEST(ShadowCascadeSchedule, FrameGapsReversalsAndNonFiniteInputsForceAFullRefresh) {
    auto schedule = Warm(kLow);
    EXPECT_NE(Plan(schedule, At(101)), kAll);
    EXPECT_EQ(Plan(schedule, At(101 + ShadowCascadeSchedule::kMaxInterval + 1)), kAll);
    EXPECT_NE(Plan(schedule, At(111)), kAll);
    // Even a one-frame skip refreshes everything: with interval 4, a cascade due on the skipped
    // frame would otherwise keep its layer for up to 2 * 4 - 1 frames.
    EXPECT_EQ(Plan(schedule, At(113)), kAll);
    EXPECT_NE(Plan(schedule, At(114)), kAll);
    for (std::uint64_t gap = 2; gap <= ShadowCascadeSchedule::kMaxInterval; ++gap) {
        auto gapped = Warm(kLow, 200);
        EXPECT_EQ(Plan(gapped, At(200 + gap)), kAll) << "gap " << gap;
    }
    EXPECT_EQ(Plan(schedule, At(50)), kAll); // frame index moved backwards

    Inputs nan = At(51);
    nan.camera_position.x = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(Plan(schedule, nan), kAll);

    Inputs forced = At(53);
    EXPECT_NE(Plan(schedule, At(52)), kAll);
    forced.force_full_refresh = true; // offscreen previews and stills
    EXPECT_EQ(Plan(schedule, forced), kAll);
}

TEST(ShadowCascadeSchedule, IntervalsAreClampedToTheSupportedRange) {
    EXPECT_EQ(ShadowCascadeSchedule::Sanitized({0, -3, 100, 4}),
              (Intervals{1, 1, ShadowCascadeSchedule::kMaxInterval, 4}));
    ShadowCascadeSchedule schedule;
    schedule.set_intervals({0, 0, 0, 0});
    EXPECT_FALSE(schedule.amortised());
}

TEST(ShadowCascadeSchedule, StaleCascadesKeepTheMatrixTheyWereRenderedWith) {
    const auto matrices = [](float seed) {
        std::vector<glm::mat4> out;
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
            out.push_back(glm::mat4(seed + static_cast<float>(i)));
        return out;
    };
    auto schedule = Warm(kLow, 100);
    std::vector<glm::mat4> stored;
    ShadowCascadeSchedule::MergeMatrices(stored, matrices(1000.0f), kAll);
    ASSERT_EQ(stored, matrices(1000.0f));

    std::array<float, 4> rendered_generation{1000.0f, 1000.0f, 1000.0f, 1000.0f};
    for (std::uint64_t frame = 101; frame < 133; ++frame) {
        const float seed = static_cast<float>(frame) * 10.0f;
        const Mask mask = Plan(schedule, At(frame));
        ShadowCascadeSchedule::MergeMatrices(stored, matrices(seed), mask);
        for (std::size_t i = 0; i < mask.size(); ++i) {
            if (mask[i])
                rendered_generation[i] = seed;
            // The stored matrix always belongs to the frame the cascade last rendered.
            EXPECT_EQ(stored[i], glm::mat4(rendered_generation[i] + static_cast<float>(i)))
                << "cascade " << i << " frame " << frame;
        }
    }
}

TEST(ShadowCascadeSchedule, ShadowPassSkipsUnscheduledCascadesAndPresetsFeedTheSchedule) {
    const std::string pass = ReadSource("src/luminumbra_client/rendering/passes/ShadowPass.cpp");
    ASSERT_FALSE(pass.empty());
    EXPECT_NE(pass.find("if (!render_cascade[static_cast<std::size_t>(i)])"), std::string::npos);
    EXPECT_NE(pass.find("ShadowCascadeSchedule::MergeMatrices("), std::string::npos);
    EXPECT_NE(pass.find("m_schedule.invalidate();"), std::string::npos);
    const std::string pipeline = ReadSource("src/luminumbra_client/rendering/RenderPipeline.cpp");
    ASSERT_FALSE(pipeline.empty());
    EXPECT_NE(pipeline.find("m_shadow_pass->set_cascade_update_intervals("), std::string::npos);
    EXPECT_NE(pipeline.find("shadow_input.force_full_refresh"), std::string::npos);
}

} // namespace
