#pragma once

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include <entt/entt.hpp>

#include <cstddef>

namespace Luminumbra::Client {
struct CreatureBodyAttachmentCursor {
    // Next slot in the creature storage's deterministic packed order. Keep no
    // entity handle or iterator: deletion may swap a new entity into this slot.
    std::size_t next = 0;
};

// Simulation-identity sessions let the tick own capsule creation: this only
// requests capsules, in publication order, from the same bounded cursor walk.
// A creature is requested at most once, and unpublished (zero) identities wait.
inline void RequestSimulationCreatureBodies(entt::registry& reg,
                                            CreatureBodyAttachmentCursor& cursor,
                                            int maxPerFrame,
                                            int maxAttemptsPerFrame) {
    using Session = world::GameSession;
    auto& candidates = reg.ctx().get<Session::SimulationSpawns>().AvatarScratch();
    candidates.clear();
    const auto& creatures = reg.storage<Components::CreatureComponent>();
    const auto count = creatures.size();
    if (cursor.next >= count) {
        cursor.next = 0;
    }
    for (std::size_t visited = 0;
         visited < count && visited < static_cast<std::size_t>(maxAttemptsPerFrame) &&
         candidates.size() < static_cast<std::size_t>(maxPerFrame);
         ++visited) {
        const auto entity = creatures.data()[cursor.next];
        ++cursor.next;
        if (cursor.next == count) {
            cursor.next = 0;
        }
        const auto* identity = reg.try_get<Components::SimulationIdentityComponent>(entity);
        if (!identity || identity->id == 0 || !reg.all_of<Components::TransformComponent>(entity) ||
            reg.any_of<Components::CreaturePhysicsComponent, Session::PendingCreatureAvatar>(
                entity)) {
            continue;
        }
        candidates.push_back(entity);
    }
    Session::OrderSimulationAvatars(reg, candidates);
    for (const auto entity : candidates) {
        reg.emplace<Session::PendingCreatureAvatar>(entity);
    }
}

// Client-only newborn attachment. Each call creates at most four bodies and
// attempts at most sixteen admissions by default. The attempt budget also caps
// visited slots, including attached creatures and creatures without transforms.
inline void AttachMissingCreatureBodies(Systems::PhysicsSystem* phys,
                                        entt::registry& reg,
                                        CreatureBodyAttachmentCursor& cursor,
                                        int maxPerFrame = 4,
                                        int maxAttemptsPerFrame = 16) {
    if (!phys || maxPerFrame <= 0 || maxAttemptsPerFrame <= 0) {
        return;
    }
    if (world::GameSession::UsesSimulationSpawns(reg)) {
        RequestSimulationCreatureBodies(reg, cursor, maxPerFrame, maxAttemptsPerFrame);
        return;
    }
    const auto& creatures = reg.storage<Components::CreatureComponent>();
    const auto count = creatures.size();
    // Shrinking or clearing the storage can remove the next slot. Start a new
    // pass in that case; a reused entity is simply the current occupant.
    if (cursor.next >= count) {
        cursor.next = 0;
    }
    int made = 0;
    int attempted = 0;
    for (std::size_t visited = 0;
         visited < count && visited < static_cast<std::size_t>(maxAttemptsPerFrame);
         ++visited) {
        if (made >= maxPerFrame || attempted >= maxAttemptsPerFrame) {
            break;
        }
        const auto entity = creatures.data()[cursor.next];
        ++cursor.next;
        if (cursor.next == count) {
            cursor.next = 0;
        }
        if (reg.all_of<Components::CreaturePhysicsComponent>(entity) ||
            !reg.all_of<Components::TransformComponent>(entity)) {
            continue;
        }
        const auto& transform = reg.get<Components::TransformComponent>(entity);
        ++attempted;
        const std::size_t idx = phys->create_avatar_character(transform.position);
        if (idx == Systems::PhysicsSystem::kInvalidAvatar) {
            continue; // A later candidate may fit; retry this one after wrapping.
        }
        reg.emplace<Components::CreaturePhysicsComponent>(entity, idx);
        ++made;
    }
}
} // namespace Luminumbra::Client
