#include "app/HearthUse.h"

#include "luminumbra_common/game/CookingTable.h"
#include "luminumbra_common/game/ItemCatalogue.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Components::FuelBedState;
using world::Hearth;
using world::HearthAction;
using world::HearthResult;
using world::Hearths;

HearthResult Try(Hearth hearth, HearthAction action) {
    return Hearths::Apply(hearth, action);
}

std::string Escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '<')
            out += "&lt;";
        else if (c == '&')
            out += "&amp;";
        else
            out += c;
    }
    return out;
}

std::string_view Verb(HearthAction action) {
    switch (action) {
        case HearthAction::Add:
            return "add a log";
        case HearthAction::Take:
            return "take a log back";
        case HearthAction::Light:
            return "light the fire";
        case HearthAction::PutOut:
            return "put the fire out";
        case HearthAction::Give:
            return "put it on";
        case HearthAction::Collect:
            return "take the food off";
    }
    return "";
}

// "put it on the spit", "take the cooked fish off".
std::string Text(HearthAction action, std::string_view noun, std::string_view dish) {
    if (action == HearthAction::Give)
        return noun.empty() ? "put it on the fire" : "put it on the " + std::string(noun);
    if (action == HearthAction::Collect && !dish.empty())
        return "take the " + std::string(dish) + " off";
    return std::string(Verb(action));
}

std::string Plain(std::string_view id) {
    std::string out(id);
    std::ranges::replace(out, '-', ' ');
    return out;
}

} // namespace

namespace {

using luminumbra::game::CookingTable;

// Where the item would go, from 1: the place that changed. Zero for fuel and for a refusal.
std::uint8_t PlaceOf(const Hearth& before, const Hearth& after) {
    for (std::size_t i = 0; i < before.cook.size(); ++i)
        if (before.cook[i].count != after.cook[i].count)
            return static_cast<std::uint8_t>(i + 1);
    return 0;
}

// The offers that the item in the hand makes. The first key takes the place that the rules
// choose. The second takes the last place the item could go to otherwise, if there is one.
void OfferHeld(const Hearth& hearth, const HearthHands& hands, HearthOffer& offer) {
    const CookingTable* table = hands.items->Cooking().get();
    const auto give = [&](std::uint8_t place, Hearth& copy) {
        return Hearths::Give(copy, *hands.items, hands.type, hands.state, hands.tick, place);
    };
    const auto noun = [&](std::uint8_t place) -> std::string_view {
        return place != 0 && table && place <= table->Holders().size()
                   ? std::string_view(table->Holders()[place - 1u].id)
                   : std::string_view();
    };
    Hearth chosen = hearth;
    const auto result = give(Hearths::kAnyPlace, chosen);
    if (!result.ok()) {
        // A tool or a stone in the hand is not a reason to say anything.
        if (result.refusal != world::HearthRefusal::NotForTheFire)
            offer.reason = world::HearthRefusalText(result);
        return;
    }
    offer.tap = HearthAction::Give;
    offer.tap_place = PlaceOf(hearth, chosen);
    offer.tap_noun = noun(offer.tap_place);
    if (offer.tap_place == 0)
        return; // fuel: the bed has one place
    for (std::size_t place = table->Holders().size(); place > 0; --place) {
        Hearth other = hearth;
        if (place != offer.tap_place && give(static_cast<std::uint8_t>(place), other).ok()) {
            offer.other = HearthAction::Give;
            offer.other_place = static_cast<std::uint8_t>(place);
            offer.other_noun = noun(offer.other_place);
            return;
        }
    }
}

} // namespace

HearthOffer OfferAt(const Hearth& hearth, const HearthHands& hands) {
    HearthOffer offer{.id = hearth.id,
                      .state = Hearths::Rules().StateOf(hearth.bed),
                      .tap = {},
                      .hold = {},
                      .other = {},
                      .reason = {}};
    const auto possible = [&](HearthAction action) -> std::optional<HearthAction> {
        return Try(hearth, action).ok() ? std::optional(action) : std::nullopt;
    };
    if (hands.items && hands.type != 0)
        OfferHeld(hearth, hands, offer);
    if (!offer.tap) {
        const auto add = Try(hearth, HearthAction::Add);
        if (add.ok())
            offer.tap = HearthAction::Add;
        else if (offer.reason.empty())
            offer.reason = world::HearthRefusalText(add);
    }
    offer.hold = possible(HearthAction::Light);
    if (!offer.other && hands.items) {
        Hearth taken = hearth;
        world::CookOutput dish;
        if (hands.type == 0 &&
            Hearths::Collect(taken, *hands.items, hands.tick, dish, false).ok()) {
            offer.other = HearthAction::Collect;
            if (const auto* item = hands.items->FindByType(dish.type))
                offer.dish = item->id;
        }
    }
    if (!offer.other)
        offer.other = possible(HearthAction::PutOut);
    if (!offer.other)
        offer.other = possible(HearthAction::Take);
    // Soaked wood is the more useful thing to know.
    if (offer.state == FuelBedState::Wet)
        offer.reason = world::HearthRefusalText(Try(hearth, HearthAction::Light));
    return offer;
}

