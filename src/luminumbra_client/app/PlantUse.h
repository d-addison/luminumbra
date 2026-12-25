#pragma once

// Tending the plant in front of the player with the use key: a tap harvests a ripe plant and
// waters any other, holding the key feeds it.

#include "luminumbra/core/Types.h"

#include <cstdint>
#include <entt/entity/registry.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client::App {

inline constexpr double kPlantTapSeconds = 0.3; // as at the hearth
inline constexpr double kPlantFeedSeconds = 1.0;

enum class PlantVerb : std::uint8_t {
    Water,
    Feed,
    Harvest
};

// What the plant can use right now. Without any of these there is no offer.
struct PlantOffer {
    bool ripe = false;
    bool water = true;
    bool feed = true;
    bool operator==(const PlantOffer&) const = default;
};

class PlantUse {
public:
    // What is in reach of `aim`, a point on the ground. Wild trees are looked up again only once
    // the aim has moved.
    [[nodiscard]] std::optional<PlantOffer> OfferAt(const entt::registry& registry,
                                                    const Systems::SHIELD_WorldSystem& world,
                                                    const Vec3& aim);

    // One frame at `now`, in seconds that only increase. `use` is whether the use key is down.
    // A key that was already down when the plant came into reach does nothing.
    std::optional<PlantVerb> Update(const PlantOffer& offer, bool use, double now);
    // Nothing is in reach, or something else has the use key.
    void Leave(bool use);

    // 0 to 1 while the use key is held to feed the plant.
    [[nodiscard]] float Progress() const;

private:
    bool m_use = false;
    bool m_pressing = false;
    double m_held = 0.0;
    double m_last = 0.0;

    const Systems::SHIELD_WorldSystem* m_world = nullptr;
    std::uint64_t m_generation = 0;
    glm::vec2 m_clearing{0.0f};
    Vec3 m_aim{0.0f};
    bool m_tree = false;
};

// The plant that a verb at `aim` tends. A wild tree joins the simulation here. Null without one.
[[nodiscard]] entt::entity PlantToTend(entt::registry& registry,
                                       const Systems::SHIELD_WorldSystem& world,
                                       const Vec3& aim,
                                       std::uint64_t tick);

// Inner RML of the prompt.
[[nodiscard]] std::string
PlantPrompt(const PlantOffer& offer, std::string_view use_key, float progress);

// What the use key means when nothing else in front of the player has it: at most one of these.
struct PlantOrFood {
    std::optional<PlantOffer> plant;
    std::optional<std::string> food; // its name
    bool operator==(const PlantOrFood&) const = default;
};
// A plant that can use something comes before the food in the hand.
[[nodiscard]] PlantOrFood
ChoosePlantOrFood(bool busy, std::optional<PlantOffer> plant, std::optional<std::string> food);

} // namespace Luminumbra::Client::App
