#pragma once

// What the graphical client keeps to host and visit worlds: the controller, its page, and what
// draws the players of a visited world. Destroy it after the local player view, and before the
// UI and the server browser.

#include "VisitScreen.h"

#include "app/PlayerStandIns.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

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
}
} // namespace Luminumbra

namespace Luminumbra::Client {

struct VisitClientConfig {
    std::string root_path; // with a trailing separator
    std::string packages_path;
    // Holds hosted worlds and the credentials of this player.
    std::filesystem::path directory;
    // Called just before the visited world goes away. Let go of everything that reads it.
    std::function<void()> before_release;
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
    bool m_link_lost = false;
    std::chrono::steady_clock::time_point m_say_again{};
};

} // namespace Luminumbra::Client
