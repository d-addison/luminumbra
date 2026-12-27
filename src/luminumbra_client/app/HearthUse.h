#pragma once

// Using a hearth: which one is in reach, what the use keys do there and the prompt that says
// so. Every offer is tried on a copy with the simulation's own rules, so the prompt cannot
// disagree with the command that follows.

#include "luminumbra_common/containers/ItemState.h"
#include "luminumbra_common/world/Hearths.h"

#include <cstdint>
#include <glm/vec3.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace Luminumbra::Client::App {

inline constexpr float kHearthReachMetres = 2.0f;
inline constexpr double kHearthLightSeconds = 2.0;
// A shorter press is a tap where the same key can also be held.
inline constexpr double kHearthTapSeconds = 0.3;

// What the player carries in the hand, and what the world can cook. Both empty: nothing to give.
struct HearthHands {
    const luminumbra::game::ItemCatalogue* items = nullptr;
    std::uint32_t type = 0; // the item in the hand, or 0
    Containers::ItemState state{};
    std::uint64_t tick = 0;
};

struct HearthOffer {
    std::uint32_t id = 0;
    Components::FuelBedState state = Components::FuelBedState::Cold;
    std::optional<world::HearthAction> tap;   // the use key, pressed
    std::optional<world::HearthAction> hold;  // the use key, held for kHearthLightSeconds
    std::optional<world::HearthAction> other; // the second key, pressed
    std::string_view reason;                  // why more wood is refused, or empty
    // For Give: the place (from 1) and its name, such as "spit". Empty for fuel.
    std::uint8_t tap_place = 0;
    std::uint8_t other_place = 0;
    std::string_view tap_noun;
    std::string_view other_noun;
    // For Collect: the item id of what the fire gives back.
    std::string_view dish;
};

// The second key means something else when `hands` hold what the fire takes: the first key
// puts it where the rules choose, the second where the most food together can go.
[[nodiscard]] HearthOffer OfferAt(const world::Hearth& hearth, const HearthHands& hands = {});

// The nearest hearth within reach of the player's feet, or null.
[[nodiscard]] const world::Hearth* HearthInReach(std::span<const world::Hearth> hearths,
                                                 const glm::vec3& feet);

// The command line for the session, such as "hearth.light 3". Give and Collect need the
// hearth and the place: see HearthItemCommand.
[[nodiscard]] std::string HearthCommand(std::uint32_t id, world::HearthAction action);
// The command for Give and Collect, for the world's own player. `body` is the id of that
// player's body, so the command works with other avatars in the world too.
[[nodiscard]] std::string HearthItemCommand(const world::Hearth& hearth,
                                            world::HearthAction action,
                                            std::uint8_t place,
                                            std::uint64_t body);
// Places a hearth with a full woodpile. `sky_open` is the open share of the sky, 0 to 1.
[[nodiscard]] std::string HearthPlaceCommand(const glm::vec3& at, float sky_open);

class HearthUse {
public:
    // One frame at `now`, in seconds that only increase. `use` and `other` are whether the
    // keys are down. Returns the action to send. Time without frames, as in a pause, does
    // not count as holding.
    // A key that was already down when the hearth came into reach does nothing.
    std::optional<world::HearthAction>
    Update(const HearthOffer& offer, bool use, bool other, double now);
    // A lost primary gesture must not consume or replay the secondary edge.
    void CancelPrimary();
    // Nothing is in reach, or the player has no control.
    void Leave(bool use, bool other);
    // The place of the offer that the last returned action came from. For Give.
    [[nodiscard]] std::uint8_t Place() const {
        return m_place;
    }

    // 0 to 1 while the use key is held to light the fire.
    [[nodiscard]] float Progress() const;

private:
    std::uint32_t m_id = 0; // the hearth of the current press, 0 without one
    double m_held = 0.0;
    double m_last = 0.0;
    bool m_holding = false; // the press began on an offer to hold
    bool m_use = false;
    bool m_other = false;
    std::uint8_t m_place = 0;
};

// Inner RML of the prompt.
[[nodiscard]] std::string HearthPrompt(const HearthOffer& offer,
                                       std::string_view use_key,
                                       std::string_view other_key,
                                       float progress);

} // namespace Luminumbra::Client::App
