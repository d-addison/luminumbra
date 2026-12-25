#include "app/PlaceNotice.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace Luminumbra::Client::App {

std::string PlaceNoticeText(const std::vector<world::DiscoveredPlace>& found) {
    std::string text = "You found ";
    for (std::size_t i = 0; i < found.size(); ++i) {
        std::string kind = found[i].kind;
        std::ranges::replace(kind, '_', ' ');
        if (i > 0)
            text += i + 1 == found.size() ? " and " : ", ";
        const bool vowel =
            !kind.empty() && std::string_view("aeiou").find(kind.front()) != std::string_view::npos;
        text += (vowel ? "an " : "a ") + kind;
    }
    return text + ".";
}

void PlaceNotice::enter(world::DiscoveredPlaces known) {
    m_known = std::move(known);
    m_search.clear();
    m_settle = kSettleSeconds;
}

std::optional<std::string>
PlaceNotice::update(const Systems::SHIELD_WorldSystem& world, const Vec3& feet, double seconds) {
    if (m_settle > 0) {
        m_settle -= std::max(seconds, 0.0);
        return std::nullopt;
    }
    if (!m_search.enter(feet))
        return std::nullopt;
    auto found = world::PlacesReached(world, feet);
    std::erase_if(found, [&](const auto& place) { return !m_known.add(place); });
    if (found.empty())
        return std::nullopt;
    return PlaceNoticeText(found);
}

} // namespace Luminumbra::Client::App
