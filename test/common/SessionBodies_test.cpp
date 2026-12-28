// Bodies of a joinable session: they come, wait, return and leave as one transaction, and
// nothing that a player sends can break a tick or reach another body.

#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/body/BodyOwners.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/LogDispatcherSink.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ostream_sink.h>

#include <cmath>
#include <functional>
#include <sstream>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace body = luminumbra::body;
using namespace Luminumbra::Net;
using Luminumbra::Vec3;
using Luminumbra::world::AdmitSessionInput;
using Luminumbra::world::DecodeSessionIntents;
using Luminumbra::world::EncodeSessionIntents;
using Luminumbra::world::GameSession;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::World::SessionBodyKey;
using Luminumbra::world::SessionPlayers;
using Luminumbra::World::SessionRoster;
using Luminumbra::World::SessionSpawn;
using Kind = SessionEventKind;
using Bytes = std::vector<std::uint8_t>;

class SessionBodiesTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
    }
    Vec3 Place(int index) const {
        return Support::StandingEye(*session, 100.0f + 4.0f * static_cast<float>(index), 100.0f);
    }
    Vec3 BuriedEye() const {
        auto eye = Support::StandingEye(*session, 91.0f, 100.0f);
        eye.y -= 40.0f;
        // Depth alone can put the body in a cave. Check the lattice from the feet
        // through the full lift and standing height.
        const float feet = eye.y - 1.8f * 0.95f;
        const int top = static_cast<int>(std::ceil(feet + 2.0f + 1.8f));
        for (int y = static_cast<int>(std::floor(feet)); y <= top; ++y) {
            const Vec3 sample{eye.x, static_cast<float>(y), eye.z};
            EXPECT_LT(session->GetWorldSystem()->get_density_at(sample), 0.0f) << y;
        }
        return eye;
    }
    SessionTickRecord Next(std::vector<SessionEvent> events = {},
                           std::vector<SessionInput> inputs = {}) const {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return record;
    }
    bool Advance(const SessionTickRecord& record) {
        return Support::AdvanceSession(*session, avatars, players, record);
    }
    const body::BodyState& State(std::uint64_t player) const {
        return session->BodyRoster().Find(SessionBodyKey(player))->ledger.state();
    }
    Bytes Walk(std::uint64_t player, float x, float z) {
        return Support::WalkBytes(*session, SessionBodyKey(player), x, z);
    }
};

