// The keys for taking, putting down and throwing an item, seen from the capture. The body's
// answers come back through SetHands, as in the live game.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "player/BodyCapture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace {
namespace body = luminumbra::body;
using namespace Luminumbra::Client;

constexpr std::uint16_t kHands = 19;

class BodyHandsInputTest : public testing::Test {
protected:
    BodyCapture capture{[] {
        BodyBindingConfig config;
        config.tap_hands = true;
        return config;
    }()};
    std::uint32_t tick = 0;

    void SetUp() override {
        capture.OnFocus(true);
        capture.OnGate({true, 1});
        capture.SetHands({.module = kHands});
        capture.SetTarget(luminumbra::game::GroundItemKey(5), std::nullopt);
    }
    void Tap(int key) {
        capture.OnKey(key, GLFW_PRESS);
        capture.OnKey(key, GLFW_RELEASE);
    }
    std::vector<body::BodyEdge> Seal() {
        ++tick;
        return capture.Seal({1, body::BodyKey{body::BodyKind::Avatar, 7, 1}, 1, tick, tick}).edges;
    }
    static std::vector<body::BodyEdge> Only(std::vector<body::BodyEdge> edges, std::uint8_t space) {
        std::erase_if(edges, [&](const auto& edge) { return edge.verb_namespace != space; });
        return edges;
    }
};

TEST_F(BodyHandsInputTest, TheGrabKeyTakesAndThenPutsDown) {
    Tap(GLFW_KEY_5);
    const auto take = Only(Seal(), body::verbs::kHandling);
    const auto down =
        std::ranges::find(take, body::EdgeDirection::Down, &body::BodyEdge::direction);
    ASSERT_NE(down, take.end());
    EXPECT_EQ(down->verb, body::verbs::kGrab);
    EXPECT_EQ(down->target, luminumbra::game::GroundItemKey(5));

    capture.SetHands({kHands, true, down->sequence, 0});
    Tap(GLFW_KEY_5);
    const auto drop = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(drop.size(), 1u);
    EXPECT_EQ(drop[0].module, kHands);
    EXPECT_EQ(drop[0].verb, static_cast<std::uint8_t>(body::HandVerb::Drop));
    EXPECT_EQ(drop[0].addressed, down->sequence);
}

TEST_F(BodyHandsInputTest, AThrowChargesWhileItsKeyIsDown) {
    capture.SetHands({kHands, true, 40, 0});
    capture.OnKey(GLFW_KEY_3, GLFW_PRESS);
    const auto start = Only(Seal(), body::verbs::kHandling);
    ASSERT_EQ(start.size(), 1u);
    EXPECT_EQ(start[0].verb, body::verbs::kThrow);
    const BodyHandsView charging{kHands, true, 40, start[0].sequence};
    for (int i = 0; i < 5; ++i) {
        capture.SetHands(charging);
        EXPECT_TRUE(Only(Seal(), body::verbs::kModule).empty()) << i;
    }
    capture.OnKey(GLFW_KEY_3, GLFW_RELEASE);
    capture.SetHands(charging);
    const auto release = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(release.size(), 1u);
    EXPECT_EQ(release[0].verb, static_cast<std::uint8_t>(body::HandVerb::Release));
    EXPECT_EQ(release[0].addressed, start[0].sequence);
    // The host has not answered yet. One request is enough.
    capture.SetHands(charging);
    EXPECT_TRUE(Only(Seal(), body::verbs::kModule).empty());
}

TEST_F(BodyHandsInputTest, AMenuCallsTheThrowOffInsteadOfLettingItGo) {
    capture.SetHands({kHands, true, 40, 0});
    capture.OnKey(GLFW_KEY_3, GLFW_PRESS);
    const auto start = Only(Seal(), body::verbs::kHandling);
    ASSERT_EQ(start.size(), 1u);
    capture.OnGate({false, 2});
    capture.SetHands({kHands, true, 40, start[0].sequence});
    const auto edges = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(edges.size(), 1u);
    EXPECT_EQ(edges[0].verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
}

TEST_F(BodyHandsInputTest, DisconnectClosesThePadsTapGrabAfterRelease) {
    Input::GamepadFrame frame;
    frame.connected = true;
    frame.held.set(static_cast<std::size_t>(InputAction::Grab));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto start = Seal();
    ASSERT_EQ(start.size(), 1u);
    ASSERT_EQ(start.front().verb, body::verbs::kGrab);
    capture.SetHands({kHands, true, start.front().sequence, 0});
    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    ASSERT_TRUE(Seal().empty());
    capture.OnGate({false, 2});
    capture.OnGamepadFrame(frame.ConnectionOnly(), 0.016);
    ASSERT_TRUE(Seal().empty());
    capture.OnGate({true, 3});
    capture.OnGamepadFrame({}, 0.016);
    const auto end = Seal();
    ASSERT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().verb, body::verbs::kGrab);
    EXPECT_EQ(end.front().direction, body::EdgeDirection::Up);
    capture.OnGamepadFrame({}, 0.016);
    EXPECT_TRUE(Seal().empty());
}

TEST_F(BodyHandsInputTest, DisconnectCancelsOnlyThePadsChargedThrow) {
    capture.SetHands({kHands, true, 40, 0});
    Input::GamepadFrame frame;
    frame.connected = true;
    frame.held.set(static_cast<std::size_t>(InputAction::Throw));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto start = Seal();
    ASSERT_EQ(start.size(), 1u);
    capture.OnGamepadFrame({}, 0.016);
    capture.SetHands({kHands, true, 40, start.front().sequence});
    const auto cancel = Seal();
    ASSERT_EQ(cancel.size(), 1u);
    EXPECT_EQ(cancel.front().verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
    EXPECT_EQ(cancel.front().addressed, start.front().sequence);

    capture.OnKey(GLFW_KEY_3, GLFW_PRESS);
    const auto key = Seal();
    ASSERT_EQ(key.size(), 1u);
    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    capture.OnGamepadFrame({}, 0.016);
    capture.SetHands({kHands, true, 40, key.front().sequence});
    EXPECT_TRUE(Seal().empty());
}

TEST_F(BodyHandsInputTest, ARestoredItemKeepsLaterNumbersAhead) {
    capture.SetHands({kHands, true, 900, 0});
    Tap(GLFW_KEY_5);
    const auto drop = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(drop.size(), 1u);
    EXPECT_EQ(drop[0].addressed, 900u);
    EXPECT_GT(drop[0].sequence, 900u);
}
} // namespace
