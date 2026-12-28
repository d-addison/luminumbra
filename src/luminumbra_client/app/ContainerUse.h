#pragma once

// A chest in front of the player: its prompt, the screen that shows it beside the player's pack,
// and what the player asks the simulation for there. The pack opens alone, too. Nothing changes
// here. Every request goes through `send` or `pack`, and the screen shows the state of the
// world, so it is right for two players at one chest.

#include "luminumbra_client/ui/ContainerPage.h"
#include "luminumbra_common/core/CommandRegistry.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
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
    std::function<void(const world::PackRequest&)> pack;
    // Seconds between two requests. A host refuses hands that are still busy.
    double pause = 0.0;
};

// Pack commands of the local player's own world run on the next tick, so the sound of one
// follows its result and not the asking: a refused move stays silent.
class PackSounds {
public:
    void Expect(std::string command, world::SessionActionKind kind);
    // Tells `heard` the kind of every waiting command that worked in `results`, the frame's
    // batch (CommandResultFeed). It never takes results from the session itself.
    void Settle(std::span<const Commands::HistoryEntry> results,
                const std::function<void(world::SessionActionKind)>& heard);
    void Clear() {
        m_waiting.clear();
    }
    [[nodiscard]] std::size_t waiting() const {
        return m_waiting.size();
    }

private:
    // The oldest are forgotten: a command the session never answers must not pile up.
    static constexpr std::size_t kMaxWaiting = 32;
    std::deque<std::pair<std::string, world::SessionActionKind>> m_waiting;
};

// The local player's: straight into a world of their own, or asked of the host of a visited one.
// A refusal in their own world is shown by `ui`; a host's arrives as a visit answer. `sounds`
// is told what the player asks of the pack in their own world.
[[nodiscard]] ContainerHands LocalContainerHands(world::GameSession& session,
                                                 VisitClient* visit,
                                                 RmlUiManager* ui,
                                                 PackSounds* sounds = nullptr);

// The container in reach that the player faces, or null.
[[nodiscard]] const world::PlacedContainer*
ContainerInSight(const ContainerHands& hands, const glm::dvec3& eye, const glm::dvec3& front);
[[nodiscard]] std::string ContainerPrompt(const world::PlacedContainer& container,
                                          const world::WorldContainers& all,
                                          std::string_view key);
// What the page shows: container `id` and the pack, or for ContainerScreen::kPackOnly the pack
// alone. Nothing when the container is gone or the body cannot reach it any more.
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
    // In place of a container: the player's pack without one.
    static constexpr std::uint32_t kPackOnly = UINT32_MAX;

    // The buttons of the page. Call once, before it can load.
    void Bind(RmlUiManager& ui);

    // Asks for the lid. The page is then shown until Update returns false.
    void Open(const ContainerHands& hands, std::uint32_t id, double now);
    // False when this world has no packs.
    [[nodiscard]] bool OpenPack(const ContainerHands& hands);
    // Carries out what was clicked and redraws the page, if there is one. False when the page has
    // to go: closed by the player, out of reach, or shut by somebody else.
    [[nodiscard]] bool Update(const ContainerHands& hands, RmlUiManager* ui, double now);
    // The page went away. Shuts the lid, if there is still something to shut.
    void Leave(const ContainerHands& hands);
    // The held item into the container in reach, whose lid opens first when it is shut.
    void PutAway(const ContainerHands& hands, double now);
    // Something is held and a container is in reach.
    [[nodiscard]] static bool CanPutAway(const ContainerHands& hands);
    // Every frame of play without the page: finishes PutAway.
    void Continue(const ContainerHands& hands, double now);
    [[nodiscard]] std::uint32_t shown() const {
        return m_id;
    }
    // What the player saw last.
    [[nodiscard]] const UI::ContainerView& view() const {
        return m_view;
    }

    // From the page. Each means the item that the player sees there, so it never moves what
    // lies there by the time the world hears of it.
    void Move(UI::ItemSpot from); // to where a click brings it
    void Move(UI::ItemSpot from, UI::ItemSpot to);
    void Hold(UI::ItemSpot from);
    void Eat(UI::ItemSpot from);
    void TakeAll();
    void Close();

private:
    static constexpr std::size_t kSpots =
        UI::ContainerView::kMaxRows + UI::ContainerView::kPackPlaces + 1;
    using Wanted = std::variant<world::ContainerRequest, world::PackRequest>;

    [[nodiscard]] bool Chest() const {
        return m_id != 0 && m_id != kPackOnly;
    }
    void Ask(Wanted wanted);
    void LightArrivals(UI::ContainerView& view, double now);
    void Draw(RmlUiManager& ui, const UI::ContainerView& view);

    std::deque<Wanted> m_clicks;
    bool m_close = false;
    double m_next_request = 0.0;
    UI::ContainerView m_view;
    std::array<double, kSpots> m_lit_until{};
    std::uint32_t m_id = 0;
    bool m_seen_open = false;
    double m_since = 0.0;
    std::uint32_t m_put_away = 0; // the container whose lid it waits for
    double m_put_away_since = 0.0;
};

} // namespace Luminumbra::Client::App
