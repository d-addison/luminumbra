#pragma once

#include "../core/GameState.h"
#include "PlatformServices.h"
#include "luminumbra_common/game/Objectives.h"

#include <optional>
#include <set>
#include <string>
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

// Platform-side id of one of the game's photo objectives. The number is Objective::id.
inline std::string ObjectiveAchievementId(int objective_id) {
    return "photo_objective_" + std::to_string(objective_id);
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

    // Unlocks an achievement for each completed objective, once. No stats are sent: the
    // game keeps no saved totals, so a new session would lower the stored value.
    void report_objectives(const luminumbra::game::ObjectiveSet& objectives,
                           const luminumbra::game::PhotoCodex& codex) {
        if (!m_services->available())
            return;
        for (const auto& objective : objectives.all()) {
            if (m_unlocked.contains(objective.id) ||
                !luminumbra::game::EvaluateObjective(objective, codex).complete)
                continue;
            if (m_services->unlock_achievement(ObjectiveAchievementId(objective.id))) {
                m_unlocked.insert(objective.id);
                m_store_pending = true;
            }
        }
        if (m_store_pending && m_services->store_stats())
            m_store_pending = false;
    }

    PlatformServices& services() {
        return *m_services;
    }

private:
    std::unique_ptr<PlatformServices> m_services;
    std::optional<Presence> m_sent;
    std::set<int> m_unlocked;
    bool m_store_pending = false;
};

} // namespace Luminumbra::Client::Platform
