// The session's transfer of character owners into and out of physics. The
// physics module owns the continuation codec; the session owns the body plan,
// rosters and tick boundary that decide when an owner may be adopted.
#include "GameSession.h"

#include "../systems/PhysicsSystem.h"
#include "PlayerAvatar.h"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::world {

bool GameSession::CapturePlayerOwner(World::PhysicsOwnerState& output) const {
    if (const auto& plan = m_continuationOptions.body_plan) {
        body::BodyContinuation record;
        const auto* participant = FindBodyParticipant(plan->player);
        if (!participant || !m_physicsSystem || !m_continuationOptions.owner_continuation ||
            !body::CaptureContinuation(*plan,
                                       m_bodyRoster,
                                       m_bodyCustody,
                                       m_groundObjects,
                                       body::ControllerKind::Player,
                                       0,
                                       BodyContinuationIdentity(),
                                       record) ||
            record.state.tick != GetSimulationTickCount())
            return false;
        record.load = participant->load;
        return Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
            .capture_player_owner(record, output);
    }
    return m_physicsSystem &&
           Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem).capture_player_owner(output);
}

bool GameSession::RestorePlayerOwner(const World::PhysicsOwnerState& state) {
    if (const auto& plan = m_continuationOptions.body_plan) {
        // Coupled owners must go through StageBodyOwners as one transaction.
        if (!m_physicsSystem || !m_continuationOptions.owner_continuation ||
            !plan->avatars.empty() || !m_bodyRoster.empty() || !m_bodyParticipants.empty() ||
            !m_bodyCustody.empty() || m_physicsSystem->has_player_controller() ||
            m_physicsSystem->avatar_character_slot_count() || !IsSimulationTickBoundary())
            return false;
        body::BodyContinuation record;
        body::RestoredBodies scratch;
        std::string error;
        if (!Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
                 .restore_player_owner(state, record) ||
            record.held || // retained objects require the saved allocator and owner group
            !body::RestoreContinuations(*plan,
                                        {&record, 1},
                                        GetSimulationTickCount(),
                                        BodyContinuationIdentity(),
                                        m_groundObjects,
                                        scratch,
                                        error,
                                        true))
            return false;
        m_bodyParticipants.push_back({.key = plan->player, .load = record.load});
        m_bodyRoster = std::move(scratch.roster);
        m_bodyCustody = std::move(scratch.custody);
        return true;
    }
    return m_physicsSystem &&
           Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem).restore_player_owner(state);
}

bool GameSession::CaptureAvatarOwner(const World::PlayerAvatar& avatar,
                                     std::size_t physics_index,
                                     World::PlayerAvatarOwnerState& output) const {
    if (!m_physicsSystem) {
        return false;
    }
    World::PlayerAvatarOwnerState staged;
    staged.avatar = avatar;
    if (const auto& plan = m_continuationOptions.body_plan) {
        body::BodyContinuation record;
        if (!m_continuationOptions.owner_continuation || physics_index != avatar.player_id ||
            !body::CaptureContinuation(*plan,
                                       m_bodyRoster,
                                       m_bodyCustody,
                                       m_groundObjects,
                                       body::ControllerKind::Avatar,
                                       avatar.player_id,
                                       BodyContinuationIdentity(),
                                       record) ||
            record.state.tick != GetSimulationTickCount())
            return false;
        const auto* participant = FindBodyParticipant(record.state.key);
        if (!participant)
            return false;
        record.load = participant->load;
        if (!Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
                 .capture_avatar_owner(record, staged.physics))
            return false;
    } else if (!Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
                    .capture_avatar_owner(physics_index, staged.physics)) {
        return false;
    }
    if (!World::ValidateAvatarOwner(staged)) {
        return false;
    }
    output = staged;
    return true;
}

bool GameSession::RestoreAvatarOwner(const World::PlayerAvatarOwnerState& state,
                                     World::PlayerAvatar& avatar,
                                     std::size_t& physics_index,
                                     std::span<const World::PhysicsOwnerState> remaining_frozen) {
    const auto& plan = m_continuationOptions.body_plan;
    if (!m_physicsSystem ||
        (!plan && (GetSimulationTickCount() != 0 ||
                   state.avatar.player_id != m_physicsSystem->avatar_character_slot_count()))) {
        return false;
    }
    if (plan) {
        // Bind the projection only after atomic group adoption. Never create a legacy slot.
        const auto id = state.avatar.player_id;
        body::BodyContinuation record;
        if (!remaining_frozen.empty() || !m_continuationOptions.owner_continuation ||
            id >= plan->avatars.size() || !World::ValidateAvatarOwner(state) ||
            !Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
                 .restore_avatar_owner(state.physics, record) ||
            record.identity != BodyContinuationIdentity() ||
            record.state.key != plan->avatars[id] || !m_bodyRoster.Find(record.state.key) ||
            record.state.tick != GetSimulationTickCount() || !m_restoredOwnerContinuation ||
            id >= m_restoredOwnerContinuation->avatars.size())
            return false;
        const auto& adopted = m_restoredOwnerContinuation->avatars[id].physics;
        if (adopted.size != state.physics.size || !std::equal(adopted.bytes.begin(),
                                                              adopted.bytes.begin() + adopted.size,
                                                              state.physics.bytes.begin()))
            return false;
        physics_index = id;
        avatar = state.avatar;
        return true;
    }
    if (!World::ValidateAvatarOwner(state) ||
        !Systems::PhysicsSystem::OwnerContinuation(*m_physicsSystem)
             .restore_avatar_owner(state.physics, physics_index, remaining_frozen)) {
        return false;
    }
    avatar = state.avatar;
    return true;
}

} // namespace Luminumbra::world