TEST_F(SessionBodiesTest, PlayersAndBodiesChangeTogetherOrNotAtAll) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(1, Place(0))})));
    ASSERT_TRUE(Advance(Next({}, {{1, Walk(1, 1, 0)}})));
    auto& actions = const_cast<Luminumbra::world::SessionActions&>(players.actions());
    const auto id = session->SpawnGroundObject(7, avatars.front().position, 0, 0);
    ASSERT_NE(id, 0u);
    const auto waiting = session->TakeGroundObject(id);
    if (!waiting)
        FAIL() << "Expected a waiting item";
    std::string bytes;
    actions.Capture(bytes);
    Luminumbra::world::SessionBytes::PutItem(bytes, *waiting);
    ASSERT_TRUE(actions.Restore(bytes));
    const auto before = Support::SessionState(*session, players);
    const auto good = Support::Arrival(2, Place(1));
    const auto buried = BuriedEye();
    auto other_key = Support::Arrival(2, Place(1));
    other_key.player = 3;
    auto other_epoch = good;
    other_epoch.epoch = 2;
    const std::vector<std::vector<SessionEvent>> refused{
        {Support::Arrival(1, Place(1))},
        {{Kind::Activate, 2, 1, {}}},
        {{Kind::Activate, 2, 1, Bytes(32, 0xFF)}},
        {other_key},
        {other_epoch},
        {{Kind::Depart, 9, 1, {}}},
        {{Kind::Resume, 1, 2, {}}},
        {{Kind::Suspend, 3, 1, {}}},
        {good, good},
        // The first event of each of these would be fine alone.
        {{Kind::Suspend, 1, 1, {}}, Support::Arrival(2, buried)},
        {good, Support::Arrival(3, buried)},
        {{Kind::Depart, 1, 1, {}}, good, Support::Arrival(3, Place(1))},
    };
    for (std::size_t i = 0; i < refused.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_FALSE(players.Apply(*session, avatars, Next(refused[i])));
        EXPECT_EQ(Support::SessionState(*session, players), before);
        EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
        EXPECT_EQ(avatars.size(), 1u);
    }
    auto late = Next({good});
    ++late.tick;
    EXPECT_FALSE(players.Apply(*session, avatars, late));
    EXPECT_EQ(Support::SessionState(*session, players), before);

    ASSERT_TRUE(Advance(Next({good})));
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
    EXPECT_FALSE(actions.HasItems());
    EXPECT_EQ(session->BodyRoster().size(), 2u);
    // One player leaves in the tick in which one waits and two others arrive.
    ASSERT_TRUE(Advance(Next({{Kind::Depart, 1, 1, {}},
                              {Kind::Suspend, 2, 1, {}},
                              Support::Arrival(5, Place(5)),
                              Support::Arrival(6, Place(6))})));
    const auto& roster = players.roster();
    ASSERT_EQ(avatars.size(), 3u);
    EXPECT_EQ(roster.Find(1), nullptr);
    EXPECT_EQ(session->BodyRoster().Find(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(roster.Find(2)->avatar, 0u);
    EXPECT_TRUE(roster.Find(2)->suspended);
    EXPECT_EQ(roster.Find(6)->avatar, 2u);
    const std::vector<body::BodyKey> order{SessionBodyKey(2), SessionBodyKey(5), SessionBodyKey(6)};
    EXPECT_EQ(session->BodyPlan()->avatars, order);
    // Everybody leaves, the world goes on, and somebody comes again.
    ASSERT_TRUE(Advance(
        Next({{Kind::Depart, 2, 1, {}}, {Kind::Depart, 5, 1, {}}, {Kind::Depart, 6, 1, {}}})));
    EXPECT_EQ(session->BodyRoster().size(), 0u);
    ASSERT_TRUE(Advance(Next()));
    ASSERT_TRUE(Advance(Next({Support::Arrival(7, Place(0))})));
    EXPECT_EQ(avatars.size(), 1u);
}

TEST_F(SessionBodiesTest, ASuspendedBodyKeepsItsStateAndStartsAFreshInputEpoch) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(66, Place(0))})));
    const auto start = State(66).position_mm;
    for (int i = 0; i < 30; ++i)
        ASSERT_TRUE(Advance(Next({}, {{66, Walk(66, 1, 0)}})));
    EXPECT_NE(State(66).position_mm, start);
    const auto old_input = Walk(66, 1, 0);
    ASSERT_TRUE(Advance(Next({{Kind::Suspend, 66, 1, {}}})));
    for (int i = 0; i < 30; ++i)
        ASSERT_TRUE(Advance(Next()));
    const auto waiting = State(66);
    EXPECT_FALSE(players.Apply(*session, avatars, Next({}, {{66, old_input}})))
        << "the host never records input of a suspended player";
    ASSERT_TRUE(Advance(Next({{Kind::Resume, 66, 2, {}}})));
    EXPECT_EQ(State(66).key, waiting.key);
    EXPECT_EQ(State(66).session_epoch, 2u);
    EXPECT_EQ(State(66).position_mm, waiting.position_mm);
    // Input that was sealed before the loss belongs to nobody now.
    ASSERT_TRUE(Advance(Next({}, {{66, old_input}})));
    EXPECT_EQ(State(66).position_mm, waiting.position_mm);
    for (int i = 0; i < 30; ++i)
        ASSERT_TRUE(Advance(Next({}, {{66, Walk(66, 0, 1)}})));
    EXPECT_NE(State(66).position_mm, waiting.position_mm);
}