const Hearth* HearthInReach(std::span<const Hearth> hearths, const glm::vec3& feet) {
    const Hearth* nearest = nullptr;
    float best = kHearthReachMetres * kHearthReachMetres;
    for (const auto& hearth : hearths) {
        const glm::vec3 to = hearth.Position() - feet;
        const float distance = to.x * to.x + to.y * to.y + to.z * to.z;
        if (distance <= best && (!nearest || distance < best)) {
            nearest = &hearth;
            best = distance;
        }
    }
    return nearest;
}

std::string HearthCommand(std::uint32_t id, HearthAction action) {
    const char* name = "hearth.add ";
    if (action == HearthAction::Take)
        name = "hearth.take ";
    else if (action == HearthAction::Light)
        name = "hearth.light ";
    else if (action == HearthAction::PutOut)
        name = "hearth.put_out ";
    return name + std::to_string(id);
}

std::string HearthItemCommand(const Hearth& hearth,
                              HearthAction action,
                              std::uint8_t place,
                              std::uint64_t body) {
    return action == HearthAction::Give
               ? world::HearthGiveCommand(hearth.id, place, hearth.position_mm, body)
               : world::HearthCollectCommand(hearth.id, hearth.position_mm, body);
}

std::string HearthPlaceCommand(const glm::vec3& at, float sky_open) {
    std::string line = "hearth.place";
    for (const float value : {at.x, at.y, at.z, sky_open}) {
        std::array<char, 64> text{};
        const auto end = std::to_chars(
            text.data(), text.data() + text.size(), value, std::chars_format::fixed, 3);
        line += ' ';
        line.append(text.data(), end.ptr);
    }
    return line + ' ' + std::to_string(world::kWoodpileLogs);
}

std::optional<HearthAction>
HearthUse::Update(const HearthOffer& offer, bool use, bool other, double now) {
    constexpr double kLongestFrame = 0.1;
    const double seconds = std::clamp(now - std::exchange(m_last, now), 0.0, kLongestFrame);
    const bool pressed = use && !std::exchange(m_use, use);
    const bool other_pressed = other && !std::exchange(m_other, other);
    m_use = use;
    m_other = other;
    m_place = 0;
    if (other_pressed) {
        m_id = 0; // one action at a time
        m_place = offer.other_place;
        return offer.other;
    }
    if (pressed) {
        m_id = offer.id;
        m_held = 0.0;
        m_holding = offer.hold.has_value();
        if (!m_holding) {
            m_id = 0;
            m_place = offer.tap_place;
            return offer.tap;
        }
        return std::nullopt;
    }
    if (m_id != offer.id || !offer.hold) { // walked to another hearth, or the wood got wet
        m_id = 0;
        return std::nullopt;
    }
    if (!use) {
        m_id = 0;
        if (m_held >= kHearthTapSeconds)
            return std::nullopt;
        m_place = offer.tap_place;
        return offer.tap;
    }
    m_held += seconds;
    if (m_held < kHearthLightSeconds)
        return std::nullopt;
    m_id = 0; // until the key is pressed again
    return offer.hold;
}

void HearthUse::CancelPrimary() {
    Leave(false, m_other);
}

void HearthUse::Leave(bool use, bool other) {
    m_id = 0;
    m_use = use;
    m_other = other;
}

float HearthUse::Progress() const {
    if (m_id == 0 || m_held < kHearthTapSeconds)
        return 0.0f;
    return static_cast<float>((std::min)(1.0, m_held / kHearthLightSeconds));
}

std::string HearthPrompt(const HearthOffer& offer,
                         std::string_view use_key,
                         std::string_view other_key,
                         float progress) {
    std::string out;
    const auto line = [&](std::string_view before, std::string_view key, const std::string& text) {
        out += "<div>" + std::string(before) + "<strong>" + Escaped(key) + "</strong> " +
               Escaped(text) + "</div>";
    };
    if (progress > 0.0f) {
        const auto percent = std::to_string(std::lround(progress * 20.0f) * 5);
        return "<div>lighting the fire</div><div class=\"hud-use-bar\" style=\"width: " + percent +
               "%;\"></div>";
    }
    if (offer.hold)
        line("hold ", use_key, Text(*offer.hold, {}, {}));
    if (!offer.reason.empty())
        out += "<div class=\"hud-use-reason\">" + Escaped(offer.reason) + "</div>";
    if (offer.tap)
        line(
            offer.hold ? "tap " : "", use_key, Text(*offer.tap, offer.tap_noun, Plain(offer.dish)));
    if (offer.other)
        line("", other_key, Text(*offer.other, offer.other_noun, Plain(offer.dish)));
    return out;
}

} // namespace Luminumbra::Client::App
