#include "audio/Spatializer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace {
using namespace Luminumbra::Client::Audio;

struct Output {
    std::array<float, kMixBlockFrames> left{};
    std::array<float, kMixBlockFrames> right{};
    [[nodiscard]] StereoMix mix() {
        return {left, right};
    }
};

class PanSpatializerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ones_.fill(1.0f);
        ASSERT_TRUE(pan_.Prepare());
    }
    Output Render(const glm::vec3& position, const ListenerPose& listener = {}, float radius = 0) {
        Output out;
        pan_.BeginBlock({.listener = listener});
        pan_.RenderVoice(
            {.sound = 1, .slot = 3, .position = position, .radius_m = radius}, ones_, out.mix());
        pan_.EndBlock(out.mix());
        return out;
    }
    PanSpatializer pan_;
    std::array<float, kMixBlockFrames> ones_{};
};

TEST_F(PanSpatializerTest, PlacesSoundsOnTheirOwnSideAtConstantPower) {
    for (const float x : {-10.0f, -3.0f, 0.0f, 3.0f, 10.0f}) {
        pan_.StartVoice(3);
        const Output out = Render({x, 0.0f, -4.0f});
        const float left = out.left.back(), right = out.right.back();
        EXPECT_NEAR(left * left + right * right, 1.0f, 1e-5f);
        if (x < 0)
            EXPECT_GT(left, right);
        else if (x > 0)
            EXPECT_GT(right, left);
        else
            EXPECT_NEAR(left, right, 1e-6f);
    }
}

TEST_F(PanSpatializerTest, FollowsTheListenersOrientation) {
    // Facing +X, world -Z is on the left.
    const Output out = Render({0.0f, 0.0f, -5.0f}, {.forward = {1.0f, 0.0f, 0.0f}});
    EXPECT_GT(out.left.back(), 0.99f);
    EXPECT_LT(out.right.back(), 0.01f);
}

TEST_F(PanSpatializerTest, SideChangeRampsInsteadOfJumping) {
    float last = Render({-5.0f, 0.0f, 0.0f}).right.back();
    const Output out = Render({5.0f, 0.0f, 0.0f});
    for (const float sample : out.right) {
        EXPECT_LT(std::abs(sample - last), 0.01f);
        last = sample;
    }
    EXPECT_NEAR(last, 1.0f, 1e-5f);
}

TEST_F(PanSpatializerTest, NewSoundInASlotStartsAtItsOwnPosition) {
    Render({-5.0f, 0.0f, 0.0f});
    pan_.StartVoice(3);
    EXPECT_NEAR(Render({5.0f, 0.0f, 0.0f}).right.front(), 1.0f, 1e-5f);
}

TEST_F(PanSpatializerTest, SoundAroundTheListenerIsCentred) {
    const Output out = Render({0.1f, 0.0f, 0.0f}, {}, 20.0f);
    EXPECT_NEAR(out.left.back(), out.right.back(), 0.01f);
}

TEST_F(PanSpatializerTest, AddsToTheMixAndStaysFiniteOnBadInput) {
    Output out;
    out.left.fill(2.0f);
    pan_.BeginBlock({.listener = {.up = {0.0f, 0.0f, -1.0f}}}); // up parallel to forward
    pan_.RenderVoice({.slot = 0}, ones_, out.mix());
    pan_.RenderVoice({.slot = kMaxRenderedVoices}, ones_, out.mix());
    EXPECT_NEAR(out.left.back(), 2.0f + std::sqrt(0.5f), 1e-5f);
    EXPECT_TRUE(std::ranges::all_of(out.right, [](float v) { return std::isfinite(v); }));
}

} // namespace
