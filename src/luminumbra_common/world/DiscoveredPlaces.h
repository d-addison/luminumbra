#pragma once

// Places that players of this world have come near, in the order they were first reached.
//
// One list for the whole world, shared by everyone who plays in it. It is observational: it is
// saved with the world, but adds nothing to world hashes and no simulation system reads it.
// A journal can read places() directly.

#include "luminumbra/core/Types.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace Luminumbra::world {

struct DiscoveredPlace {
    std::string kind;       // structure type, such as the directory name of its templates
    IVec3 position{0};      // the site origin, on the ground
    std::uint64_t tick = 0; // simulation tick of the first visit
    bool operator==(const DiscoveredPlace&) const = default;
};

class DiscoveredPlaces {
public:
    static constexpr std::size_t kMaxPlaces = 16'384;
    static constexpr std::size_t kMaxKindBytes = 64;
    static constexpr std::int32_t kMaxCoordinate = 1'000'000'000;

    // True when the place is new. A place is one kind at one x and z. Refuses an invalid kind
    // or coordinate, and anything beyond kMaxPlaces.
    bool add(DiscoveredPlace place);
    [[nodiscard]] bool contains(std::string_view kind, const IVec3& position) const;
    [[nodiscard]] const std::vector<DiscoveredPlace>& places() const noexcept {
        return m_places;
    }
    [[nodiscard]] bool empty() const noexcept {
        return m_places.empty();
    }
    void clear() {
        m_places.clear();
        m_known.clear();
    }

private:
    using Key = std::tuple<std::int32_t, std::int32_t, std::string>;
    std::vector<DiscoveredPlace> m_places;
    std::set<Key> m_known;
};

} // namespace Luminumbra::world