TEST_F(SessionBodiesTest, BadInputIsRefusedAndNeverFailsATick) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(66, Place(0)), Support::Arrival(67, Place(2))})));
    const auto mine = SessionBodyKey(66);
    const auto good = Walk(66, 1, 0);
    std::vector<body::BodyIntentV1> commands;
    ASSERT_TRUE(DecodeSessionIntents(good, commands));
    ASSERT_EQ(commands.size(), 1u);
    const auto changed = [&](const std::function<void(body::BodyIntentV1&)>& change) {
        auto command = commands[0];
        change(command);
        return EncodeSessionIntents({&command, 1});
    };
    const auto before = Support::SessionState(*session, players);
    std::vector<Bytes> refused{
        {},
        {3},
        {9, 1, 1},
        Bytes(kMaxSessionInputBytes + 1, 3),
        Walk(67, 1, 0), // another player's body
        changed([](auto& command) { command.key.generation = 2; }),
        changed([](auto& command) { command.session_epoch = 7; }),
        changed([](auto& command) { command.control_epoch = 9; }),
        changed([](auto& command) { command.command_sequence = 0; }),
        changed([](auto& command) { command.tick += 100000; }),
    };
    for (std::size_t size = 1; size < good.size(); ++size)
        refused.emplace_back(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size));
    for (std::size_t i = 0; i < refused.size(); ++i) {
        SCOPED_TRACE(i);
        const auto result = AdmitSessionInput(*session, mine, Next().tick, refused[i]);
        EXPECT_EQ(result.accepted, 0u);
        EXPECT_GT(result.refused, 0u);
        EXPECT_EQ(Support::SessionState(*session, players), before);
    }
    // Only gravity may move it now.
    for (int i = 0; i < 30; ++i)
        ASSERT_TRUE(Advance(Next()));
    const auto start = State(66).position_mm;
    for (const auto& bytes : refused)
        ASSERT_TRUE(Advance(Next({}, {{66, bytes}})));
    EXPECT_EQ(State(66).position_mm, start);
    // An input for a player that does not exist can only come from a broken host.
    EXPECT_FALSE(players.Apply(*session, avatars, Next({}, {{68, good}})));
}

TEST_F(SessionBodiesTest, LateCommandsMoveToTheNextTickOnce) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(66, Place(0))})));
    const auto late = Walk(66, 1, 0);
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Advance(Next()));
    const auto key = SessionBodyKey(66);
    EXPECT_EQ(AdmitSessionInput(*session, key, Next().tick, late).accepted, 1u);
    EXPECT_EQ(AdmitSessionInput(*session, key, Next().tick, late).accepted, 0u);
    const auto start = State(66).position_mm;
    ASSERT_TRUE(Advance(Next()));
    ASSERT_TRUE(Advance(Next()));
    EXPECT_NE(State(66).position_mm, start);
    // An old number cannot come back as a new command.
    std::vector<body::BodyIntentV1> stale;
    ASSERT_TRUE(DecodeSessionIntents(late, stale));
    stale[0].tick = Next().tick;
    EXPECT_EQ(AdmitSessionInput(*session, key, Next().tick, EncodeSessionIntents(stale)).refused,
              1u);
    // Nothing new arrives, so the body comes to rest.
    for (int i = 0; i < 60; ++i)
        ASSERT_TRUE(Advance(Next({}, {{66, late}})));
    const auto rest = State(66).position_mm;
    ASSERT_TRUE(Advance(Next({}, {{66, late}})));
    EXPECT_EQ(State(66).position_mm, rest);
}

TEST(SessionInputTest, BundlesStayInsideTheirBounds) {
    std::vector<body::BodyIntentV1> commands(5);
    for (std::size_t i = 0; i < commands.size(); ++i) {
        commands[i].key = SessionBodyKey(66);
        commands[i].session_epoch = commands[i].control_epoch = 1;
        commands[i].tick = 10 + i;
        commands[i].command_sequence = static_cast<std::uint32_t>(1 + i);
    }
    const auto bytes = EncodeSessionIntents(commands);
    ASSERT_FALSE(bytes.empty());
    EXPECT_LE(bytes.size(), kMaxSessionInputBytes);
    std::vector<body::BodyIntentV1> decoded;
    ASSERT_TRUE(DecodeSessionIntents(bytes, decoded));
    ASSERT_EQ(decoded.size(), Luminumbra::world::kMaxSessionIntents);
    EXPECT_EQ(decoded.back(), commands.back()) << "the newest ones survive";
    // One more command than allowed, and the same command twice.
    const auto one = EncodeSessionIntents({&commands[4], 1});
    auto extra = bytes;
    extra.insert(extra.end(), one.begin() + 1, one.end());
    EXPECT_FALSE(DecodeSessionIntents(extra, decoded));
    auto twice = one;
    twice.insert(twice.end(), one.begin() + 1, one.end());
    EXPECT_FALSE(DecodeSessionIntents(twice, decoded));
    EXPECT_TRUE(decoded.empty());
    std::ranges::reverse(commands);
    EXPECT_TRUE(EncodeSessionIntents(commands).empty());
    EXPECT_TRUE(EncodeSessionIntents({}).empty());
}

