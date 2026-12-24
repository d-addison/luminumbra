#pragma once

// The session whose world the client shows: its own, or the one of a hosted world that the
// player visits. Its own session stays alive during a visit and is shown again after it.

#include "luminumbra_common/world/GameSession.h"

#include <memory>
#include <utility>

#include <entt/entity/registry.hpp>

namespace Luminumbra::Client {

class ActiveSession {
public:
    ActiveSession& operator=(std::unique_ptr<world::GameSession> own) {
        EndVisit();
        m_own = std::move(own);
        return *this;
    }
    // Shows a visited world. The visit owns it and must call EndVisit before it goes away.
    void Visit(world::GameSession& visited) {
        m_scene = std::make_unique<entt::registry>();
        m_visited = &visited;
    }
    void EndVisit() {
        m_visited = nullptr;
        m_scene.reset();
    }
    // Another process decides what happens in the shown world: the client only draws it and
    // sends input. Changing it here would part it from the host's copy.
    [[nodiscard]] bool visiting() const {
        return m_visited != nullptr;
    }
    // The client's own session, whichever world is shown.
    [[nodiscard]] world::GameSession* own() const {
        return m_own.get();
    }

    // Where client decoration lives and what the renderer draws. A visited world gets its own
    // registry for this: extra entities in the world's one would shift the ids that later
    // simulated entities get, and those ids must match the host's. The session must exist.
    [[nodiscard]] entt::registry& scene() const {
        return m_scene ? *m_scene : get()->GetRegistry();
    }

    [[nodiscard]] world::GameSession* get() const {
        return m_visited ? m_visited : m_own.get();
    }
    world::GameSession* operator->() const {
        return get();
    }
    world::GameSession& operator*() const {
        return *get();
    }
    explicit operator bool() const {
        return get() != nullptr;
    }
    void reset() {
        EndVisit();
        m_own.reset();
    }

private:
    std::unique_ptr<world::GameSession> m_own;
    world::GameSession* m_visited = nullptr;
    std::unique_ptr<entt::registry> m_scene; // only during a visit
};

} // namespace Luminumbra::Client
