// Bodies that come and go in a running session. The world and the tick records decide; the
// session only makes each change complete or absent.
#include "../world/GameSession.h"

#include "../body/BipedMotion.h"
#include "../body/GroundActions.h"
#include "../persistence/SavedJsonAdmission.h"
#include "../systems/PhysicsSystem.h"
#include "../world/CharacterOwner.h"
#include "BipedRoster.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::world {

bool GameSession::AdmitPeerSpawn(const body::BodyRegistry& roster,
                                 const body::BodyOwnerChange::Added& spawn,
                                 body::RestoredBodies& out,
                                 std::string& error) {
    const auto& current = *m_continuationOptions.body_plan;
    auto plan = current;
    plan.player = spawn.key;
    plan.avatars.clear();
    plan.join_epoch = spawn.session_epoch;
    plan.host_checks_scene = false;
    if (!AdmitBodySpawnAt(std::move(plan), spawn.anchor, true, out, error))
        return false;
    if (out.roster.size() != 1 || out.loads.size() != 1 || !out.custody.empty()) {
        error = "Unexpected body spawn.";
        return false;
    }
    // The ground is clear. The other bodies are checked in the group that the next save has.
    auto group = roster;
    if (!group.Add(out.roster.entries().front())) {
        error = "Duplicate body owner.";
        return false;
    }
    return body::CheckBodyScene(current, group, spawn.key, {}, error);
}

bool GameSession::ProbeBodySpawn(const Vec3& anchor, std::string& error) {
    if (!m_continuationOptions.body_plan) {
        error = "Missing body plan.";
        return false;
    }
    if (!PreparePlantCollisions()) {
        error = "Plant collisions unavailable.";
        return false;
    }
    body::BodyOwnerChange::Added spawn;
    spawn.anchor = anchor;
    spawn.key.kind = body::BodyKind::Avatar;
    spawn.key.generation = 1;
    // Any free key does: clearance does not depend on it.
    for (spawn.key.id = 1; m_bodyRoster.Find(spawn.key);)
        ++spawn.key.id;
    body::RestoredBodies scratch;
    return AdmitPeerSpawn(m_bodyRoster, spawn, scratch, error);
}

namespace {
// The avatars of `saved` in their order, on a copy of `plan`.
std::shared_ptr<const body::ContinuationPlan> PlanWithSavedBodies(
    const body::ContinuationPlan& plan, const std::string& saved, std::string& error) {
    const auto refuse = [&error](const char* reason) {
        error = reason;
        return nullptr;
    };
    Persistence::OwnerContinuation owners;
    if (plan.player.valid() || !Persistence::DecodeOwnerContinuation(saved, owners) ||
        owners.player || owners.avatars.size() > body::kViewOwnerBudget)
        return refuse("The saved owner state does not fit a headless session.");
    auto next = std::make_shared<body::ContinuationPlan>(plan);
    next->avatars.clear();
    for (const auto& avatar : owners.avatars) {
        World::ControllerDescriptor descriptor;
        body::BodyContinuation boundary;
        if (!World::DescribeController(avatar.physics, descriptor, &boundary) || !descriptor.biped)
            return refuse("A saved avatar has no body of the common controller.");
        const auto& key = boundary.state.key;
        if (key.kind != body::BodyKind::Avatar || !key.valid() ||
            std::ranges::find(next->avatars, key) != next->avatars.end())
            return refuse("The saved bodies have invalid or repeated keys.");
        next->avatars.push_back(key);
    }
    return next;
}
} // namespace

bool GameSession::BindSavedBodies(const std::string& owner_continuation, std::string& error) {
    if (!m_continuationOptions.body_plan) {
        error = "Missing body plan.";
        return false;
    }
    auto next = PlanWithSavedBodies(*m_continuationOptions.body_plan, owner_continuation, error);
    if (!next)
        return false;
    m_continuationOptions.body_plan = std::move(next);
    return true;
}

bool GameSession::ReadSavedBodyPlan(const std::filesystem::path& save_directory,
                                    const body::ContinuationPlan& plan,
                                    std::shared_ptr<const body::ContinuationPlan>& out,
                                    std::string& error) {
    nlohmann::json metadata;
    bool missing = false;
    if (!Persistence::ReadSavedJson(save_directory / "world_info.json",
                                    Persistence::SavedInputLimits::kMetadataBytes,
                                    metadata,
                                    missing) ||
        missing || !metadata.is_object()) {
        error = "World metadata is not readable.";
        return false;
    }
    const auto owners = metadata.find("owner_continuation");
    if (owners == metadata.end()) {
        // Nobody is in the world yet. The host places its own avatars after the load.
        return true;
    }
    if (!owners->is_string()) {
        error = "Saved-input admission refused: malformed owner continuation.";
        return false;
    }
    auto next = PlanWithSavedBodies(plan, owners->get_ref<const std::string&>(), error);
    if (!next) {
        error = "Saved-input admission refused: " + error;
        return false;
    }
    out = std::move(next);
    return true;
}

