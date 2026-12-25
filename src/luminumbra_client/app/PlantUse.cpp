#include "PlantUse.h"

#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WildTrees.h"

#include <algorithm>
#include <cmath>
#include <glm/geometric.hpp>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
constexpr float kLookAgainMetres = 0.25f;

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
} // namespace

std::optional<PlantOffer> PlantUse::OfferAt(const entt::registry& registry,
                                            const Systems::SHIELD_WorldSystem& world,
                                            const Vec3& aim) {
    namespace Farm = luminumbra::foliage;
    constexpr auto kMature = static_cast<std::uint8_t>(Components::PlantStage::Mature);
    const auto plant =
        Farm::FarmingController::NearestPlant(registry, aim, Farm::kPlantReachMetres);
    if (plant != entt::null) {
        const auto* growth = registry.try_get<const Components::PlantGrowthComponent>(plant);
        const bool dead = Farm::PlantStandsDead(registry, plant);
        return PlantOffer{.ripe = growth && growth->stage >= kMature && !dead};
    }
    const auto generation = static_cast<std::uint64_t>(world.water_seed_terrain_generation());
    const bool moved_on = m_world != &world || m_generation != generation;
    if (moved_on) {
        m_world = &world;
        m_generation = generation;
        m_clearing = Farm::WildTreeClearing(world);
    }
    if (moved_on || !(glm::distance(m_aim, aim) <= kLookAgainMetres)) {
        m_aim = aim;
        m_tree = Farm::WildTreeInReach(world, m_clearing, aim);
    }
    // A wild tree is grown when it is first used.
    return m_tree ? std::optional(PlantOffer{.ripe = true}) : std::nullopt;
}

std::optional<PlantVerb> PlantUse::Update(const PlantOffer& offer, bool use, double now) {
    constexpr double kLongestFrame = 0.1;
    const double seconds = std::clamp(now - std::exchange(m_last, now), 0.0, kLongestFrame);
    if (use && !std::exchange(m_use, use)) {
        m_pressing = true;
        m_held = 0.0;
        return std::nullopt;
    }
    m_use = use;
    if (!m_pressing)
        return std::nullopt;
    if (!use) {
        m_pressing = false;
        if (m_held >= kPlantTapSeconds)
            return std::nullopt; // let go before the feed was done
        return offer.ripe ? PlantVerb::Harvest : PlantVerb::Water;
    }
    m_held += seconds;
    if (m_held < kPlantFeedSeconds)
        return std::nullopt;
    m_pressing = false; // until the key is pressed again
    return PlantVerb::Feed;
}

void PlantUse::Leave(bool use) {
    m_pressing = false;
    m_use = use;
}

float PlantUse::Progress() const {
    if (!m_pressing || m_held < kPlantTapSeconds)
        return 0.0f;
    return static_cast<float>((std::min)(1.0, m_held / kPlantFeedSeconds));
}

entt::entity PlantToTend(entt::registry& registry,
                         const Systems::SHIELD_WorldSystem& world,
                         const Vec3& aim,
                         std::uint64_t tick) {
    return luminumbra::foliage::TendedPlantAt(registry, world, aim, tick);
}

std::string PlantPrompt(const PlantOffer& offer, std::string_view use_key, float progress) {
    const std::string key = "<strong>" + Escaped(use_key) + "</strong> ";
    if (progress > 0.0f)
        return "<div>" + key + "Feeding " +
               std::to_string(static_cast<int>(std::lround(progress * 100.0f))) + "%</div>";
    return "<div>" + key + (offer.ripe ? "Harvest" : "Water") + "</div><div>Hold " + key +
           "Feed</div>";
}

} // namespace Luminumbra::Client::App
