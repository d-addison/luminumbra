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
#include <optional>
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
    static BodyHandsView Holds(std::uint32_t grab,
                               std::uint32_t charge = 0,
                               std::uint64_t item = 5,
                               std::optional<std::uint32_t> local_grab = std::nullopt) {
        BodyHandsView view{kHands, true, grab, charge};
        view.local_grab = local_grab;
        view.object = luminumbra::game::GroundItemKey(item);
        return view;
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
    capture.SetHands(Holds(start.front().sequence));
    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    ASSERT_TRUE(Seal().empty());
    capture.OnGate({false, 2});
    Input::GamepadFrame stale = frame;
    stale.move_x = 0.75f;
    stale.look_y = -0.5f;
    stale.held.set(static_cast<std::size_t>(InputAction::Jump));
    stale.pressed.set(static_cast<std::size_t>(InputAction::Jump));
    capture.OnGamepadFrame(stale.ConnectionOnly(), 0.016);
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

TEST_F(BodyHandsInputTest, ConnectionOnlyDropsStaleControlsWhileKeepingConnectionEvents) {
    Input::GamepadFrame stale;
    stale.connected = true;
    stale.connected_event = true;
    stale.disconnected_event = false;
    stale.move_x = 0.75f;
    stale.move_y = -0.5f;
    stale.look_x = 0.4f;
    stale.look_y = -0.25f;
    stale.left_trigger = 0.8f;
    stale.right_trigger = 0.6f;
    stale.lean = -0.35f;
    stale.held.set(static_cast<std::size_t>(InputAction::Guard));
    stale.held.set(static_cast<std::size_t>(InputAction::Jump));
    stale.pressed.set(static_cast<std::size_t>(InputAction::Jump));
    stale.pressed.set(static_cast<std::size_t>(InputAction::Grab));

    const auto connected = stale.ConnectionOnly();
    EXPECT_TRUE(connected.connected);
    EXPECT_TRUE(connected.connected_event);
    EXPECT_FALSE(connected.disconnected_event);
    EXPECT_FLOAT_EQ(connected.move_x, 0.0f);
    EXPECT_FLOAT_EQ(connected.move_y, 0.0f);
    EXPECT_FLOAT_EQ(connected.look_x, 0.0f);
    EXPECT_FLOAT_EQ(connected.look_y, 0.0f);
    EXPECT_FLOAT_EQ(connected.left_trigger, 0.0f);
    EXPECT_FLOAT_EQ(connected.right_trigger, 0.0f);
    EXPECT_FLOAT_EQ(connected.lean, 0.0f);
    EXPECT_TRUE(connected.held.none());
    EXPECT_TRUE(connected.pressed.none());

    // Deliver while gameplay is open: retaining any stale control would leak into the intent.
    capture.OnGamepadFrame(connected, 0.016);
    EXPECT_TRUE(capture.Active().none());
    EXPECT_EQ(capture.PendingLook().yaw, 0);
    EXPECT_EQ(capture.PendingLook().pitch, 0);
    ++tick;
    const auto intent =
        capture.Seal({1, body::BodyKey{body::BodyKind::Avatar, 7, 1}, 1, tick, tick});
    EXPECT_TRUE(intent.edges.empty());
    EXPECT_EQ(intent.held, std::uint64_t{0});
    EXPECT_EQ(intent.pace, std::uint16_t{0});
    EXPECT_EQ(intent.look_yaw, 0);
    EXPECT_EQ(intent.look_pitch, 0);
    for (const auto axis : intent.axes)
        EXPECT_EQ(axis, 0);

    stale.connected = false;
    stale.connected_event = false;
    stale.disconnected_event = true;
    const auto disconnected = stale.ConnectionOnly();
    EXPECT_FALSE(disconnected.connected);
    EXPECT_FALSE(disconnected.connected_event);
    EXPECT_TRUE(disconnected.disconnected_event);
    EXPECT_FLOAT_EQ(disconnected.move_x, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.move_y, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.look_x, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.look_y, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.left_trigger, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.right_trigger, 0.0f);
    EXPECT_FLOAT_EQ(disconnected.lean, 0.0f);
    EXPECT_TRUE(disconnected.held.none());
    EXPECT_TRUE(disconnected.pressed.none());

    stale.connected = true;
    stale.connected_event = true;
    stale.disconnected_event = true;
    const auto both = stale.ConnectionOnly();
    EXPECT_TRUE(both.connected);
    EXPECT_TRUE(both.connected_event);
    EXPECT_TRUE(both.disconnected_event);
    EXPECT_TRUE(both.held.none());
    EXPECT_TRUE(both.pressed.none());
}

TEST_F(BodyHandsInputTest, DisconnectDoesNotDropPackReplacementAfterPadsItemWasStowed) {
    Input::GamepadFrame frame;
    frame.connected = true;
    frame.held.set(static_cast<std::size_t>(InputAction::Grab));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto first = Seal();
    ASSERT_EQ(first.size(), 1u);
    ASSERT_EQ(first.front().verb, body::verbs::kGrab);
    capture.SetHands(Holds(first.front().sequence));

    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    ASSERT_TRUE(Seal().empty());

    // Stow item A, then take item B from the pack (which assigns kHeldBeforeFirstPress).
    capture.SetHands({kHands, false, 0, 0});
    capture.SetHands(Holds(body::kHeldBeforeFirstPress, 0, 9));
    capture.OnGamepadFrame({}, 0.016);
    EXPECT_TRUE(Seal().empty());

    // Also cover a remote-numbered pickup replaced without an intermediate empty-hand report.
    capture.SetHands({kHands, false, 0, 0});
    frame.held.set(static_cast<std::size_t>(InputAction::Grab));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto second = Only(Seal(), body::verbs::kHandling);
    const auto down =
        std::ranges::find(second, body::EdgeDirection::Down, &body::BodyEdge::direction);
    ASSERT_NE(down, second.end());
    capture.SetHands(Holds(77, 0, 5, down->sequence));
    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    ASSERT_TRUE(Seal().empty());
    capture.SetHands(Holds(body::kHeldBeforeFirstPress, 0, 9, 0u));
    capture.OnGamepadFrame({}, 0.016);
    EXPECT_TRUE(Seal().empty());
}

TEST_F(BodyHandsInputTest, WithdrawingPendingDropKeepsPadsSealedGrabOwnership) {
    Input::GamepadFrame frame;
    frame.connected = true;
    frame.held.set(static_cast<std::size_t>(InputAction::Grab));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto start = Seal();
    ASSERT_EQ(start.size(), 1u);
    ASSERT_EQ(start.front().verb, body::verbs::kGrab);
    capture.SetHands(Holds(start.front().sequence));

    frame.held.reset();
    frame.pressed.reset();
    capture.OnGamepadFrame(frame, 0.016);
    ASSERT_TRUE(Seal().empty());

    // Queue an addressed Drop and withdraw it by opening a menu before sealing.
    frame.held.set(static_cast<std::size_t>(InputAction::Grab));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    (void)capture.TakeFeedback();
    capture.OnGate({false, 2});
    const auto feedback = capture.TakeFeedback();
    EXPECT_NE(
        std::ranges::find(feedback, BodyCaptureFeedbackKind::Withdrawn, &BodyCaptureFeedback::kind),
        feedback.end());
    ASSERT_TRUE(Seal().empty());

    capture.OnGate({true, 3});
    capture.SetHands(Holds(start.front().sequence));
    capture.OnGamepadFrame({}, 0.016);
    const auto end = Seal();
    ASSERT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().verb, body::verbs::kGrab);
    EXPECT_EQ(end.front().direction, body::EdgeDirection::Up);

    // Withdrawing an unsealed pickup Down itself still clears ownership before disconnect.
    capture.SetHands({kHands, false, 0, 0});
    capture.OnGamepadFrame(frame, 0.016);
    capture.OnGate({false, 4});
    ASSERT_TRUE(Seal().empty());
    capture.OnGate({true, 5});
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

TEST_F(BodyHandsInputTest, KeyboardThrowBeforeHostReplyDoesNotUndoPadCancel) {
    capture.SetHands({kHands, true, 40, 0});
    Input::GamepadFrame frame;
    frame.connected = true;
    frame.held.set(static_cast<std::size_t>(InputAction::Throw));
    frame.pressed = frame.held;
    capture.OnGamepadFrame(frame, 0.016);
    const auto pad_throw = Seal();
    ASSERT_EQ(pad_throw.size(), 1u);
    ASSERT_EQ(pad_throw.front().verb, body::verbs::kThrow);

    // Disconnect while charging, then tap keyboard Throw before the host answers.
    capture.OnGamepadFrame({}, 0.016);
    Tap(GLFW_KEY_3);
    const auto key_tap = Seal();
    ASSERT_EQ(key_tap.size(), 1u);
    EXPECT_EQ(key_tap.front().verb, body::verbs::kThrow);

    capture.SetHands({kHands, true, 40, pad_throw.front().sequence});
    const auto cancel = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(cancel.size(), 1u);
    EXPECT_EQ(cancel.front().verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
    EXPECT_EQ(cancel.front().addressed, pad_throw.front().sequence);

    // Holding keyboard Throw across the delayed reply still cancels the pad charge immediately,
    // while keeping the keyboard's own throw alive once the host starts it.
    capture.SetHands({kHands, true, 40, 0});
    capture.OnGamepadFrame(frame, 0.016);
    const auto pad_second = Seal();
    ASSERT_EQ(pad_second.size(), 1u);
    capture.OnGamepadFrame({}, 0.016);
    capture.OnKey(GLFW_KEY_3, GLFW_PRESS);
    const auto key_hold = Seal();
    ASSERT_EQ(key_hold.size(), 1u);

    capture.SetHands({kHands, true, 40, pad_second.front().sequence});
    const auto second_cancel = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(second_cancel.size(), 1u);
    EXPECT_EQ(second_cancel.front().verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
    EXPECT_EQ(second_cancel.front().addressed, pad_second.front().sequence);

    capture.SetHands({kHands, true, 40, key_hold.front().sequence});
    EXPECT_TRUE(Only(Seal(), body::verbs::kModule).empty());
    capture.OnKey(GLFW_KEY_3, GLFW_RELEASE);
    capture.SetHands({kHands, true, 40, key_hold.front().sequence});
    const auto release = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(release.size(), 1u);
    EXPECT_EQ(release.front().verb, static_cast<std::uint8_t>(body::HandVerb::Release));
    EXPECT_EQ(release.front().addressed, key_hold.front().sequence);

    // Remote hosts assign their own charge number; local_charge ties it back to the cancelled
    // press.
    capture.SetHands({kHands, true, 40, 0});
    capture.OnGamepadFrame(frame, 0.016);
    const auto pad_remote = Seal();
    ASSERT_EQ(pad_remote.size(), 1u);
    capture.OnGamepadFrame({}, 0.016);
    Tap(GLFW_KEY_3);
    ASSERT_EQ(Seal().size(), 1u);
    capture.SetHands({kHands, true, 40, 205, std::nullopt, pad_remote.front().sequence});
    const auto remote_cancel = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(remote_cancel.size(), 1u);
    EXPECT_EQ(remote_cancel.front().verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
    EXPECT_EQ(remote_cancel.front().addressed, 205u);
}

TEST_F(BodyHandsInputTest, ARestoredItemKeepsLaterNumbersAhead) {
    capture.SetHands({kHands, true, 900, 0});
    Tap(GLFW_KEY_5);
    const auto drop = Only(Seal(), body::verbs::kModule);
    ASSERT_EQ(drop.size(), 1u);
    EXPECT_EQ(drop[0].addressed, 900u);
    EXPECT_GT(drop[0].sequence, 900u);
}
// What losing the pad may close, as one table: only the grab the pad took, while the hands still
// hold the item that Down took. Every row starts from a fresh capture, so the pad's Down is
// edge 1, which is also the number a pack transfer hands out (kHeldBeforeFirstPress).
TEST(BodyHandsOwnership, LosingThePadClosesOnlyTheGrabItTook) {
    constexpr std::uint32_t kOwn = 0xFFFFFF00u; // the number of the Down itself
    constexpr std::uint64_t kTaken = 5;         // the item the Down asked for
    constexpr std::uint64_t kOther = 9;
    struct Hands {
        bool holding = false;
        std::uint32_t grab = 0;
        std::uint64_t item = 0;
        std::optional<std::uint32_t> local_grab = std::nullopt;
    };
    struct Row {
        const char* name;
        InputDevice owner;
        std::vector<Hands> shown; // what the hands showed, one SetHands each, in order
        bool closes;
    };
    const std::vector<Row> rows = {
        {"pending, never shown", InputDevice::Pad, {}, true},
        {"confirmed, same item", InputDevice::Pad, {{true, kOwn, kTaken}}, true},
        {"confirmed, then empty", InputDevice::Pad, {{true, kOwn, kTaken}, {}}, false},
        {"confirmed, then pack item with the oldest number across a skipped empty tick",
         InputDevice::Pad,
         {{true, kOwn, kTaken}, {true, body::kHeldBeforeFirstPress, kOther}},
         false},
        {"pending, then pack item with the oldest number",
         InputDevice::Pad,
         {{true, body::kHeldBeforeFirstPress, kOther}},
         false},
        {"confirmed, then the same item under another number",
         InputDevice::Pad,
         {{true, kOwn, kTaken}, {true, 500, kTaken}},
         false},
        {"remote pending, number mapped to the Down",
         InputDevice::Pad,
         {{true, 77, kTaken, kOwn}},
         true},
        {"remote confirmed",
         InputDevice::Pad,
         {{true, 77, kTaken, kOwn}, {true, 77, kTaken, kOwn}},
         true},
        {"remote pending, number never mapped", InputDevice::Pad, {{true, 77, kTaken, 0u}}, false},
        {"remote confirmed, then another host number",
         InputDevice::Pad,
         {{true, 77, kTaken, kOwn}, {true, 78, kTaken, 0u}},
         false},
        {"a keyboard grab", InputDevice::Keyboard, {{true, kOwn, kTaken}}, false},
    };
    for (const Row& row : rows) {
        SCOPED_TRACE(row.name);
        BodyBindingConfig config;
        config.tap_hands = true;
        BodyCapture capture(config);
        capture.OnFocus(true);
        capture.OnGate({true, 1});
        capture.SetHands({.module = kHands});
        capture.SetTarget(luminumbra::game::GroundItemKey(kTaken), std::nullopt);
        Input::GamepadFrame frame;
        frame.connected = true;
        capture.OnGamepadFrame(frame, 0.016);
        if (row.owner == InputDevice::Pad) {
            frame.held.set(static_cast<std::size_t>(InputAction::Grab));
            frame.pressed = frame.held;
            capture.OnGamepadFrame(frame, 0.016);
            frame.held.reset();
            frame.pressed.reset();
            capture.OnGamepadFrame(frame, 0.016);
        } else {
            capture.OnKey(GLFW_KEY_5, GLFW_PRESS);
            capture.OnKey(GLFW_KEY_5, GLFW_RELEASE);
        }
        std::uint32_t tick = 0;
        const auto seal = [&] {
            ++tick;
            return capture.Seal({1, body::BodyKey{body::BodyKind::Avatar, 7, 1}, 1, tick, tick})
                .edges;
        };
        const auto taken = seal();
        ASSERT_EQ(taken.size(), 1u);
        ASSERT_EQ(taken.front().verb, body::verbs::kGrab);
        ASSERT_EQ(taken.front().sequence, body::kHeldBeforeFirstPress);
        const auto number = [&](std::uint32_t value) {
            return value == kOwn ? taken.front().sequence : value;
        };
        for (const Hands& shown : row.shown) {
            BodyHandsView view{kHands, shown.holding, number(shown.grab), 0};
            if (shown.local_grab)
                view.local_grab = number(*shown.local_grab);
            if (shown.holding)
                view.object = luminumbra::game::GroundItemKey(shown.item);
            capture.SetHands(view);
        }
        capture.OnGamepadFrame({}, 0.016); // the pad is gone
        const auto after = seal();
        const bool closed = std::ranges::any_of(after, [](const body::BodyEdge& edge) {
            return edge.verb_namespace == body::verbs::kHandling &&
                   edge.verb == body::verbs::kGrab && edge.direction == body::EdgeDirection::Up;
        });
        EXPECT_EQ(closed, row.closes);
        EXPECT_EQ(after.size(), row.closes ? 1u : 0u);
    }
}
} // namespace