bool GameSession::ChangeBodyOwners(
    const body::BodyOwnerChange& change,
    const std::shared_ptr<const luminumbra::game::BipedPolicy>& policy,
    std::map<std::uint64_t, GroundObject>& released,
    std::string& error) {
    const auto current = m_continuationOptions.body_plan;
    const auto refuse = [&error](const char* reason) {
        error = reason;
        return false;
    };
    if (!current || !current->profile || current->player.valid() || !m_physicsSystem ||
        !IsSimulationTickBoundary())
        return refuse("Body owners change only between ticks of a headless body session.");
    if (change.order.size() > body::kViewOwnerBudget)
        return refuse("Too many bodies.");
    if (!PreparePlantCollisions())
        return refuse("Plant collisions unavailable.");

    auto roster = m_bodyRoster;
    auto custody = m_bodyCustody;
    auto participants = m_bodyParticipants;
    std::map<std::uint64_t, GroundObject> departing;
    for (const auto& key : change.removed) {
        std::vector<GroundObject> dropped;
        const auto found = std::ranges::find(participants, key, &BodyParticipant::key);
        if (found == participants.end() || found->entity != entt::null ||
            found->slot != body::kNoHostSlot ||
            !body::RemoveBodyOwner(*current->profile, key, roster, custody, dropped))
            return refuse("A departing body cannot be removed.");
        if (dropped.size() > 1 ||
            (!dropped.empty() && !departing.emplace(key.id, dropped.front()).second)) {
            return refuse("A departing body has conflicting grips.");
        }
        participants.erase(found);
    }
    for (const auto& reset : change.resets) {
        auto* entry = roster.Find(reset.key);
        if (!entry || !body::ResetBodyInput(*entry, *current->profile, reset.session_epoch))
            return refuse("The input epoch of a body does not advance.");
    }
    for (const auto& spawn : change.added) {
        body::RestoredBodies bodies;
        if (!policy || !policy->profile)
            return refuse("Missing biped policy.");
        if (!AdmitPeerSpawn(roster, spawn, bodies, error))
            return false;
        auto& entry = bodies.roster.entries().front();
        body::BipedMemory motion;
        body::GroundMemory ground;
        if (!body::ReadBiped(*policy->profile, entry.ledger.state(), motion) ||
            !body::ReadGround(*policy->profile, entry.ledger.state(), ground))
            return refuse("The body does not fit its biped policy.");
        participants.push_back({.key = spawn.key, .load = bodies.loads.front(), .biped = policy});
        if (!roster.Add(std::move(entry)))
            return refuse("Duplicate body owner.");
    }
    auto sorted = change.order;
    std::ranges::sort(sorted,
                      [](const auto& a, const auto& b) { return body::CompareKeys(a, b) < 0; });
    if (sorted.size() != roster.size() || std::ranges::adjacent_find(sorted) != sorted.end() ||
        !std::ranges::all_of(sorted, [&](const auto& key) { return roster.Find(key) != nullptr; }))
        return refuse("The avatar order does not name every body once.");

    auto next = std::make_shared<body::ContinuationPlan>(*current);
    next->avatars = change.order;
    auto bipeds = m_bipeds || change.added.empty()
                      ? nullptr
                      : std::make_unique<luminumbra::game::BipedRoster>();
    // Publish each grip to the same disposition as its owner's other inventory.
    // Discard proposals only after the roster transaction can no longer refuse.
    for (const auto& key : change.removed) {
        CancelHandRequests(key);
    }
    released = std::move(departing);
    m_continuationOptions.body_plan = std::move(next);
    m_bodyRoster = std::move(roster);
    m_bodyCustody = std::move(custody);
    m_bodyParticipants = std::move(participants);
    // The last avatar can leave during rehosting, before streaming runs again.
    // A stationary, unattended host resumes at its origin on the same stream tick.
    if (change.order.empty() && !change.removed.empty() && !m_ownerMovingAnchor &&
        !m_ownerWaterSmoke) {
        m_ownerAnchor = m_ownerOrigin;
    }
    std::erase_if(m_loggedIsolations, [&](const LoggedIsolation& logged) {
        return std::ranges::find(change.removed, logged.key) != change.removed.end();
    });
    if (bipeds)
        m_bipeds = std::move(bipeds);
    m_bodyViewOwners.clear();
    ValidateBodyCommands(GetSimulationTickCount());
    error.clear();
    return true;
}

} // namespace Luminumbra::world
