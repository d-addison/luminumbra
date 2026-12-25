#pragma once

// A chest in front of the player: its prompt, the screen that shows what is in it, and what
// its buttons ask the simulation for. Nothing changes here. Every request goes through `send`
// and the screen shows the state of the world, so it is right for two players at one chest.

#include "luminumbra_client/ui/ContainerPage.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::Audio {
struct WorldSound;
}
namespace Luminumbra::world {
class GameSession;
}
namespace luminumbra::game {
class ItemCatalogue;
}
namespace Luminumbra::Client {
class RmlUiManager;
class VisitClient;
} // namespace Luminumbra::Client

namespace Luminumbra::Client::App {

// "farming-seed" -> "Farming seed".
[[nodiscard]] std::string ItemLabel(std::string_view container_id);
// "ruin_chest" -> "Chest".
[[nodiscard]] std::string ContainerLabel(std::string_view definition);

struct ContainerHands {
    const world::GameSession& session;
    std::uint64_t body = 0; // the player's own; 0 without one
    std::function<void(const world::ContainerRequest&)> send;
};

// The local player's: straight into a world of their own, or asked of the host of a visited one.
// A refusal in their own world is shown by `ui`; a host's arrives as a visit answer.
[[nodiscard]] ContainerHands
LocalContainerHands(world::GameSession& session, VisitClient* visit, RmlUiManager* ui);

// The container in reach that the player faces, or null.
[[nodiscard]] const world::PlacedContainer*
ContainerInSight(const ContainerHands& hands, const glm::dvec3& eye, const glm::dvec3& front);
[[nodiscard]] std::string ContainerPrompt(const world::PlacedContainer& container,
                                          const world::WorldContainers& all,
                                          std::string_view key);
// Nothing when the container is gone or the body cannot reach it any more.
[[nodiscard]] std::optional<UI::ContainerView> DescribeContainer(const ContainerHands& hands,
                                                                 std::uint32_t id);
// What everybody near hears. Taking into the hand has the sound of the hand.
[[nodiscard]] std::vector<Audio::WorldSound>
ContainerSounds(std::span<const Containers::ContainerEvent> events,
                const world::WorldContainers& all,
                const luminumbra::game::ItemCatalogue* items);

class ContainerScreen {
public:
    static constexpr const char* kPage = "container.rml";

    // The buttons of the page. Call once, before it can load.
    void Bind(RmlUiManager& ui);

    // Asks for the lid. The page is then shown until Update returns false.
    void Open(const ContainerHands& hands, std::uint32_t id, double now);
    // Carries out what was clicked and redraws the page, if there is one. False when the page has
    // to go: closed by the player, out of reach, or shut by somebody else.
    [[nodiscard]] bool Update(const ContainerHands& hands, RmlUiManager* ui, double now);
    // The page went away. Shuts the lid, if there is still something to shut.
    void Leave(const ContainerHands& hands);
    // The held item into the container in reach, whose lid opens first when it is shut.
    void PutAway(const ContainerHands& hands, double now);
    // Every frame of play without the page: finishes PutAway.
    void Continue(const ContainerHands& hands, double now);
    [[nodiscard]] std::uint32_t shown() const {
        return m_id;
    }
    // From the page's buttons.
    void Click(world::ContainerAct act, std::uint32_t slot = 0);

private:
    struct Wanted {
        world::ContainerAct act{};
        std::uint32_t slot = 0;
        std::uint32_t item = 0;
    };
    std::vector<Wanted> m_clicks;
    UI::ContainerView m_view;
    std::uint32_t m_id = 0;
    bool m_seen_open = false;
    double m_since = 0.0;
    std::uint32_t m_put_away = 0; // the container whose lid it waits for
    double m_put_away_since = 0.0;
};

} // namespace Luminumbra::Client::App
