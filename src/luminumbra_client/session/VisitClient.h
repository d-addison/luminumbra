#pragma once

// What the graphical client keeps to host and visit worlds: the controller, its page, and what
// draws the players of a visited world. Destroy it after the local player view, and before the
// UI and the server browser.

#include "VisitScreen.h"

#include "app/PlayerStandIns.h"
#include "luminumbra_common/world/SessionAction.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra {
namespace Client {
class RmlUiManager;
namespace App {
class RemoteBody;
}
} // namespace Client
namespace Net {
class ServerBrowser;
struct DiscoveryIdentity;
} // namespace Net
namespace world {
class GameSession;
enum class HearthAction : std::uint8_t;
class LooseProps;
} // namespace world
} // namespace Luminumbra

namespace Luminumbra::Client {

struct VisitClientConfig {
    std::string root_path; // with a trailing separator
    std::string packages_path;
    // Holds hosted worlds and the key of this player.
    std::filesystem::path directory;
    // The save root of the player's single-player worlds. They are only read.
    std::filesystem::path own_directory;
    // Called just before the visited world goes away. Let go of everything that reads it.
    std::function<void()> before_release;
    // The race this player begins as, a startable id of races.json; see PlayTogether.
    std::string character;
};

class VisitClient {
public:
    // False unless the environment switches hosting and joining on.
    [[nodiscard]] static bool SwitchedOn();
    // The page that hosts and joins, and says why a visit ended.
    [[nodiscard]] static const char* Page();

    VisitClient(VisitClientConfig config,
                Net::ServerBrowser& browser,
                RmlUiManager& ui,
                Net::DiscoveryIdentity discovery);
    ~VisitClient();
    VisitClient(const VisitClient&) = delete;
    VisitClient& operator=(const VisitClient&) = delete;

    // Call Poll, carry out the screen that it returns, then call Finish. Once per frame.
    [[nodiscard]] VisitScreen Poll(bool menu_is_free);
    // Drops a world that is over and no longer shown, and draws the page.
    void Finish();

    // Gives up the player's place.
    void Leave();
    // Stops, but keeps the player's place in somebody else's world.
    void Cancel();
    // Cancel, and wait until a hosted world is saved. Let go of the visited world first.
    void Shutdown();

    // Null until the host's world has arrived.
    [[nodiscard]] world::GameSession* world() const;
    // The player's body in world(), from TakeBody until DropBody or the next TakeBody.
    App::RemoteBody& TakeBody();
    void DropBody();
    [[nodiscard]] App::RemoteBody* body() const;
    // The race that the host gave a player of the visited world, the same for every guest. Empty
    // for an unknown player and until the world has arrived.
    [[nodiscard]] std::string Character(std::uint64_t player) const;

    // Asks the host to change the world in front of the eye. `species` is for planting. False
    // when there is nothing to ask for or enough requests wait.
    // Asks the host to tend a fire of the visited world.
    // `place`: for Give, the place of the fire to put food on, or 0 to let the rules choose.
    bool TendFire(std::uint32_t fire,
                  const Vec3& at,
                  world::HearthAction action,
                  std::uint8_t place = 0);
    // Something at a known place, such as a container. `subject` says which and what of it.
    bool AskAt(world::SessionActionKind kind, const Vec3& at, std::uint32_t subject);
    bool Act(world::SessionActionKind kind,
             const Vec3& eye,
             const Vec3& front,
             std::string_view species = {});
    // What death costs this player from now on, a world::DeathCost.
    bool ChooseDeathCost(std::uint32_t cost, const Vec3& eye);
    // Whether this player looks through a free camera, so that hunters ignore the body.
    bool Watch(bool watching, const Vec3& eye);
    // The same for a place that the caller picked: a loose prop, or where one goes.
    bool ActAt(world::SessionActionKind kind, const Vec3& aim);
    // The loose props of the visited world and the id of the player's body there. Null and
    // zero until the world has arrived.
    [[nodiscard]] world::LooseProps* props() const;
    [[nodiscard]] std::uint64_t body_id() const;
    struct Answer {
        world::SessionActionKind kind{};
        world::SessionActionResult result{};
        Vec3 at{0.0f};
        std::string text;  // for the player, or empty
        bool prop = false; // a loose prop, which reports its own sounds
    };
    [[nodiscard]] std::optional<Answer> TakeAnswer();
    // What the other players did, once. Their figures move an arm.
    [[nodiscard]] std::vector<world::SessionDeed> TakeDeeds();
    // Where the hands of the player who did it are. Nothing without that player's body.
    [[nodiscard]] std::optional<Vec3> HandsAt(const world::SessionDeed& deed) const;
    // What the player carries. Null before its first action.
    [[nodiscard]] const world::SessionHands* hands() const;

    [[nodiscard]] std::string Activity() const;
    [[nodiscard]] std::optional<float> progress() const;
    // A line for the player while the host is silent, repeated because messages fade, and one
    // when it is back. Empty when there is nothing new to say.
    [[nodiscard]] std::string LinkMessage(std::chrono::steady_clock::time_point now);

    VisitScreen screen = VisitScreen::None;
    App::PlayerStandIns others;

private:
    struct State;
    std::unique_ptr<State> m_state;
    std::deque<Vec3> m_prop_aims; // of ActAt, until their answers arrive
    bool m_link_lost = false;
    std::chrono::steady_clock::time_point m_say_again{};
};

} // namespace Luminumbra::Client
