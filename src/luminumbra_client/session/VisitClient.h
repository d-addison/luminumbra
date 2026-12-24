#pragma once

// What the client keeps to host and visit worlds. Destroy it after the session view has let go
// of the visited world, and before the UI and the server browser.

#include "GuestBody.h"
#include "PlayTogetherMenu.h"
#include "VisitScreen.h"

#include "app/PlayerStandIns.h"
#include "luminumbra_server/SessionScratch.h"

#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace Luminumbra::Client {

struct VisitClient {
    VisitClient(PlayTogetherConfig config,
                Net::ServerBrowser& browser,
                RmlUiManager& ui,
                Net::DiscoveryIdentity discovery)
        : play(std::move(config))
        , menu(play, browser, ui, std::move(discovery)) {}

    // A line for the player while the host is silent, repeated because messages fade, and one
    // when it is back. Empty when there is nothing new to say.
    [[nodiscard]] std::string LinkMessage(std::chrono::steady_clock::time_point now) {
        const bool lost = play.stage() == PlayStage::Reconnecting;
        if (!lost)
            return std::exchange(link_lost, false) ? "Connected again" : std::string{};
        if (link_lost && now < say_again)
            return {};
        link_lost = true;
        say_again = now + std::chrono::seconds(5);
        return play.Activity();
    }

    PlayTogether play;
    PlayTogetherMenu menu;
    VisitScreen screen = VisitScreen::None;
    // The local player view reads it, so it ends after that view.
    std::unique_ptr<GuestBody> body;
    // Holds the figure for the other players.
    Server::SessionScratch figures;
    App::PlayerStandIns others;
    bool link_lost = false;
    std::chrono::steady_clock::time_point say_again{};
};

} // namespace Luminumbra::Client
