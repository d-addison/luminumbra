// What the use keys offer and do at a hearth.
#include "luminumbra_client/app/HearthUse.h"
#include "luminumbra_client/player/BindingRules.h"
#include "luminumbra_client/player/InputActions.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>

namespace {

using namespace Luminumbra::Client::App;
using Luminumbra::Client::InputAction;
using Luminumbra::Client::kInputActionDefs;
using Luminumbra::Components::FuelBedState;
using Luminumbra::world::Hearth;
using Luminumbra::world::HearthAction;
using Luminumbra::world::Hearths;
using Luminumbra::world::HearthWeatherSpan;

constexpr double kFrame = 1.0 / 60.0;

void Pass(Hearth& hearth, std::uint32_t rain_milli, std::uint64_t ticks) {
    const HearthWeatherSpan span{.rain_milli = rain_milli, .ticks = ticks};
    Hearths::Advance(hearth, std::span(&span, 1));
}

Hearth WithPile(std::size_t logs) {
    Hearths hearths;
    EXPECT_TRUE(hearths.Place({}, 1000, logs).ok());
    return *hearths.Find(1);
}

Hearth Laid(std::size_t bed, std::size_t pile) {
    Hearth hearth = WithPile(bed + pile);
    for (std::size_t i = 0; i < bed; ++i)
        EXPECT_TRUE(Hearths::Apply(hearth, HearthAction::Add).ok());
    return hearth;
}

Hearth Lit(std::size_t bed, std::size_t pile) {
    Hearth hearth = Laid(bed, pile);
    EXPECT_TRUE(Hearths::Apply(hearth, HearthAction::Light).ok());
    return hearth;
}

TEST(HearthUseTest, EachStateOffersOnlyWhatWorks) {
    auto offer = OfferAt(WithPile(2));
    EXPECT_EQ(offer.state, FuelBedState::Cold);
    EXPECT_EQ(offer.tap, HearthAction::Add);
    EXPECT_FALSE(offer.hold || offer.other);
    EXPECT_TRUE(offer.reason.empty());

    offer = OfferAt(WithPile(0));
    EXPECT_FALSE(offer.tap || offer.hold || offer.other);
    EXPECT_EQ(offer.reason, "There is no wood left");

    offer = OfferAt(Laid(1, 1));
    EXPECT_EQ(offer.hold, HearthAction::Light);
    EXPECT_EQ(offer.tap, HearthAction::Add);
    EXPECT_EQ(offer.other, HearthAction::Take);

    offer = OfferAt(Lit(4, 1));
    EXPECT_EQ(offer.state, FuelBedState::Burning);
    EXPECT_FALSE(offer.tap || offer.hold);
    EXPECT_EQ(offer.other, HearthAction::PutOut);
    EXPECT_EQ(offer.reason, "The hearth is full");

    Hearth embers = Lit(1, 2);
    ASSERT_TRUE(Hearths::Apply(embers, HearthAction::PutOut).ok());
    offer = OfferAt(embers);
    EXPECT_EQ(offer.state, FuelBedState::Embers);
    EXPECT_EQ(offer.tap, HearthAction::Add);
    EXPECT_EQ(offer.hold, HearthAction::Light);
    EXPECT_EQ(offer.other, HearthAction::Take);

    Hearth wet = Laid(1, 0);
    Pass(wet, 1000, 1800);
    offer = OfferAt(wet);
    EXPECT_EQ(offer.state, FuelBedState::Wet);
    EXPECT_FALSE(offer.tap || offer.hold);
    EXPECT_EQ(offer.other, HearthAction::Take);
    EXPECT_EQ(offer.reason, "The wood is soaked");
}

TEST(HearthUseTest, AskingDoesNotChangeTheHearth) {
    const Hearth hearth = Laid(1, 1);
    const Hearth before = hearth;
    (void)OfferAt(hearth);
    EXPECT_EQ(hearth.bed, before.bed);
    EXPECT_EQ(hearth.pile, before.pile);
}

TEST(HearthUseTest, TheNearestHearthWithinTwoMetresIsUsed) {
    Hearths hearths;
    ASSERT_TRUE(hearths.Place({0.0f, 0.0f, 0.0f}, 1000, 0).ok());
    ASSERT_TRUE(hearths.Place({3.0f, 0.0f, 0.0f}, 1000, 0).ok());
    const auto at = [&](glm::vec3 feet) {
        const Hearth* hearth = HearthInReach(hearths.All(), feet);
        return hearth ? hearth->id : 0u;
    };
    EXPECT_EQ(at({0.0f, 0.0f, 1.9f}), 1u);
    EXPECT_EQ(at({0.0f, 0.0f, 2.1f}), 0u);
    EXPECT_EQ(at({0.0f, 2.1f, 0.0f}), 0u);
    EXPECT_EQ(at({1.4f, 0.0f, 0.0f}), 1u);
    EXPECT_EQ(at({1.6f, 0.0f, 0.0f}), 2u);
    EXPECT_EQ(HearthInReach({}, {}), nullptr);
}

// Drives HearthUse at 60 frames per second and counts what it sends.
struct Hands {
    HearthUse use;
    double now = 100.0;
    int sent = 0;
    std::optional<HearthAction> last{};

