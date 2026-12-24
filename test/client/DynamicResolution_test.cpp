#include "luminumbra_client/rendering/DynamicResolution.h"

#include <cmath>
#include <deque>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

namespace {

using Luminumbra::Rendering::DynamicResolution;
using Luminumbra::Rendering::DynamicResolutionConfig;

constexpr DynamicResolutionConfig kConfig{.budget_ms = 10.0};
constexpr int kTimingDelay = 3;

// Renders frames whose GPU cost depends on the scale. Timings arrive late, as in the client.
std::vector<float>
Simulate(DynamicResolution& controller, int frames, const std::function<double(int, float)>& cost) {
    std::vector<float> changes;
    std::deque<DynamicResolution::Sample> pending;
    for (int frame = 0; frame < frames; ++frame) {
        const float scale = controller.scale();
        pending.push_back({cost(frame, scale), scale});
        std::optional<DynamicResolution::Sample> ready;
        if (pending.size() > kTimingDelay) {
            ready = pending.front();
            pending.pop_front();
        }
        if (const auto changed = controller.observe(ready))
            changes.push_back(*changed);
    }
    return changes;
}

std::function<double(int, float)> PerPixel(double full_ms) {
    return [full_ms](int, float scale) {
        return full_ms * scale * scale;
    };
}

TEST(DynamicResolution, AFrameWithinBudgetKeepsThePlayersScale) {
    DynamicResolution controller(kConfig);
    EXPECT_TRUE(Simulate(controller, 5000, PerPixel(9.9)).empty());
    EXPECT_FLOAT_EQ(controller.scale(), 1.0f);
}

TEST(DynamicResolution, ASteadyOverloadIsFixedByOneChange) {
    DynamicResolution controller(kConfig);
    const auto changes = Simulate(controller, 5000, PerPixel(16.0));
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_FLOAT_EQ(changes[0], 0.75f);
    EXPECT_LE(16.0 * changes[0] * changes[0], 10.0);
}

TEST(DynamicResolution, ShortHitchesAreIgnored) {
    DynamicResolution controller(kConfig);
    EXPECT_TRUE(Simulate(controller, 5000, [](int frame, float scale) {
                    return (frame % 60 < 4 ? 80.0 : 8.0) * scale * scale;
                }).empty());
}

TEST(DynamicResolution, TheScaleComesBackOneStepAtATime) {
    DynamicResolution controller(kConfig);
    Simulate(controller, 100, PerPixel(16.0));
    const auto changes = Simulate(controller, 2000, PerPixel(5.0));
    ASSERT_EQ(changes.size(), 5u);
    float previous = 0.75f;
    for (const float scale : changes) {
        EXPECT_NEAR(scale - previous, 0.05f, 1e-5f);
        previous = scale;
    }
    EXPECT_FLOAT_EQ(controller.scale(), 1.0f);
}

TEST(DynamicResolution, LimitsHoldUnderAnImpossibleLoad) {
    DynamicResolution controller(
        {.budget_ms = 10.0, .max_scale = 0.8f, .min_scale = 0.6f, .step = 0.07f});
    const auto changes = Simulate(controller, 5000, PerPixel(500.0));
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_NEAR(changes[0], 0.66f, 1e-5f);
}

// A load no scale model predicts: fine at 0.95, far over budget at 1.0.
TEST(DynamicResolution, RaisesThatFailBecomeRare) {
    DynamicResolution controller(kConfig);
    const auto cost = [](int, float scale) {
        return scale > 0.97f ? 11.0 : 5.0;
    };
    const auto early = Simulate(controller, 4000, cost);
    const auto late = Simulate(controller, 10000, cost);
    EXPECT_GE(early.size(), 5u);
    EXPECT_LE(early.size(), 12u);
    // At the longest wait: at most one attempt, up and back down, per 1920 samples.
    EXPECT_GE(late.size(), 2u);
    EXPECT_LE(late.size(), 12u);
    for (const float scale : late)
        EXPECT_GE(scale, 0.95f - 1e-5f);
}

TEST(DynamicResolution, TimingsFromAnotherScaleOrWithoutAValueAreIgnored) {
    DynamicResolution controller(kConfig);
    for (int i = 0; i < 100; ++i) {
        EXPECT_FALSE(controller.observe(std::nullopt));
        EXPECT_FALSE(controller.observe(DynamicResolution::Sample{50.0, 0.8f}));
        EXPECT_FALSE(controller.observe(
            DynamicResolution::Sample{std::numeric_limits<double>::quiet_NaN(), 1.0f}));
        EXPECT_FALSE(controller.observe(DynamicResolution::Sample{0.0, 1.0f}));
    }
    EXPECT_FLOAT_EQ(controller.scale(), 1.0f);
}

TEST(DynamicResolution, AnInvalidSetupStaysAtThePlayersScale) {
    for (const auto& config : {DynamicResolutionConfig{},
                               DynamicResolutionConfig{.budget_ms = 10.0, .min_scale = 2.0f},
                               DynamicResolutionConfig{.budget_ms = 10.0, .step = 0.0f}}) {
        DynamicResolution controller(config);
        EXPECT_FALSE(controller.enabled());
        EXPECT_TRUE(Simulate(controller, 100, PerPixel(50.0)).empty());
        EXPECT_FLOAT_EQ(controller.scale(), 1.0f);
    }
}

} // namespace
