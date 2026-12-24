#pragma once

#include "../core/GameState.h"
#include "PlatformServices.h"

#include <optional>
#include <utility>

namespace Luminumbra::Client::Platform {

inline std::optional<Presence> PresenceFor(GameState state) {
    switch (state) {
        case GameState::MAIN_MENU:
        case GameState::SETTINGS:
        case GameState::WORLD_GEN_VIEWER:
            return Presence::InMenus;
        case GameState::WORLD_LOADING:
            return Presence::LoadingWorld;
        case GameState::IN_GAME:
            return Presence::InWorld;
        case GameState::SPLASH:
        case GameState::EXITING:
            break;
    }
    return std::nullopt;
}

// Drives the platform from the client's main loop.
class PlatformSession {
public:
    explicit PlatformSession(std::unique_ptr<PlatformServices> services)
        : m_services(std::move(services)) {}

    void update(GameState state) {
        m_services->poll();
        const auto presence = PresenceFor(state);
        if (!m_services->available()) {
            // Send the presence again when the platform comes back.
            m_sent.reset();
            return;
        }
        // A refused update is tried again next frame.
        if (presence && presence != m_sent && m_services->set_presence(*presence))
            m_sent = presence;
    }

    PlatformServices& services() {
        return *m_services;
    }

private:
    std::unique_ptr<PlatformServices> m_services;
    std::optional<Presence> m_sent;
};

} // namespace Luminumbra::Client::Platform