TEST(SessionInputTest, SpawnAndRosterStateAreExact) {
    const SessionSpawn spawn{.body = SessionBodyKey(66), .anchor = {1.5f, 2.0f, -3.0f}};
    const auto bytes = Luminumbra::World::EncodeSessionSpawn(spawn);
    SessionSpawn decoded;
    ASSERT_TRUE(Luminumbra::World::DecodeSessionSpawn(bytes, decoded));
    EXPECT_EQ(decoded.anchor, spawn.anchor);
    EXPECT_EQ(decoded.body, spawn.body);
    for (std::size_t size = 0; size < bytes.size(); ++size)
        EXPECT_FALSE(Luminumbra::World::DecodeSessionSpawn({bytes.data(), size}, decoded)) << size;
    auto longer = bytes;
    longer.push_back(0);
    EXPECT_FALSE(Luminumbra::World::DecodeSessionSpawn(longer, decoded));

    SessionRoster roster;
    ASSERT_TRUE(roster.Adopt(66, 1, SessionBodyKey(66)));
    ASSERT_TRUE(roster.Adopt(2, 0, SessionBodyKey(2)));
    EXPECT_FALSE(roster.Adopt(2, 2, SessionBodyKey(3))) << "player taken";
    EXPECT_FALSE(roster.Adopt(3, 1, SessionBodyKey(3))) << "avatar taken";
    EXPECT_FALSE(roster.Adopt(3, 2, SessionBodyKey(2))) << "body taken";
    EXPECT_FALSE(roster.Adopt(3, 2, {})) << "no body";
    std::string state, again;
    roster.Capture(state);
    SessionRoster restored;
    ASSERT_TRUE(restored.Restore(state));
    for (std::size_t size = 0; size < state.size(); ++size)
        EXPECT_FALSE(restored.Restore(std::string_view(state).substr(0, size))) << size;
    EXPECT_FALSE(restored.Restore(state + '\0'));
    EXPECT_FALSE(restored.Restore(std::string(SessionRoster::kMaxStateBytes + 1, '\x01')));
    restored.Capture(again);
    EXPECT_EQ(again, state) << "a refused state changes nothing";
}

