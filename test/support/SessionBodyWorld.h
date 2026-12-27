#pragma once

// Test-support code only: a headless world whose players have bodies, as in a joinable session.

#include "GameSessionTestWorld.h"
#include "UniqueTempPath.h"

#include "luminumbra_common/ai/BodyWish.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/game/SessionWorld.h"
#include "luminumbra_common/world/CharacterOwner.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestSupport {

inline std::shared_ptr<const luminumbra::game::BipedPolicy> SessionPolicy() {
    static const auto policy = [] {
        std::string error;
        auto compiled = luminumbra::game::CompileBalancedBiped(error);
        if (!compiled)
            throw std::runtime_error("Biped policy: " + error);
        return compiled;
    }();
    return policy;
}

inline std::shared_ptr<luminumbra::body::ContinuationPlan> SessionBodyPlan() {
    const auto policy = SessionPolicy();
    auto plan = std::make_shared<luminumbra::body::ContinuationPlan>();
    plan->profile = policy->profile;
    plan->standing = policy->stances.sets[0];
    plan->motion = policy->motion;
    plan->policy_epoch = 1;
    plan->item_digest = luminumbra::body::Sha256Hex("none");
    plan->module_digest = luminumbra::body::Sha256Hex(luminumbra::body::kBipedMovementPolicy);
    plan->host_checks_scene = true;
    return plan;
}

// "test.drop" drops an object at the first avatar.
inline world::SessionModule DropModule(GameSession& session) {
    Commands::Definition drop;
    drop.name = "test.drop";
    drop.description = "Drop an object";
    drop.authority = Commands::Authority::Authoritative;
    drop.state = &session;
    drop.execute = [](void* state, const Commands::Invocation&) {
        auto& game = *static_cast<GameSession*>(state);
        const auto& bodies = game.BodyRoster().entries();
        const bool done =
            !bodies.empty() &&
            game.SpawnGroundObject(
                7, World::ProjectBodyAvatar(0, bodies.front().ledger.state()).position, 0, 0) != 0;
        return Commands::Result{done ? Commands::Status::Ok : Commands::Status::Failed, {}};
    };
    world::SessionModule module;
    module.commands.push_back(std::move(drop));
    return module;
}

// Nobody is in it. It has the modules of a played world, unless `before_open` registers others.
// Outlived by `players`, `jobs` and `root`.
inline std::unique_ptr<GameSession>
SessionBodyWorld(const std::string& root,
                 JobSystem& jobs,
                 world::SessionPlayers& players,
                 std::vector<luminumbra::foliage::SpeciesTemplate> species = {},
                 const std::function<void(GameSession&)>& before_open = {},
                 bool persistent = false) {
    auto game = std::make_unique<GameSession>(world::OwnerContinuationOptions{
        .owner_continuation = true, .body_plan = SessionBodyPlan()});
    game->SetRootPath(root);
    game->SetJobSystem(&jobs);
    game->SetActiveRegionsEnabled(true);
    game->SetAetherStateEnabled(true);
    if (std::string error; before_open)
        before_open(*game);
    else if (!game->RegisterPlayModules(error))
        throw std::runtime_error(error);
    const bool created = persistent ? game->CreateWorld("Session", "1337", "default")
                                    : game->CreateTransientWorld("Session", "1337", "default");
    if (!created) {
        throw std::runtime_error("World creation failed: " + game->GetWorldOpenError());
    }
    if (!players.Register(*game, SessionPolicy(), world::MakeSessionSeeds(species)) ||
        game->RegisterModule("test", DropModule(*game)) != world::SessionModuleResult::Ok)
        throw std::runtime_error("Registration failed");
    return game;
}

// The standing eye on the ground at x, z.
inline Vec3 StandingEye(GameSession& session, float x, float z) {
    return {x, session.GetWorldSystem()->GetTerrainHeightAt(x, z) + 1.8f * 0.95f + 0.05f, z};
}

inline Net::SessionEvent Arrival(std::uint64_t player, const Vec3& eye) {
    return {Net::SessionEventKind::Activate,
            player,
            1,
            World::EncodeSessionSpawn({.body = World::SessionBodyKey(player), .anchor = eye})};
}

// The input of a player that walks and sits next to its own world.
inline std::vector<std::uint8_t>
WalkBytes(GameSession& session, const luminumbra::body::BodyKey& key, float x, float z) {
    const auto* body = session.BodyRoster().Find(key);
    luminumbra::body::BodyIntentV1 command;
    if (!body || luminumbra::ai::SealLocalInput(*session.BodyPlan()->profile,
                                                body->ledger.state(),
                                                world::SessionWalkInput(body->ledger.state(), x, z),
                                                command) != luminumbra::ai::WishStatus::Ready)
        return {};
    return world::EncodeSessionIntents({&command, 1});
}

// The one way to advance a world, used by the host and by every joined world.
inline bool AdvanceSession(GameSession& session,
                           std::vector<World::PlayerAvatar>& avatars,
                           world::SessionPlayers& players,
                           const Net::SessionTickRecord& record) {
    if (!players.Apply(session, avatars, record) ||
        session.TickSimulation(session.GetSimulationClock().fixed_dt()) != 1u ||
        session.GetRegionSchedulerFault())
        return false;
    const auto& step = session.LastBodyStep();
    if (!avatars.empty() && (step.tick != record.tick || step.published.size() != avatars.size()))
        return false;
    for (const auto& entry : players.roster().entries())
        avatars[entry.avatar] = World::ProjectBodyAvatar(
            entry.avatar, session.BodyRoster().Find(entry.body)->ledger.state());
    return true;
}

// Give a fresh session a stack of waiting drops over a lower-id ground object. Fill the
// ground store too so retries cannot free any departure slots before the next grab.
inline void FillGroundAndQueue(GameSession& session,
                               world::SessionPlayers& players,
                               std::uint64_t first,
                               std::size_t room) {
    auto& ground = const_cast<world::GroundObjectStore&>(session.GetGroundObjects());
    auto& ledger = const_cast<world::ActiveRegionLedger&>(session.GetActiveRegionLedger());
    auto& actions = const_cast<world::SessionActions&>(players.actions());
    std::string bytes;
    actions.Capture(bytes);
    ASSERT_NE(ground.find(first), nullptr);
    auto item = *ground.find(first);
    item.flags = world::GroundObject::kSettled;
    for (std::size_t i = room; i < world::SessionActions::kMaxOutstanding; ++i) {
        ASSERT_TRUE(ledger.allocate_persistent_id(item.id));
        world::SessionBytes::PutItem(bytes, item);
    }
    ASSERT_TRUE(actions.Restore(bytes));
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(item.id));
    } while (ground.insert(item));
    ASSERT_EQ(session.GroundPickupRoom(), room);
    ASSERT_TRUE(actions.ItemsFit(session));
}

// Everything that must not change when a record is refused.
inline std::string SessionState(GameSession& session, const world::SessionPlayers& players) {
    std::string bytes, owners, actions;
    players.roster().Capture(bytes);
    players.actions().Capture(actions);
    if (!session.CaptureOwnerContinuation(owners))
        throw std::runtime_error("Owner capture failed");
    for (const auto& key : session.BodyPlan()->avatars)
        bytes += '/' + std::to_string(key.id) + ':' + std::to_string(key.generation);
    return bytes + actions + owners + std::to_string(session.BodyRoster().size());
}

} // namespace Luminumbra::TestSupport
