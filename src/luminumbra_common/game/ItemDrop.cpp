#include "ItemDrop.h"

#include "../systems/FarmingSystem.h"
#include "../world/GameSession.h"
#include "ItemCatalogue.h"
#include "StrictItemJson.h"

#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>

namespace luminumbra::game {

bool ParseFarmingInventory(std::string_view metadata, int& seeds, std::string& error) {
    try {
        const auto document = detail::ParseUniqueKeys(metadata);
        if (!document.is_object())
            throw std::invalid_argument("expected world metadata");
        if (document.contains("farmingInventory")) {
            const auto& block = document.at("farmingInventory");
            constexpr auto kMaxSeeds = static_cast<std::uint64_t>(std::numeric_limits<int>::max());
            if (!block.is_object() || block.size() != 2 ||
                !block.at("version").is_number_unsigned() || block.at("version") != 1 ||
                !block.at("seeds").is_number_unsigned() ||
                block.at("seeds").get<std::uint64_t>() > kMaxSeeds)
                throw std::invalid_argument("invalid keys, version or seed count");
            seeds = block.at("seeds").get<int>();
        }
        error.clear();
        return true;
    } catch (const std::exception& failure) {
        error = std::string("Corrupt farming inventory: ") + failure.what();
        return false;
    }
}

} // namespace luminumbra::game

namespace Luminumbra::world {

std::uint64_t GameSession::DropFarmingSeed(Vec3 feet, Vec3 forward) {
    auto& farm = GetFarmingController();
    if (!m_worldUsable || !m_items || !m_activeRegionsEnabled || !IsSimulationTickBoundary() ||
        m_continuationOptions.owner_continuation || farm.seeds <= 0)
        return 0;
    const auto* seed = m_items->FindByName("farming-seed");
    if (!seed || seed->payload != 0 || !std::isfinite(forward.y))
        return 0;
    const double length =
        std::hypot(static_cast<double>(forward.x), static_cast<double>(forward.z));
    if (!std::isfinite(length) || length == 0)
        return 0;
    // One metre ahead of the player. The ground store settles it on the terrain.
    const Vec3 at{feet.x + static_cast<float>(forward.x / length),
                  feet.y + 0.25f,
                  feet.z + static_cast<float>(forward.z / length)};
    if (!luminumbra::foliage::FarmingActionsAllowed(m_registry, at))
        return 0;
    const auto id = SpawnGroundObject(seed->type, at, seed->despawn_after, seed->payload);
    if (id != 0)
        --farm.seeds;
    return id;
}

} // namespace Luminumbra::world