// The race a player begins as rides in the spawn and stays in the roster, which is what a
// saved session keeps. Without a race every byte is what it was before races existed.
TEST(SessionInputTest, TheRaceRidesInTheSpawnAndStaysInTheRoster) {
    SessionSpawn spawn{.body = SessionBodyKey(7), .anchor = {1.0f, 2.0f, 3.0f}};
    const auto plain = Luminumbra::World::EncodeSessionSpawn(spawn);
    EXPECT_EQ(plain.size(), 32u) << "no race: the layout that existed before";
    spawn.character = "dipsnout";
    const auto bytes = Luminumbra::World::EncodeSessionSpawn(spawn);
    ASSERT_EQ(bytes.size(), 48u);
    EXPECT_LE(bytes.size(), kMaxSpawnBytes);
    SessionSpawn decoded;
    ASSERT_TRUE(Luminumbra::World::DecodeSessionSpawn(bytes, decoded));
    EXPECT_EQ(decoded.character, "dipsnout");
    ASSERT_TRUE(Luminumbra::World::DecodeSessionSpawn(plain, decoded));
    EXPECT_TRUE(decoded.character.empty());
    for (std::size_t size = 33; size < bytes.size(); ++size)
        EXPECT_FALSE(Luminumbra::World::DecodeSessionSpawn({bytes.data(), size}, decoded)) << size;
    auto bad = bytes;
    bad[40] = 'X'; // upper case is not an id
    EXPECT_FALSE(Luminumbra::World::DecodeSessionSpawn(bad, decoded));
    bad = bytes;
    bad[32 + 3] = '\0';
    bad[32 + 4] = 'a'; // text after the end of the id
    EXPECT_FALSE(Luminumbra::World::DecodeSessionSpawn(bad, decoded));

    SessionRoster roster;
    ASSERT_TRUE(roster.Adopt(1, 0, SessionBodyKey(1)));
    std::string legacy;
    roster.Capture(legacy);
    EXPECT_EQ(legacy.size(), 4u + 29u) << "no race: the layout that existed before";
    EXPECT_FALSE(roster.Adopt(2, 1, SessionBodyKey(2), "Bad Id"));
    EXPECT_FALSE(roster.Adopt(2, 1, SessionBodyKey(2), std::string(kMaxCharacterBytes + 1, 'a')));
    ASSERT_TRUE(roster.Adopt(2, 1, SessionBodyKey(2), "lowhead"));
    std::string state, again;
    roster.Capture(state);
    EXPECT_EQ(state.size(), 4u + 2u * 45u);
    SessionRoster restored;
    ASSERT_TRUE(restored.Restore(state));
    ASSERT_NE(restored.Find(2), nullptr);
    EXPECT_EQ(restored.Find(2)->character, "lowhead");
    EXPECT_TRUE(restored.Find(1)->character.empty());
    restored.Capture(again);
    EXPECT_EQ(again, state);
    for (std::size_t size = 0; size < state.size(); ++size)
        EXPECT_FALSE(restored.Restore(std::string_view(state).substr(0, size))) << size;
    SessionRoster old;
    ASSERT_TRUE(old.Restore(legacy)) << "a session saved before races still loads";
    EXPECT_TRUE(old.Find(1)->character.empty());
}

TEST_F(SessionBodiesTest, OnlySelectableOrLegacyCharactersCanArrive) {
    const auto arrival = [&](const std::string& character) {
        const SessionSpawn spawn{
            .body = SessionBodyKey(2), .anchor = Place(1), .character = character};
        return SessionEvent{Kind::Activate, 2, 1, Luminumbra::World::EncodeSessionSpawn(spawn)};
    };
    EXPECT_FALSE(players.Apply(*session, avatars, Next({arrival("lowhead")}))) << "no table";
    EXPECT_TRUE(avatars.empty());
    std::vector<std::string> errors;
    players.SetRaces(luminumbra::game::LoadRaceBodies(LUMINUMBRA_SOURCE_ROOT, errors));
    ASSERT_TRUE(errors.empty());
    ASSERT_TRUE(Advance(Next({Support::Arrival(1, Place(0))})));
    const auto before = Support::SessionState(*session, players);
    for (const auto* id : {"ilo", "sen", "unknown"}) {
        SCOPED_TRACE(id);
        const auto record = Next({{Kind::Suspend, 1, 1, {}}, arrival(id)});
        EXPECT_FALSE(players.Apply(*session, avatars, record));
        EXPECT_EQ(Support::SessionState(*session, players), before);
        EXPECT_EQ(avatars.size(), 1u);
    }
    ASSERT_TRUE(Advance(Next({arrival("lowhead")})));
    ASSERT_NE(players.roster().Find(1), nullptr);
    ASSERT_NE(players.roster().Find(2), nullptr);
    EXPECT_TRUE(players.roster().Find(1)->character.empty());
    EXPECT_EQ(players.roster().Find(2)->character, "lowhead");
}

