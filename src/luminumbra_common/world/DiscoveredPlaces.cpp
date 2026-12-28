#include "DiscoveredPlaces.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::world {
namespace {

bool ValidKind(std::string_view kind) {
    return !kind.empty() && kind.size() <= DiscoveredPlaces::kMaxKindBytes &&
           std::ranges::all_of(kind, [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
           });
}

bool ValidCoordinate(std::int32_t value) {
    return value >= -DiscoveredPlaces::kMaxCoordinate && value <= DiscoveredPlaces::kMaxCoordinate;
}

} // namespace

bool DiscoveredPlaces::add(DiscoveredPlace place) {
    if (m_places.size() >= kMaxPlaces || !ValidKind(place.kind) ||
        !ValidCoordinate(place.position.x) || !ValidCoordinate(place.position.y) ||
        !ValidCoordinate(place.position.z))
        return false;
    if (!m_known.emplace(place.position.x, place.position.z, place.kind).second)
        return false;
    m_places.push_back(std::move(place));
    return true;
}

bool DiscoveredPlaces::contains(std::string_view kind, const IVec3& position) const {
    return m_known.contains(Key{position.x, position.z, std::string(kind)});
}

} // namespace Luminumbra::world
