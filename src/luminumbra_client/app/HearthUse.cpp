#include "app/HearthUse.h"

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
    }
    return "";
}

} // namespace

HearthOffer OfferAt(const Hearth& hearth) {
    HearthOffer offer{.id = hearth.id,
                      .state = Hearths::Rules().StateOf(hearth.bed),
                      .tap = {},
                      .hold = {},
                      .other = {},
                      .reason = {}};
    const auto possible = [&](HearthAction action) -> std::optional<HearthAction> {
        return Try(hearth, action).ok() ? std::optional(action) : std::nullopt;
    };
    if (const auto add = Try(hearth, HearthAction::Add); add.ok())
        offer.tap = HearthAction::Add;
    else
        offer.reason = world::HearthRefusalText(add);
    offer.hold = possible(HearthAction::Light);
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
    if (other_pressed) {
        m_id = 0; // one action at a time
        return offer.other;
    }
    if (pressed) {
        m_id = offer.id;
        m_held = 0.0;
        m_holding = offer.hold.has_value();
        if (!m_holding) {
            m_id = 0;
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
        return m_held < kHearthTapSeconds ? offer.tap : std::nullopt;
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
    const auto line = [&](std::string_view before, std::string_view key, std::string_view text) {
        out += "<div>" + std::string(before) + "<strong>" + Escaped(key) + "</strong> " +
               std::string(text) + "</div>";
    };
    if (progress > 0.0f) {
        const auto percent = std::to_string(std::lround(progress * 20.0f) * 5);
        return "<div>lighting the fire</div><div class=\"hud-use-bar\" style=\"width: " + percent +
               "%;\"></div>";
    }
    if (offer.hold)
        line("hold ", use_key, Verb(*offer.hold));
    if (!offer.reason.empty())
        out += "<div class=\"hud-use-reason\">" + Escaped(offer.reason) + "</div>";
    if (offer.tap)
        line(offer.hold ? "tap " : "", use_key, Verb(*offer.tap));
    if (offer.other)
        line("", other_key, Verb(*offer.other));
    return out;
}

} // namespace Luminumbra::Client::App