TEST_F(SessionBodiesTest, RefusedLockedCharacterLogsTheRefusalReason) {
    std::vector<std::string> errors;
    players.SetRaces(luminumbra::game::LoadRaceBodies(LUMINUMBRA_SOURCE_ROOT, errors));
    ASSERT_TRUE(errors.empty());
    std::ostringstream messages;
    const std::shared_ptr<spdlog::sinks::sink> sink =
        std::make_shared<spdlog::sinks::ostream_sink_mt>(messages);
    const auto dispatcher = Log::GetDispatcherSink();
    struct SinkGuard {
        std::shared_ptr<LogDispatcherSink> owner;
        std::shared_ptr<spdlog::sinks::sink> target;
        ~SinkGuard() {
            owner->Detach(target);
        }
    } guard{dispatcher, sink};
    dispatcher->Attach(sink);

    const SessionSpawn spawn{.body = SessionBodyKey(2), .anchor = Place(1), .character = "ilo"};
    const auto record =
        Next({{Kind::Activate, 2, 1, Luminumbra::World::EncodeSessionSpawn(spawn)}});
    EXPECT_FALSE(players.Apply(*session, avatars, record));
    const auto logged = messages.str();
    EXPECT_NE(logged.find("Session players refused at tick 1:"), std::string::npos) << logged;
    EXPECT_NE(logged.find("Player 2 has race 'ilo', which is not selectable in this world."),
              std::string::npos)
        << logged;
}

TEST_F(SessionBodiesTest, ACheckpointCannotGiveAPlayerALockedRace) {
    auto races = std::make_shared<luminumbra::game::RaceBodies>();
    std::vector<std::string> errors;
    ASSERT_TRUE(races->Parse(
        R"({"schema":"luminumbra.race_bodies.v1","races":{"ilo":{"selectable":true}}})", errors));
    players.SetRaces(races);
    const SessionSpawn spawn{.body = SessionBodyKey(1), .anchor = Place(0), .character = "ilo"};
    const auto bytes = Luminumbra::World::EncodeSessionSpawn(spawn);
    ASSERT_TRUE(Advance(Next({{Kind::Activate, 1, 1, bytes}})));
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;

    SessionPlayers joined;
    joined.SetRaces(luminumbra::game::LoadRaceBodies(LUMINUMBRA_SOURCE_ROOT, errors));
    ASSERT_TRUE(errors.empty());
    auto world =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    // The restore binds the staged players itself, so a locked race refuses it as a whole.
    EXPECT_FALSE(world);
    EXPECT_NE(report.error.find("ilo"), std::string::npos) << report.error;
    EXPECT_NE(report.error.find("not selectable"), std::string::npos) << report.error;
    EXPECT_TRUE(joined.roster().entries().empty());
}

TEST_F(SessionBodiesTest, CustodyCheckpointRejectsMismatchedEpochBeforePublication) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(66, Place(0))})));
    auto& roster = const_cast<SessionRoster&>(players.roster());
    std::string bytes;
    roster.Capture(bytes);
    // Count, player and avatar precede the little-endian epoch.
    bytes.at(16) = 2;
    ASSERT_TRUE(roster.Restore(bytes));
    ASSERT_EQ(roster.Find(66)->epoch, 2u);
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string checkpoint;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto receiver = Support::SessionBodyWorld(root.root_string(), jobs, joined);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(checkpoint, std::move(receiver), root.path(), report));
    EXPECT_TRUE(joined.roster().entries().empty());
}

TEST_F(SessionBodiesTest, ACheckpointWithMovingAndWaitingBodiesContinuesAlike) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(1, Place(0)),
                              Support::Arrival(66, Place(2)),
                              Support::Arrival(67, Place(4))})));
    ASSERT_TRUE(Advance(Next({{Kind::Depart, 66, 1, {}}})));
    ASSERT_TRUE(Advance(Next({{Kind::Suspend, 67, 1, {}}, Support::Arrival(68, Place(6))})));
    for (int i = 0; i < 12; ++i)
        ASSERT_TRUE(Advance(Next({}, {{1, Walk(1, 1, 0)}, {68, Walk(68, 0, 1)}})));
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;

    SessionPlayers joined;
    auto world =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    ASSERT_TRUE(world) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(world->session(), error)) << error;
    EXPECT_EQ(world->session().BodyPlan()->avatars, session->BodyPlan()->avatars);
    ASSERT_EQ(joined.Hash(world->session()), players.Hash(*session));
    for (int i = 0; i < 40; ++i) {
        std::vector<SessionEvent> events;
        if (i == 10)
            events = {{Kind::Depart, 1, 1, {}}, {Kind::Resume, 67, 2, {}}};
        if (i == 20)
            events = {Support::Arrival(69, Place(1))};
        std::vector<SessionInput> inputs{{68, Walk(68, -1, 1)}};
        if (i < 10)
            inputs.insert(inputs.begin(), {1, Walk(1, 1, 0)});
        const auto record = Next(events, inputs);
        ASSERT_TRUE(Advance(record)) << i;
        ASSERT_TRUE(Support::AdvanceSession(world->session(), world->avatars(), joined, record))
            << i;
        ASSERT_EQ(joined.Hash(world->session()), players.Hash(*session)) << i;
    }
}

