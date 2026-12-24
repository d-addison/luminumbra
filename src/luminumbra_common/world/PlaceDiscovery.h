#pragma once

// Finds the generated structures a player is standing at. The answer depends only on the world
// seed, its data and the position, so every copy of a world agrees.

#include "DiscoveredPlaces.h"

#include <array>
#include <optional>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::world {

// How close counts: this far beyond the widest extent of the structure's templates.
inline constexpr float kPlaceReachMargin = 8.0f;
// Height band around the ground at the site. A cave far below or a flight above does not count.
inline constexpr float kPlaceReachBelow = 6.0f;
inline constexpr float kPlaceReachAbove = 24.0f;

// Structures that really stand in [min, max) metres, with tick zero. Pure and thread-safe
// like the other world reads, so every peer of a world gets the same places.
[[nodiscard]] std::vector<DiscoveredPlace>
PlacesInArea(const Systems::SHIELD_WorldSystem& world, int min_x, int min_z, int max_x, int max_z);

// Structures that really stand within reach of `feet`, with tick zero.
[[nodiscard]] std::vector<DiscoveredPlace> PlacesReached(const Systems::SHIELD_WorldSystem& world,
                                                         const Vec3& feet);

// Skips the search while a player stays in the same small square. Holds no results, so it only
// changes the cost.
class PlaceSearchGate {
public:
    static constexpr float kSquareMetres = 2.0f;
    // True when `feet` is in a square that this gate has not just seen.
    [[nodiscard]] bool enter(const Vec3& feet);
    void clear() {
        m_recent.fill(std::nullopt);
    }

private:
    // More slots than players in a session, so they rarely displace each other.
    std::array<std::optional<IVec3>, 64> m_recent{};
};

} // namespace Luminumbra::world
