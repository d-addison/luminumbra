#pragma once

// Test-support code only: two players with bodies, health and packs in a session.

#include "CreatureStrike.h"
#include "OptionalValue.h"
#include "SessionBodyWorld.h"

#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/SessionAction.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestSupport::Health {
namespace body = luminumbra::body;
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::Vec3;
using luminumbra::game::CreatureStrike;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;

inline std::shared_ptr<const ItemCatalogue> Shipped() {
    static const auto items = [] {
        std::string error;
        auto read = ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!read)
            throw std::runtime_error("Items: " + error);
        return read;
    }();
    return items;
}

inline void WithItems(GameSession& world) {
    std::string error;
    world.SetItems(Shipped());
    if (!world.RegisterPlayModules(error))
        throw std::runtime_error(error);
}

using Counts = std::map<std::string, std::uint32_t>;

class BodyHealthWorld : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::map<std::uint64_t, std::uint32_t> sequences;

    // Before the world opens, the last time for new modules.
    virtual void Prepare(GameSession& game) {
        WithItems(game);
    }

    // Both players look along +z, so player 1 has player 2 in front of it.
    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(
            root.root_string(), jobs, players, {}, [this](GameSession& game) { Prepare(game); });
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 100.0f, 101.0f))}));
        ASSERT_TRUE(Wait(10));
    }

    SessionTickRecord Next(std::vector<SessionEvent> events = {},
                           std::vector<SessionInput> inputs = {}) const {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return record;
    }
    bool Tick(std::vector<SessionEvent> events = {}, std::vector<SessionInput> inputs = {}) {
        return Support::AdvanceSession(
            *session, avatars, players, Next(std::move(events), std::move(inputs)));
    }
    bool Wait(int ticks) {
        for (int i = 0; i < ticks; ++i)
            if (!Tick())
                return false;
        return true;
    }
    bool Until(const auto& done, int limit = 400) {
        for (int i = 0; i < limit && !done(); ++i)
            if (!Tick())
                return false;
        return done();
    }
    bool Command(const std::string& line) {
        const auto queued = session->SubmitCommand(line,
                                                   {Luminumbra::Commands::EntryPoint::Headless,
                                                    Luminumbra::Commands::Authority::Authoritative,
                                                    Luminumbra::Commands::Permission::Modify});
        return queued.status == Luminumbra::Commands::Status::Queued && Tick();
    }

    const body::BodyState& State(std::uint64_t player) const {
        return session->BodyRoster().Find(SessionBodyKey(player))->ledger.state();
    }
    const BodyHealthRecord& Person(std::uint64_t player) const {
        const auto* person = session->Health()->Find(SessionBodyKey(player).id);
        if (!person)
            throw std::runtime_error("No health yet");
        return *person;
    }
    const BodyHealth& Health(std::uint64_t player) const {
        return Person(player).health;
    }
    void Weaken(std::uint64_t player, std::uint32_t health = 1) {
        auto own = Health(player);
        own.health = health;
        ASSERT_TRUE(session->Health()->Set(SessionBodyKey(player).id, own));
    }
    void Prefer(std::uint64_t player, DeathCost cost) {
        ASSERT_TRUE(session->Health()->Choose(SessionBodyKey(player).id, cost));
    }
    CreatureStrike Bite(std::uint64_t player, std::uint64_t creature = 900) const {
        const auto& state = State(player);
        const auto& at = state.position_mm;
        const std::int64_t chest = state.posture == 2 ? 250 : state.posture == 1 ? 600 : 1000;
        CreatureStrike strike;
        strike.creature = creature;
        strike.target = SessionBodyKey(player);
        strike.from_mm = {at[0], at[1] + 800, at[2] + 1200};
        strike.at_mm = {at[0], at[1] + chest, at[2] + 200};
        strike.mass_g = 2000;
        strike.closing_mm_s = 5000;
        return strike;
    }
    // Puts a body on the ground somewhere else, as if it had walked there.
    void Move(std::uint64_t player, float x, float z) {
        auto* const entry = session->BodyRoster().Find(SessionBodyKey(player));
        auto state = entry->ledger.state();
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        state.position_mm = {
            std::llround(x * 1000.0f), std::llround(y * 1000.0f) + 50, std::llround(z * 1000.0f)};
        state.position_residual = {};
        state.velocity_mm_s = {};
        state.support = {};
        entry->ledger = body::IntentLedger(state, entry->ledger.verb_support());
        ASSERT_TRUE(Wait(10));
    }
    // One deadly bite.
    void Kill(std::uint64_t player) {
        ASSERT_NO_FATAL_FAILURE(Weaken(player));
        ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(player)));
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Health(player).down());
    }

    std::vector<std::uint8_t> Input(std::uint64_t player, const body::BodyEdge& edge) const {
        auto poll = SessionWalkInput(State(player), 0.0f, 0.0f);
        poll.edges.push_back(edge);
        body::BodyIntentV1 command;
        if (luminumbra::ai::SealLocalInput(
                *session->BodyPlan()->profile, State(player), poll, command) !=
            luminumbra::ai::WishStatus::Ready)
            return {};
        return EncodeSessionIntents({&command, 1});
    }
    static body::BodyEdge Verb(std::uint8_t verb, std::uint8_t sector = 0) {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = verb;
        edge.sector = sector;
        return edge;
    }
    body::BodyEdge Hand(body::HandVerb verb, std::uint32_t addressed) const {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kModule;
        edge.verb = static_cast<std::uint8_t>(verb);
        edge.module = body::BodyHands::Select(*session->BodyPlan()->profile)->module;
        edge.addressed = addressed;
        return edge;
    }
    body::HandState Hands(std::uint64_t player) const {
        body::HandState hands;
        EXPECT_TRUE(body::BodyHands::Read(*session->BodyPlan()->profile, State(player), hands));
        return hands;
    }
    SessionActionResult Act(std::uint64_t player, SessionActionKind kind, std::uint32_t subject) {
        const auto at = SessionActionAim(avatars[player - 1].position);
        const auto bytes = JoinSessionInput(
            SessionAction{++sequences[player], kind, Support::Value(at), subject}, {});
        EXPECT_TRUE(Tick({}, {{player, bytes}}));
        const auto* hands = players.actions().Find(player);
        return hands ? hands->last_result : SessionActionResult::Unavailable;
    }

    void Give(std::uint64_t player, std::size_t slot, const char* item, std::uint32_t count) const {
        auto pack = session->Packs()->Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count};
        ASSERT_TRUE(session->Packs()->Set(SessionBodyKey(player).id, pack));
    }
    // Two logs in the pack and one in the hand.
    void Equip(std::uint64_t player) {
        ASSERT_NO_FATAL_FAILURE(Give(player, 0, "log", 3));
        ASSERT_EQ(session->Packs()->Use(SessionBodyKey(player),
                                        {PackAct::Hold, 0, 0, ContainerItemTag("log")}),
                  SessionActionResult::Done);
        ASSERT_TRUE(Wait(2));
        ASSERT_NE(session->HeldItemOf(SessionBodyKey(player)), nullptr);
    }
    std::uint32_t Carried(std::uint64_t player) const {
        std::uint32_t count = session->HeldItemOf(SessionBodyKey(player)) ? 1 : 0;
        for (const auto& stack : session->Packs()->Of(SessionBodyKey(player).id).slots)
            count += stack.count;
        if (const auto* hands = players.actions().Find(player))
            for (const auto& slot : hands->items)
                count += slot ? 1u : 0u;
        return count;
    }
    // Everything in packs, pending packs, left packs, hands, carried slots, waiting drops,
    // flights and on the ground.
    static std::uint32_t Everything(const GameSession& game, const SessionPlayers* who = nullptr) {
        std::uint32_t count = 0;
        for (const auto& pack : game.Packs()->All())
            for (const auto& stack : pack.store.slots)
                count += stack.count;
        for (const auto& pending : game.Packs()->Pending())
            for (const auto& stack : pending.store.slots)
                count += stack.count;
        for (const auto& placed : game.PlacedContainers()->All())
            if (const auto* state = game.PlacedContainers()->StateOf(placed))
                for (const auto& stack : state->store.slots)
                    count += stack.count;
        for (const auto& held : game.BodyCustody())
            count += held.retained ? 1u : 0u;
        count += static_cast<std::uint32_t>(game.WaitingDrops().size());
        if (who) {
            for (const auto& entry : who->roster().entries())
                if (const auto* hands = who->actions().Find(entry.player))
                    for (const auto& slot : hands->items)
                        count += slot ? 1u : 0u;
        }
        return count + static_cast<std::uint32_t>(game.GetGroundObjects().size() +
                                                  game.Thrown()->items().size());
    }

    std::string Snapshot() {
        RuntimeCheckpointReport report;
        std::string bytes;
        const auto captured = RuntimeCheckpoint::Capture(*session, report);
        EXPECT_TRUE(captured && captured->Encode(bytes, report)) << report.error;
        return bytes;
    }
    // The host's world and one that joins now, tick for tick.
    template<typename Records>
    void Together(int ticks, const Records& records) {
        SessionPlayers joined;
        RuntimeCheckpointReport report;
        const auto bytes = Snapshot();
        auto copy = RuntimeCheckpoint::Restore(
            bytes,
            Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithItems),
            root.path(),
            report);
        ASSERT_TRUE(copy) << report.error;
        std::string error;
        ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
        ASSERT_TRUE(players.Hash(*session).has_value());
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session));
        for (int i = 0; i < ticks; ++i) {
            const auto record = records(i, *session, copy->session());
            ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
            ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
            ASSERT_TRUE(players.Hash(*session).has_value()) << record.tick;
            ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
        }
        EXPECT_EQ(Everything(copy->session(), &joined), Everything(*session, &players));
    }
    void Together(int ticks) {
        Together(ticks, [&](int, GameSession&, GameSession&) { return Next(); });
    }

    // A burning hearth. Its id is the first free one.
    void Fire(std::uint32_t id, float x, float z) {
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        ASSERT_TRUE(Command("hearth.place " + std::to_string(x) + ' ' + std::to_string(y) + ' ' +
                            std::to_string(z) + " 0 8"));
        const auto name = std::to_string(id);
        for (int i = 0; i < 3; ++i)
            ASSERT_TRUE(Command("hearth.add " + name));
        ASSERT_TRUE(Command("hearth.light " + name));
        ASSERT_EQ(session->PlacedHearths().size(), id);
        ASSERT_TRUE(Wait(30));
    }
    double Away(std::uint64_t player, float x, float z) const {
        const auto& at = State(player).position_mm;
        return std::hypot(static_cast<double>(at[0]) / 1000.0 - x,
                          static_cast<double>(at[2]) / 1000.0 - z);
    }
};

} // namespace Luminumbra::TestSupport::Health