    void Frames(const HearthOffer& offer, bool key, bool other, double seconds) {
        for (int i = static_cast<int>(seconds / kFrame + 0.5); i > 0; --i) {
            now += kFrame;
            if (const auto action = use.Update(offer, key, other, now)) {
                ++sent;
                last = action;
            }
        }
    }
};

TEST(HearthUseTest, HoldingLightsOnceAndTappingAdds) {
    const auto offer = OfferAt(Laid(1, 1));
    Hands hands;
    hands.Frames(offer, false, false, kFrame);
    hands.Frames(offer, true, false, 1.9);
    EXPECT_EQ(hands.sent, 0);
    EXPECT_GT(hands.use.Progress(), 0.9f);
    hands.Frames(offer, true, false, 5.0);
    EXPECT_EQ(hands.sent, 1);
    EXPECT_EQ(hands.last, HearthAction::Light);
    EXPECT_EQ(hands.use.Progress(), 0.0f);

    hands.Frames(offer, false, false, 0.1);
    hands.Frames(offer, true, false, 0.1);
    EXPECT_EQ(hands.sent, 1);
    hands.Frames(offer, false, false, 0.1);
    EXPECT_EQ(hands.sent, 2);
    EXPECT_EQ(hands.last, HearthAction::Add);

    // Neither a tap nor long enough.
    hands.Frames(offer, true, false, 1.0);
    hands.Frames(offer, false, false, 0.1);
    EXPECT_EQ(hands.sent, 2);
}

TEST(HearthUseTest, AHoldNeedsTheSameHearthAndUnbrokenPlay) {
    auto offer = OfferAt(Laid(1, 1));
    Hands hands;
    hands.Frames(offer, true, false, 1.5);
    auto next = offer;
    next.id = 2;
    hands.Frames(next, true, false, 3.0);
    EXPECT_EQ(hands.sent, 0) << "The key was down on arrival";

    hands.Frames(offer, false, false, 0.1);
    hands.Frames(offer, true, false, 1.0);
    hands.now += 60.0; // the game was paused
    hands.Frames(offer, true, false, 0.5);
    EXPECT_EQ(hands.sent, 0);

    hands.use.Leave(true, true);
    hands.Frames(offer, true, true, 3.0);
    EXPECT_EQ(hands.sent, 0);
}

TEST(HearthUseTest, WithoutAHoldThePressItselfActs) {
    const auto offer = OfferAt(Lit(1, 2));
    ASSERT_FALSE(offer.hold);
    Hands hands;
    hands.Frames(offer, true, false, kFrame);
    EXPECT_EQ(hands.last, HearthAction::Add);
    hands.Frames(offer, true, false, 3.0);
    EXPECT_EQ(hands.sent, 1);
    hands.Frames(offer, false, true, 1.0);
    EXPECT_EQ(hands.sent, 2);
    EXPECT_EQ(hands.last, HearthAction::PutOut);
}

TEST(HearthUseTest, ThePromptNamesTheBoundKeysAndTheReason) {
    const auto laid = HearthPrompt(OfferAt(Laid(1, 1)), "F", "<", 0.0f);
    EXPECT_NE(laid.find("hold <strong>F</strong> light the fire"), std::string::npos) << laid;
    EXPECT_NE(laid.find("tap <strong>F</strong> add a log"), std::string::npos) << laid;
    EXPECT_NE(laid.find("<strong>&lt;</strong> take a log back"), std::string::npos) << laid;
    const auto full = HearthPrompt(OfferAt(Lit(4, 1)), "F", "L", 0.0f);
    EXPECT_NE(full.find("The hearth is full"), std::string::npos) << full;
    EXPECT_EQ(full.find("<strong>F</strong>"), std::string::npos) << full;
    EXPECT_NE(HearthPrompt(OfferAt(Laid(1, 1)), "F", "L", 0.5f).find("width: 50%"),
              std::string::npos);
}

TEST(HearthUseTest, CommandsNameTheHearth) {
    EXPECT_EQ(HearthCommand(3, HearthAction::Add), "hearth.add 3");
    EXPECT_EQ(HearthCommand(3, HearthAction::Take), "hearth.take 3");
    EXPECT_EQ(HearthCommand(3, HearthAction::Light), "hearth.light 3");
    EXPECT_EQ(HearthCommand(64, HearthAction::PutOut), "hearth.put_out 64");
    EXPECT_EQ(HearthPlaceCommand({-1.5f, 0.25f, 12.0f}, 0.5f),
              "hearth.place -1.500 0.250 12.000 0.500 8");
}

TEST(HearthUseTest, UseOwnsItsKeysByDefault) {
    const auto key_of = [](const auto& def) {
        return def.default_key;
    };
    const auto def = [](InputAction action) {
        return kInputActionDefs[static_cast<std::size_t>(action)];
    };
    EXPECT_EQ(def(InputAction::Interact).default_key, GLFW_KEY_F);
    EXPECT_EQ(def(InputAction::LeanRight).default_key, GLFW_KEY_E);
    for (const auto action :
         {InputAction::Interact, InputAction::InteractOther, InputAction::FarmPlant}) {
        EXPECT_TRUE(Luminumbra::Client::ListedInSettings(action));
        EXPECT_EQ(Luminumbra::Client::FindBindingConflict(action, def(action).default_key, key_of),
                  nullptr);
        for (const auto& body : kInputActionDefs) { // body keys are never checked for conflicts
            EXPECT_TRUE(body.action == action || body.default_key != def(action).default_key)
                << body.name;
        }
    }
}

} // namespace