TEST_F(SessionBodiesTest, SavedBodiesThatDoNotFitAreRefused) {
    ASSERT_TRUE(Advance(Next({Support::Arrival(66, Place(0))})));
    std::string owners, error;
    ASSERT_TRUE(session->CaptureOwnerContinuation(owners));
    SessionPlayers joined;
    auto fresh = Support::SessionBodyWorld(root.root_string(), jobs, joined);
    for (const auto& bad : {std::string(),
                            std::string("not a state"),
                            owners.substr(0, owners.size() / 2),
                            owners + "x"}) {
        EXPECT_FALSE(fresh->BindSavedBodies(bad, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(fresh->BodyPlan()->avatars.empty());
    }
    ASSERT_TRUE(fresh->BindSavedBodies(owners, error)) << error;
    EXPECT_EQ(fresh->BodyPlan()->avatars, session->BodyPlan()->avatars);
    EXPECT_FALSE(joined.BindRestored(*fresh, error)) << "keys without bodies";
}

TEST_F(SessionBodiesTest, SpawnsAvoidTakenPlacesAndCannotBeForced) {
    std::string error;
    const auto deep = BuriedEye();
    EXPECT_FALSE(session->ProbeBodySpawn(deep, error)) << "even with no other bodies";
    EXPECT_EQ(error, body::kBlockedClearance);
    ASSERT_TRUE(Advance(Next({Support::Arrival(1, Place(0))})));
    EXPECT_TRUE(session->ProbeBodySpawn(Place(3), error)) << error;
    const auto before = Support::SessionState(*session, players);
    EXPECT_FALSE(session->ProbeBodySpawn(Place(0), error));
    EXPECT_EQ(error, body::kBlockedClearance);
    EXPECT_FALSE(session->ProbeBodySpawn(deep, error));
    EXPECT_EQ(error, body::kBlockedClearance);
    for (const int index : {2, 3}) {
        auto cave = Place(index);
        cave.y -= 40.0f;
        ASSERT_GT(session->GetWorldSystem()->get_density_at(cave), 0.0f) << index;
        EXPECT_TRUE(session->ProbeBodySpawn(cave, error)) << index << " " << error;
    }
    for (const float height : {-0.4f, 40.0f}) {
        auto clear = Place(3);
        clear.y += height;
        EXPECT_TRUE(session->ProbeBodySpawn(clear, error)) << height << " " << error;
    }
    EXPECT_EQ(Support::SessionState(*session, players), before) << "a probe changes nothing";
}

TEST_F(SessionBodiesTest, RestoredBodiesDistinguishCaveAirFromSolidTerrain) {
    const auto cave = BuriedEye() + Vec3(0.0f, 10.0f, 0.0f);
    ASSERT_GT(session->GetWorldSystem()->get_density_at(cave), 0.0f);
    ASSERT_TRUE(players.Apply(*session, avatars, Next({Support::Arrival(1, cave)})));
    std::string error;
    ASSERT_TRUE(session->CheckRestoredBodies(error)) << error;

    // Move only the saved feet. Neither pose needs support or has a nearby terrain face.
    auto* entry = session->BodyRoster().Find(SessionBodyKey(1));
    ASSERT_NE(entry, nullptr);
    auto state = entry->ledger.state();
    ASSERT_EQ(state.support.kind, body::SupportKind::None);
    state.position_mm[1] -= 10'000;
    entry->ledger = body::IntentLedger(state, entry->ledger.verb_support());
    EXPECT_FALSE(session->CheckRestoredBodies(error));
    EXPECT_EQ(error, body::kBlockedClearance);
    EXPECT_EQ(State(1).position_mm, state.position_mm);
}
} // namespace
