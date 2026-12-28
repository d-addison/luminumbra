#pragma once

// Tells the local player about a place the first time they come near it. The saved list
// belongs to the GameSession; this only decides when to speak, in own and visited worlds.

#include "luminumbra_common/world/PlaceDiscovery.h"

#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

class PlaceNotice {
public:
    // The HUD appears shortly after entry. A notice before that would be lost.
    static constexpr double kSettleSeconds = 2.0;
    static constexpr const char* kSound = "ui_world_loaded";

    // Start of a world, with the places its save already lists.
    void enter(world::DiscoveredPlaces known);

    // The text to show now, if any. Searches the world once per two metres walked.
    std::optional<std::string>
    update(const Systems::SHIELD_WorldSystem& world, const Vec3& feet, double seconds);

private:
    world::DiscoveredPlaces m_known;
    world::PlaceSearchGate m_search;
    double m_settle = kSettleSeconds;
};

// "You found a cairn." The word is the structure kind of the world data.
std::string PlaceNoticeText(const std::vector<world::DiscoveredPlace>& found);

} // namespace Luminumbra::Client::App
