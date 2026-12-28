// What players of a joinable session do to their world: every world decides alike, and
// nothing that a player sends reaches further than its hands.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"
#include "../support/StatefulItems.h"

#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/MakingTable.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/SessionRecord.h"
#include "luminumbra_common/game/SettledEye.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WildTrees.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Comp = ::Luminumbra::Components;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::ComponentRecord;
using Luminumbra::Vec3;
using luminumbra::foliage::SpeciesTemplate;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Kind = SessionActionKind;
using Result = SessionActionResult;
using Bytes = std::vector<std::uint8_t>;

std::vector<SpeciesTemplate> Species() {
    SpeciesTemplate wheat;
    wheat.id = "test_wheat";
    wheat.gene_lo.fill(0.4f);
    wheat.gene_hi.fill(0.6f);
    return {wheat};
}

// The state closes every item record. These are the places of its fields inside the record.
namespace StateField {
constexpr std::size_t kRecord = SessionActions::kItemBytes;
constexpr std::size_t kStart = kRecord - Luminumbra::Containers::ItemState::kBytes;
constexpr std::size_t kToolSerial = kStart + 9;
constexpr std::size_t kCellSerial = kStart + 17;
constexpr std::size_t kCharge = kStart + 25;
constexpr std::size_t kProgress = kStart + 27;
constexpr std::size_t kDamaged = kStart + 29;
constexpr std::size_t kLastTurn = kStart + 30;
} // namespace StateField

// Writes a number over bytes that are already there, least significant byte first.
void Overwrite(std::string& bytes, std::size_t at, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i)
        bytes[at + i] = static_cast<char>((value >> (8 * i)) & 255u);
}

// Makes the item record that starts at `item` a cell of this serial and charge.
void MakeCell(std::string& bytes, std::size_t item, std::uint64_t serial, std::uint16_t charge) {
    Overwrite(bytes, item + StateField::kCellSerial, serial, 8);
    Overwrite(bytes, item + StateField::kCharge, charge, 2);
    Overwrite(bytes, item + StateField::kProgress, 3, 2);
}

class SessionActionsTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;

    virtual void BeforeOpen(GameSession& world) {
        std::string error;
        if (!world.RegisterPlayModules(error))
            throw std::runtime_error(error);
    }
    const ThrownItems& Thrown() const {
        return *session->Thrown();
    }
    std::map<std::uint64_t, std::uint32_t> sequences;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(
            root.root_string(), jobs, players, Species(), [this](GameSession& world) {
                BeforeOpen(world);
            });
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 102.0f, 100.0f))}));
        for (int i = 0; i < 10; ++i)
            ASSERT_TRUE(Tick());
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
    Bytes Input(std::uint64_t player, Kind kind, const Vec3& aim, std::uint32_t subject = 0) {
        const auto at = SessionActionAim(aim);
        if (!at)
            throw std::runtime_error("The aim is outside of the world");
        return JoinSessionInput(SessionAction{++sequences[player], kind, *at, subject}, {});
    }
    const SessionHands& Hands(std::uint64_t player) const {
        const auto* hands = players.actions().Find(player);
        if (!hands)
            throw std::runtime_error("The player did nothing yet");
        return *hands;
    }
    // Waits until the player may act, asks once and gives the answer.
    Result Do(std::uint64_t player, Kind kind, const Vec3& aim, std::uint32_t subject = 0) {
        const auto* hands = players.actions().Find(player);
        while (hands && session->GetSimulationTickCount() + 1 < hands->ready_tick)
            if (!Tick())
                throw std::runtime_error("A tick failed");
        if (!Tick({}, {{player, Input(player, kind, aim, subject)}}))
            throw std::runtime_error("A tick failed");
        if (Hands(player).last_sequence != sequences[player])
            throw std::runtime_error("The action was not decided");
        return Hands(player).last_result;
    }
    // On the ground, in front of the players. Ground that was dug or filled counts as it is now.
    Vec3 Ground(float x, float z) const {
        const auto& world = *session->GetWorldSystem();
        const auto now = world.LoadedSurfaceHeightAt(static_cast<int>(std::lround(x)),
                                                     static_cast<int>(std::lround(z)));
        return {x, now.value_or(world.GetTerrainHeightAt(x, z)), z};
    }
    std::uint64_t Drop(const Vec3& at) {
        const auto mm = Luminumbra::TestSupport::Value(SessionActionAim(at));
        return session->SpawnGroundObject(7, mm[0], mm[1], mm[2], 0, 0);
    }
    std::size_t Plants() const {
        std::size_t count = 0;
        for ([[maybe_unused]] const auto entity :
             session->GetRegistry().view<Comp::PlantGrowthComponent>())
            ++count;
        return count;
    }
    void UntilLanded() {
        for (int i = 0; i < 300 && !Thrown().items().empty(); ++i)
            ASSERT_TRUE(Tick());
        ASSERT_TRUE(Thrown().items().empty());
    }
    void Ripen() {
        auto& registry = session->GetRegistry();
        for (const auto entity : registry.view<const Comp::PlantGrowthComponent>()) {
            registry.patch<Comp::PlantGrowthComponent>(entity, [](auto& growth) {
                growth.stage = static_cast<std::uint8_t>(Comp::PlantStage::Mature);
            });
        }
    }
};

// The kind after the last one that the game knows.
Kind FirstUnknownKind() {
    std::uint8_t kind = 1;
    while (KnownSessionAction(kind))
        ++kind;
    return Kind{kind};
}

TEST(SessionActionCodecTest, OnlyExactAndSaneActionsAreRead) {
    const SessionAction action{7, Kind::Throw, {-31'999'999, 12, 32'000'000}, 0xFFFF'0001u};
    const auto encoded = EncodeSessionAction(action);
    SessionAction read;
    ASSERT_TRUE(DecodeSessionAction(encoded, read));
    EXPECT_EQ(read, action);
    for (std::size_t size = 0; size < encoded.size(); ++size)
        EXPECT_FALSE(DecodeSessionAction(std::span(encoded).first(size), read)) << size;
    Bytes longer(encoded.begin(), encoded.end());
    longer.push_back(0);
    EXPECT_FALSE(DecodeSessionAction(longer, read));
    for (const auto& bad : {SessionAction{0, Kind::Dig, {}, 0},
                            SessionAction{1, Kind{}, {}, 0},
                            SessionAction{1, FirstUnknownKind(), {}, 0},
                            SessionAction{1, Kind::Dig, {32'000'001, 0, 0}, 0},
                            SessionAction{1, Kind::Dig, {0, INT32_MIN, 0}, 0}}) {
        EXPECT_FALSE(DecodeSessionAction(EncodeSessionAction(bad), read));
        EXPECT_EQ(read, SessionAction{}) << "a refused action leaves nothing behind";
    }
    EXPECT_FALSE(SessionActionAim({std::numeric_limits<float>::quiet_NaN(), 0, 0}));
    EXPECT_FALSE(SessionActionAim({0, 40000.0f, 0}));
}

// One canonical guard for each guarded kind.
SessionGuard GuardFor(Kind kind) {
    SessionGuard guard;
    switch (kind) {
        case Kind::InstallCell:
            guard = {.held = 11, .tool_serial = 21, .place = 3, .place_serial = 31};
            break;
        case Kind::EjectCell:
            guard = {.held = 11, .tool_serial = 21, .socket_cell = 41, .place = 3};
            break;
        case Kind::SwapCell:
            guard = {
                .held = 11, .tool_serial = 21, .socket_cell = 41, .place = 3, .place_serial = 31};
            break;
        case Kind::SwapToolCells:
            guard = {.held = 11,
                     .tool_serial = 21,
                     .socket_cell = 41,
                     .place = 3,
                     .place_serial = 22,
                     .place_cell = 42};
            break;
        case Kind::RepairCell:
            guard = {.place = 3, .place_serial = 31};
            break;
        case Kind::CrankCell:
            guard = {.held = 11, .place_serial = 41};
            break;
        case Kind::TakeToPack:
            guard = {.place_serial = 31, .container = 900};
            break;
        case Kind::TakeAll:
            guard = {.container = 900, .container_revision = 5};
            break;
        case Kind::PutIn:
            guard = {.held = 11, .place_serial = 31, .container = 900};
            break;
        case Kind::StowInPack:
            guard = {.held = 11, .place_serial = 31};
            break;
        case Kind::HoldFromPack:
            guard = {.place = 3, .place_serial = 31};
            break;
        default:
            break;
    }
    return guard;
}

TEST(SessionActionCodecTest, GuardedActionsAreReadWholeAndCanonicalOnly) {
    constexpr std::array kinds{Kind::InstallCell,
                               Kind::EjectCell,
                               Kind::SwapCell,
                               Kind::SwapToolCells,
                               Kind::RepairCell,
                               Kind::CrankCell,
                               Kind::TakeToPack,
                               Kind::TakeAll,
                               Kind::PutIn,
                               Kind::StowInPack,
                               Kind::HoldFromPack};
    for (const auto kind : kinds) {
        const SessionAction action{9, kind, {5, -6, 7}, 0x1234};
        const auto guard = GuardFor(kind);
        ASSERT_TRUE(CanonicalSessionGuard(kind, guard)) << int(static_cast<std::uint8_t>(kind));
        const auto encoded = Support::Value(EncodeGuardedSessionAction(action, guard));
        ASSERT_EQ(encoded.size(), kGuardedSessionActionBytes);
        EXPECT_EQ(kGuardedSessionActionBytes, kSessionActionBytes + kSessionGuardBytes);
        SessionAction read_action;
        SessionGuard read_guard;
        ASSERT_TRUE(DecodeGuardedSessionAction(encoded, read_action, read_guard));
        EXPECT_EQ(read_action, action);
        EXPECT_EQ(read_guard, guard);
        for (std::size_t size = 0; size < encoded.size(); ++size)
            EXPECT_FALSE(
                DecodeGuardedSessionAction(std::span(encoded).first(size), read_action, read_guard))
                << size;
        Bytes longer(encoded.begin(), encoded.end());
        longer.push_back(0);
        EXPECT_FALSE(DecodeGuardedSessionAction(longer, read_action, read_guard));
        EXPECT_EQ(read_action, SessionAction{}) << "a refused action leaves nothing behind";
        EXPECT_EQ(read_guard, SessionGuard{});
        // A guarded kind never travels in the ordinary envelope.
        if (GuardedSessionAction(kind)) {
            const auto plain = EncodeSessionAction(action);
            EXPECT_FALSE(DecodeSessionAction(plain, read_action));
            EXPECT_TRUE(JoinSessionInput(action, {}).empty());
        }
    }
    // Fields that a kind needs, fields that it never uses, and fields out of range.
    const auto refused = [&](Kind kind, auto change) {
        auto guard = GuardFor(kind);
        change(guard);
        return !CanonicalSessionGuard(kind, guard) &&
               !EncodeGuardedSessionAction({1, kind, {}, 0}, guard);
    };
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.held = 0; }));
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.tool_serial = 0; }));
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.place_serial = 0; }));
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.socket_cell = 41; }));
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.place = kSessionGuardPlaces; }));
    EXPECT_TRUE(refused(Kind::InstallCell, [](auto& g) { g.container = 5; }));
    EXPECT_TRUE(refused(Kind::EjectCell, [](auto& g) { g.socket_cell = 0; }));
    EXPECT_TRUE(refused(Kind::EjectCell, [](auto& g) { g.place_serial = 31; }));
    EXPECT_TRUE(refused(Kind::SwapCell, [](auto& g) { g.place_serial = g.socket_cell; }));
    EXPECT_TRUE(refused(Kind::SwapToolCells, [](auto& g) { g.place_serial = g.tool_serial; }));
    EXPECT_TRUE(refused(Kind::SwapToolCells, [](auto& g) { g.socket_cell = g.place_cell = 0; }));
    EXPECT_TRUE(refused(Kind::SwapToolCells, [](auto& g) { g.place_cell = g.socket_cell; }));
    EXPECT_TRUE(refused(Kind::RepairCell, [](auto& g) { g.held = 11; }));
    EXPECT_TRUE(refused(Kind::RepairCell, [](auto& g) { g.place_serial = 0; }));
    EXPECT_TRUE(refused(Kind::CrankCell, [](auto& g) { g.place = 1; }));
    EXPECT_TRUE(refused(Kind::CrankCell, [](auto& g) { g.tool_serial = 21; }));
    EXPECT_TRUE(refused(Kind::TakeToPack, [](auto& g) { g.container = 0; }));
    EXPECT_TRUE(refused(Kind::TakeToPack, [](auto& g) { g.socket_cell = 4; }));
    EXPECT_TRUE(refused(Kind::TakeToPack, [](auto& g) { g.place = 3; }));
    EXPECT_TRUE(refused(Kind::TakeToPack, [](auto& g) { g.container_revision = 1; }));
    EXPECT_TRUE(refused(Kind::TakeToPack, [](auto& g) { g.held = 11; }));
    EXPECT_TRUE(refused(Kind::PutIn, [](auto& g) { g.held = 0; }));
    EXPECT_TRUE(refused(Kind::TakeAll, [](auto& g) { g.place_serial = 31; }));
    EXPECT_TRUE(refused(Kind::StowInPack, [](auto& g) { g.container = 900; }));
    EXPECT_TRUE(refused(Kind::StowInPack, [](auto& g) { g.container_revision = 1; }));
    EXPECT_TRUE(refused(Kind::StowInPack, [](auto& g) { g.held = 0; }));
    EXPECT_TRUE(refused(Kind::StowInPack, [](auto& g) { g.place = 3; }));
    EXPECT_TRUE(refused(Kind::HoldFromPack, [](auto& g) { g.held = 11; }));
    // Kinds that are not about items take no guard.
    for (const auto kind : {Kind::Dig, Kind::PickUp, Kind::Eat, Kind::OpenContainer})
        EXPECT_FALSE(CanonicalSessionGuard(kind, GuardFor(Kind::StowInPack)))
            << int(static_cast<std::uint8_t>(kind));
    // A noncanonical guard that arrives as bytes is refused as well.
    const SessionAction action{1, Kind::EjectCell, {}, 0};
    auto bytes = Support::Value(EncodeGuardedSessionAction(action, GuardFor(Kind::EjectCell)));
    SessionAction read_action;
    SessionGuard read_guard;
    ASSERT_TRUE(DecodeGuardedSessionAction(bytes, read_action, read_guard));
    bytes[kSessionActionBytes + 24] = 99; // the place, beyond the pack
    EXPECT_FALSE(DecodeGuardedSessionAction(bytes, read_action, read_guard));
    bytes[kSessionActionBytes + 24] = 3;
    bytes[kSessionActionBytes + 25] = 1; // a serial in the place that must be empty
    EXPECT_FALSE(DecodeGuardedSessionAction(bytes, read_action, read_guard));
}

TEST(SessionActionCodecTest, ASplitInputKeepsTheBodyBehindGuardedAndOrdinaryActions) {
    const SessionAction ordinary{4, Kind::Dig, {1, 2, 3}, 0};
    const SessionAction guarded{5, Kind::SwapCell, {}, 0};
    const auto guard = GuardFor(Kind::SwapCell);
    const Bytes body{3, 9, 9, 9};
    const auto plain = JoinSessionInput(ordinary, body);
    ASSERT_EQ(plain.size(), SessionActionInputBytes(false) + body.size());
    auto split = SplitSessionActionInput(plain);
    EXPECT_TRUE(split.envelope);
    EXPECT_EQ(split.action, ordinary);
    EXPECT_FALSE(split.guard);
    EXPECT_EQ(Bytes(split.body.begin(), split.body.end()), body);

    const auto joined = JoinSessionInput(guarded, guard, body);
    ASSERT_EQ(joined.size(), SessionActionInputBytes(true) + body.size());
    split = SplitSessionActionInput(joined);
    EXPECT_TRUE(split.envelope);
    EXPECT_EQ(split.action, guarded);
    EXPECT_EQ(split.guard, guard);
    EXPECT_EQ(Bytes(split.body.begin(), split.body.end()), body);

    // A guard on a kind that has none, or none on one that needs it, is never sent.
    EXPECT_TRUE(JoinSessionInput(ordinary, guard, body).empty());
    EXPECT_TRUE(JoinSessionInput(guarded, body).empty());
    // A damaged action still owns its bytes: they never turn into a body input.
    auto damaged = joined;
    damaged[1 + 4] = 200; // a kind that does not exist
    split = SplitSessionActionInput(damaged);
    EXPECT_TRUE(split.envelope);
    EXPECT_FALSE(split.action);
    EXPECT_FALSE(split.guard);
    EXPECT_EQ(Bytes(split.body.begin(), split.body.end()), body);
    // Cut inside the guard: all of it is the damaged action, and nothing is body.
    const Bytes cut(joined.begin(), joined.begin() + 1 + kSessionActionBytes + 10);
    split = SplitSessionActionInput(cut);
    EXPECT_TRUE(split.envelope);
    EXPECT_FALSE(split.action);
    EXPECT_TRUE(split.body.empty());
    // A body input and an empty input carry no action.
    EXPECT_FALSE(SplitSessionActionInput(Bytes{3, 1, 2}).envelope);
    EXPECT_FALSE(SplitSessionActionInput({}).envelope);
}

TEST(SessionActionCodecTest, AGuardedActionAndItsBodyFitTheInputLimitToTheByte) {
    const SessionAction action{2, Kind::EjectCell, {}, 0};
    const auto guard = GuardFor(Kind::EjectCell);
    const auto room = Luminumbra::Net::kMaxSessionInputBytes - SessionActionInputBytes(true);
    EXPECT_FALSE(JoinSessionInput(action, guard, Bytes(room, 1)).empty());
    EXPECT_TRUE(JoinSessionInput(action, guard, Bytes(room + 1, 1)).empty());
    EXPECT_EQ(JoinSessionInput(action, guard, Bytes(room, 1)).size(),
              Luminumbra::Net::kMaxSessionInputBytes);
    // The ordinary action leaves more room, by exactly the guard.
    const auto plain_room = Luminumbra::Net::kMaxSessionInputBytes - SessionActionInputBytes(false);
    EXPECT_EQ(plain_room - room, kSessionGuardBytes);
}

TEST(SessionActionCodecTest, IdentitiesInTextAreCanonicalDecimalWithinSixtyFourBits) {
    std::uint64_t value = 77;
    for (const std::uint64_t good : {std::uint64_t{0},
                                     std::uint64_t{1},
                                     std::uint64_t{9007199254740993},
                                     std::numeric_limits<std::uint64_t>::max()}) {
        ASSERT_TRUE(ParseSessionIdentity(FormatSessionIdentity(good), value));
        EXPECT_EQ(value, good) << "beyond what a double holds";
    }
    EXPECT_EQ(FormatSessionIdentity(std::numeric_limits<std::uint64_t>::max()),
              "18446744073709551615");
    for (const char* bad : {"",
                            "01",
                            "00",
                            "+1",
                            "-1",
                            " 1",
                            "1 ",
                            "1.0",
                            "1e3",
                            "0x10",
                            "18446744073709551616",
                            "99999999999999999999",
                            "184467440737095516150",
                            "1\n",
                            "\xd9\xa1\xd9\xa2"}) {
        value = 77;
        EXPECT_FALSE(ParseSessionIdentity(bad, value)) << bad;
        EXPECT_EQ(value, 0u) << "a refused number leaves nothing behind";
    }
}

TEST_F(SessionActionsTest, AGuardedActionIsDecidedOnceInOrderAndNeverFailsATick) {
    const auto guard = GuardFor(Kind::EjectCell);
    const auto send = [&](std::uint32_t sequence, Kind kind, const SessionGuard& with) {
        return JoinSessionInput(SessionAction{sequence, kind, {}, 0}, with, {});
    };
    ASSERT_TRUE(Tick({}, {{1, send(1, Kind::EjectCell, guard)}}));
    ASSERT_NE(players.actions().Find(1), nullptr);
    EXPECT_EQ(Hands(1).last_sequence, 1u);
    EXPECT_EQ(Hands(1).last_kind, Kind::EjectCell);
    const auto decided = Hands(1);
    // The same request again, as inputs repeat, changes nothing: no second try, no new delay.
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Tick({}, {{1, send(1, Kind::EjectCell, guard)}}));
    EXPECT_EQ(Hands(1), decided);
    // An older request that arrives late does nothing either.
    ASSERT_TRUE(Tick({}, {{1, send(1, Kind::CrankCell, GuardFor(Kind::CrankCell))}}));
    EXPECT_EQ(Hands(1), decided);
    // A request after it is decided in order, with the same transport.
    while (session->GetSimulationTickCount() + 1 < Hands(1).ready_tick)
        ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick({}, {{1, send(2, Kind::RepairCell, GuardFor(Kind::RepairCell))}}));
    EXPECT_EQ(Hands(1).last_sequence, 2u);
    EXPECT_EQ(Hands(1).last_kind, Kind::RepairCell);
    // Another player's numbers are its own.
    ASSERT_TRUE(Tick({}, {{2, send(1, Kind::CrankCell, GuardFor(Kind::CrankCell))}}));
    EXPECT_EQ(Hands(2).last_sequence, 1u);
    EXPECT_EQ(Hands(1).last_sequence, 2u);
    // Damaged bytes, a guard on the ordinary envelope and a guarded kind without its guard
    // are all refused without a trace, and the tick goes on.
    const auto before = Hands(1);
    const auto whole = send(3, Kind::EjectCell, guard);
    for (std::size_t size = 1; size < whole.size(); ++size)
        ASSERT_TRUE(Tick({}, {{1, Bytes(whole.data(), whole.data() + size)}})) << size;
    auto unguarded = Input(1, Kind::Dig, Ground(100.0f, 104.0f));
    unguarded[1 + 4] = static_cast<std::uint8_t>(Kind::EjectCell);
    ASSERT_TRUE(Tick({}, {{1, unguarded}}));
    EXPECT_EQ(Hands(1), before);
    // After the last number nothing is decided any more, and the numbers do not wrap.
    const auto last = std::numeric_limits<std::uint32_t>::max();
    while (session->GetSimulationTickCount() + 1 < Hands(1).ready_tick)
        ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick({}, {{1, send(last, Kind::RepairCell, GuardFor(Kind::RepairCell))}}));
    EXPECT_EQ(Hands(1).last_sequence, last);
    const auto closed = Hands(1);
    for (const std::uint32_t wrapped : {1u, 2u, 3u}) {
        while (session->GetSimulationTickCount() + 1 < Hands(1).ready_tick)
            ASSERT_TRUE(Tick());
        ASSERT_TRUE(Tick({}, {{1, send(wrapped, Kind::RepairCell, GuardFor(Kind::RepairCell))}}));
        EXPECT_EQ(Hands(1), closed) << wrapped;
    }
}

class SessionFiresTest : public SessionActionsTest {
protected:
    ~SessionFiresTest() override {
        session.reset(); // it calls into the hearths until then
    }
    void BeforeOpen(GameSession& world) override {
        std::string error;
        if (!hearths.Register(world, error))
            throw std::runtime_error(error);
    }
    static std::uint32_t Subject(std::uint32_t id, HearthAction action) {
        return id | static_cast<std::uint32_t>(action) << 8;
    }
    Hearths hearths;
};

TEST_F(SessionFiresTest, APlayerTendsTheFireInReach) {
    const auto near = Ground(100.0f, 101.5f);
    ASSERT_TRUE(hearths.Place(near, 0, 4).ok());
    const auto at = hearths.Find(1)->Position();
    ASSERT_EQ(Do(1, Kind::TendFire, at, Subject(1, HearthAction::Add)), Result::Done);
    ASSERT_EQ(Do(2, Kind::TendFire, at, Subject(1, HearthAction::Add)), Result::Done);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(hearths.Find(1)->PileLogs(), 2u);
    ASSERT_EQ(Do(1, Kind::TendFire, at, Subject(1, HearthAction::Light)), Result::Done);
    ASSERT_TRUE(Tick());
    EXPECT_NE(Hearths::Rules().StateOf(hearths.Find(1)->bed),
              Luminumbra::Components::FuelBedState::Cold);
    ASSERT_EQ(Do(2, Kind::TendFire, at, Subject(1, HearthAction::PutOut)), Result::Done);
    ASSERT_TRUE(Tick());
    auto after = *hearths.Find(1);
    EXPECT_FALSE(Hearths::Apply(after, HearthAction::PutOut).ok()) << "it is out";
}

TEST_F(SessionFiresTest, AFireOutOfReachOrElsewhereStaysAsItIs) {
    ASSERT_TRUE(hearths.Place(Ground(100.0f, 101.5f), 0, 4).ok());
    ASSERT_TRUE(hearths.Place(Ground(100.0f, 112.0f), 0, 4).ok());
    const auto add = [](std::uint32_t id) {
        return Subject(id, HearthAction::Add);
    };
    const auto near = hearths.Find(1)->Position();
    EXPECT_EQ(Do(1, Kind::TendFire, hearths.Find(2)->Position(), add(2)), Result::TooFar);
    // The aim is in reach, but the hearth with that id stands somewhere else.
    (void)Do(1, Kind::TendFire, near, add(2));
    for (const std::uint32_t bad : {0u, 65u, 1u | 6u << 8, 1u | 1u << 16})
        EXPECT_EQ(Do(1, Kind::TendFire, near, bad), Result::Unsupported) << bad;
    ASSERT_TRUE(Tick());
    EXPECT_EQ(hearths.Find(1)->PileLogs(), 4u);
    EXPECT_EQ(hearths.Find(2)->PileLogs(), 4u);
}

TEST_F(SessionActionsTest, GroundWithinReachIsEditedOnceForEachRequest) {
    const auto near = Ground(100.0f, 104.0f);
    const float before = near.y;
    ASSERT_EQ(Do(1, Kind::Dig, near), Result::Done);
    const float dug = Ground(100.0f, 104.0f).y;
    EXPECT_LT(dug, before - 1.0f);
    // Inputs repeat an action until its answer is seen.
    const auto decided = Hands(1);
    const auto repeated = JoinSessionInput(
        SessionAction{sequences[1],
                      Kind::Dig,
                      Luminumbra::TestSupport::Value(SessionActionAim(Ground(100.0f, 104.0f))),
                      0},
        {});
    for (int i = 0; i < 20; ++i)
        ASSERT_TRUE(Tick({}, {{1, repeated}}));
    EXPECT_EQ(Hands(1), decided);
    EXPECT_FLOAT_EQ(Ground(100.0f, 104.0f).y, dug);
    ASSERT_EQ(Do(1, Kind::Fill, near), Result::Done);
    EXPECT_GT(Ground(100.0f, 104.0f).y, dug + 1.0f);

    const auto far = Ground(100.0f, 112.0f);
    EXPECT_EQ(Do(1, Kind::Dig, far), Result::TooFar);
    EXPECT_FLOAT_EQ(Ground(100.0f, 112.0f).y, far.y);
    EXPECT_EQ(Do(1, Kind::Fill, Ground(102.0f, 101.0f)), Result::Occupied);
}

// The action ray starts at the eye of the race the player began as, on the host and on every
// guest alike, so what a player can reach is what its view shows. Red: every player reached from
// the one height of before and a lower eye changed nothing.
TEST_F(SessionActionsTest, ThePlayersRaceDecidesWhereItsReachStarts) {
    auto races = std::make_shared<luminumbra::game::RaceBodies>();
    std::vector<std::string> errors;
    ASSERT_TRUE(races->Parse(
        R"({"schema":"luminumbra.race_bodies.v1","races":{"tall":{"selectable":true,"eye_height_mm":1000}}})",
        errors));
    players.SetRaces(races);
    EXPECT_EQ(players.Admit("tall"), "tall");
    EXPECT_EQ(players.Admit("other"), "tall") << "not a race: the first one that can be begun as";
    EXPECT_FLOAT_EQ(players.actions().EyeHeight("tall"), 1.0f);
    EXPECT_FLOAT_EQ(players.actions().EyeHeight(""), 1.7f);
    EXPECT_FLOAT_EQ(players.actions().EyeHeight("unknown"), 1.7f);

    const auto arrive = [&](std::uint64_t player, float x, std::string character) {
        const auto eye = Support::StandingEye(*session, x, 100.0f);
        ASSERT_TRUE(Tick({{Luminumbra::Net::SessionEventKind::Activate,
                           player,
                           1,
                           Luminumbra::World::EncodeSessionSpawn(
                               {.body = Luminumbra::World::SessionBodyKey(player),
                                .anchor = eye,
                                .character = std::move(character)})}}));
        for (int i = 0; i < 10; ++i)
            ASSERT_TRUE(Tick());
    };
    ASSERT_NO_FATAL_FAILURE(arrive(3, 110.0f, "tall"));
    ASSERT_NO_FATAL_FAILURE(arrive(4, 118.0f, ""));
    ASSERT_NE(players.roster().Find(3), nullptr);
    EXPECT_EQ(players.roster().Find(3)->character, "tall");
    EXPECT_TRUE(players.roster().Find(4)->character.empty());

    // The first ground, going forward, that the default eye cannot reach and the low eye can.
    const float reach = SessionActionReach(Kind::Dig);
    const auto edge = [&](std::uint64_t player) {
        const auto feet = avatars.at(players.roster().Find(player)->avatar).position;
        for (float z = feet.z; z < feet.z + 2.0f * reach; z += 0.05f) {
            const auto aim = Ground(feet.x, z);
            // The eye sits a little ahead of the body: both races look along +z at the start.
            constexpr float kAhead = 0.09f;
            const float high = glm::distance(feet + Vec3(0.0f, 1.7f, kAhead), aim);
            const float low = glm::distance(feet + Vec3(0.0f, 1.0f, kAhead), aim);
            if (high > reach + 0.02f && low < reach - 0.02f)
                return aim;
        }
        throw std::runtime_error("The ground has no such place");
    };
    EXPECT_EQ(Do(3, Kind::Dig, edge(3)), Result::Done);
    EXPECT_EQ(Do(4, Kind::Dig, edge(4)), Result::TooFar);
}

// The ray starts at the eye that the stance and the pitch settle into, on the host and on every
// guest alike: a player that crouches, crawls or looks down is measured from where its view is
// and not from the standing height. Red: the ray stayed at the standing eye of the race, so a
// crawling player reached as far as a standing one.
TEST_F(SessionActionsTest, TheRayStartsAtTheEyeOfTheStanceAndPitchOnTheHostAndAGuest) {
    auto races = std::make_shared<luminumbra::game::RaceBodies>();
    std::vector<std::string> errors;
    ASSERT_TRUE(races->Parse(
        R"({"schema":"luminumbra.race_bodies.v1","races":{"low":{"selectable":true,
"eye_height_mm":1500,"view_forward_mm":100,"stance_eye_mm":[1500,958,337],
"stance_forward_mm":[100,533,346],"view_forward_by_pitch":[[0,100],[-45,120],[-90,370]]}}})",
        errors));
    players.SetRaces(races);
    ASSERT_TRUE(Tick({{Luminumbra::Net::SessionEventKind::Activate,
                       3,
                       1,
                       Luminumbra::World::EncodeSessionSpawn(
                           {.body = Luminumbra::World::SessionBodyKey(3),
                            .anchor = Support::StandingEye(*session, 112.0f, 100.0f),
                            .character = "low"})}}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Tick());
    auto* entry = session->BodyRoster().Find(Luminumbra::World::SessionBodyKey(3));
    ASSERT_NE(entry, nullptr);
    const auto* race = &races->Find("low");
    // A throw changes nothing when it is refused for its hands, so it can be asked again and
    // again: the answer tells the reach alone.
    const float reach = SessionActionReach(Kind::Throw);
    const auto edges = [&](std::uint8_t posture, std::int32_t pitch) {
        auto state = entry->ledger.state();
        state.posture = posture;
        state.pitch = pitch;
        entry->ledger = luminumbra::body::IntentLedger(state);
        const auto eye = luminumbra::game::SettleEye(race, state);
        // The nearest ground ahead that is out of reach, and the last one that is in.
        const float feet_x = static_cast<float>(state.position_mm[0]) * 0.001f;
        const float feet_z = static_cast<float>(state.position_mm[2]) * 0.001f;
        std::optional<float> inside, outside;
        for (float z = feet_z + 1.0f; z < feet_z + 16.0f; z += 0.02f) {
            const auto aim = Ground(feet_x, z);
            const auto at = Luminumbra::TestSupport::Value(SessionActionAim(aim));
            const bool in = luminumbra::game::Reaches(
                eye, at, static_cast<std::int64_t>(std::lround(reach * 1000.0f)));
            if (in)
                inside = z;
            else if (inside && !outside)
                outside = z;
        }
        return std::pair{inside, outside};
    };
    std::vector<float> edge_of_each;
    for (const int stance : {0, 1, 2}) {
        const auto posture = static_cast<std::uint8_t>(stance);
        for (const auto pitch : {0, -45 * 256, -luminumbra::body::kPitchMax}) {
            const auto [inside, outside] = edges(posture, pitch);
            ASSERT_TRUE(inside.has_value() && outside.has_value()) << int{posture} << " " << pitch;
            const auto feet_x = static_cast<float>(entry->ledger.state().position_mm[0]) * 0.001f;
            // Aim just inside and just beyond the settled reach. The host decides alike for
            // each: a guest runs the same body and table and has the same answer.
            const auto near = Ground(feet_x, Luminumbra::TestSupport::Value(inside));
            const auto far = Ground(feet_x, Luminumbra::TestSupport::Value(outside));
            EXPECT_EQ(Do(3, Kind::Throw, near), Result::NothingHeld)
                << int{posture} << " " << pitch;
            EXPECT_EQ(Do(3, Kind::Throw, far), Result::TooFar) << int{posture} << " " << pitch;
            edge_of_each.push_back(Luminumbra::TestSupport::Value(inside));
            // The tick that ran the action did not move the body out of its stance.
            EXPECT_EQ(entry->ledger.state().posture, posture);
        }
    }
    // Each stance reaches its own ground: not all nine stop where the standing eye does.
    std::ranges::sort(edge_of_each);
    EXPECT_GT(edge_of_each.back() - edge_of_each.front(), 0.2f);
}

TEST_F(SessionActionsTest, APlayerThatAsksTooFastIsRefusedAndNobodyElseIs) {
    const auto at = Ground(101.0f, 104.0f);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Kind::Dig, at)}}));
    ASSERT_EQ(Hands(1).last_result, Result::Done);
    const auto ready = Hands(1).ready_tick;
    // The same hole again would change nothing, so the other player digs beside it.
    ASSERT_TRUE(
        Tick({}, {{1, Input(1, Kind::Dig, at)}, {2, Input(2, Kind::Dig, Ground(103.0f, 103.0f))}}));
    EXPECT_EQ(Hands(1).last_result, Result::TooSoon);
    EXPECT_EQ(Hands(1).ready_tick, ready) << "asking early does not cost more";
    EXPECT_EQ(Hands(2).last_result, Result::Done);
    // A refusal for another reason takes the same time as a success.
    EXPECT_EQ(Do(1, Kind::Dig, Ground(100.0f, 130.0f)), Result::TooFar);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Kind::Dig, at)}}));
    EXPECT_EQ(Hands(1).last_result, Result::TooSoon);
}

TEST_F(SessionActionsTest, PlantsAreSownTendedAndHarvested) {
    const auto wheat = luminumbra::foliage::SpeciesId16("test_wheat");
    // Open ground within reach of both players.
    const auto& world = *session->GetWorldSystem();
    const auto clearing = luminumbra::foliage::WildTreeClearing(world);
    auto at = Ground(100.0f, 103.0f);
    for (const float z : {103.0f, 97.0f, 102.0f, 98.0f})
        for (const float x : {100.0f, 101.0f, 102.0f})
            if (luminumbra::foliage::WildTreeInReach(world, clearing, at))
                at = Ground(x, z);
    ASSERT_FALSE(luminumbra::foliage::WildTreeInReach(world, clearing, at));
    EXPECT_EQ(Do(1, Kind::Water, at), Result::NothingThere);
    EXPECT_EQ(Do(1, Kind::Plant, at, wheat + 1u), Result::Unsupported);
    EXPECT_EQ(Do(1, Kind::Plant, at, wheat + 0x10000u), Result::Unsupported);
    const auto before = Plants();
    ASSERT_EQ(Do(1, Kind::Plant, at, wheat), Result::Done);
    EXPECT_EQ(Plants(), before + 1);
    EXPECT_EQ(Hands(1).seeds, 4u);
    EXPECT_EQ(Do(2, Kind::Water, at), Result::Done) << "gardens are shared";
    EXPECT_EQ(Do(1, Kind::Fertilize, at), Result::Done);
    EXPECT_EQ(Do(1, Kind::Harvest, at), Result::NotRipe);
    EXPECT_EQ(Hands(1).harvests, 0u);
    Ripen();
    ASSERT_EQ(Do(1, Kind::Harvest, at), Result::Done);
    EXPECT_GT(Hands(1).seeds, 4u);
    EXPECT_EQ(Hands(1).harvests, 1u);
    while (Hands(1).seeds > 0)
        ASSERT_EQ(Do(1, Kind::Plant, at, wheat), Result::Done);
    EXPECT_EQ(Do(1, Kind::Plant, at, wheat), Result::NoSeeds);
}

TEST_F(SessionActionsTest, ItemsHaveOneOwnerAtATime) {
    const auto at = Ground(101.0f, 102.0f);
    std::vector<std::uint64_t> ids;
    for (int i = 0; i < 5; ++i)
        ids.push_back(Drop(at));
    ASSERT_TRUE(std::ranges::all_of(ids, [](auto id) { return id != 0; }));
    const auto lying = [&](std::uint64_t id) {
        return session->GetGroundObjects().find(id) != nullptr;
    };
    EXPECT_EQ(Do(1, Kind::Throw, at), Result::NothingHeld);
    EXPECT_EQ(Do(1, Kind::Equip, at, 1), Result::NothingHeld);
    EXPECT_EQ(Do(1, Kind::Equip, at, 4), Result::Unsupported);
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    ASSERT_TRUE(Hands(2).items[0]);
    EXPECT_EQ(Luminumbra::TestSupport::Value(Hands(2).items[0]).id, ids[0]);
    EXPECT_FALSE(lying(ids[0]));
    for (int i = 1; i < 5; ++i)
        ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done) << i;
    EXPECT_EQ(Luminumbra::TestSupport::Value(Hands(1).items[0]).id, ids[1])
        << "the lowest id comes first";
    EXPECT_EQ(Do(1, Kind::PickUp, at), Result::HandsFull);
    EXPECT_EQ(Do(2, Kind::PickUp, at), Result::NothingThere);

    ASSERT_EQ(Do(1, Kind::Equip, at, 2), Result::Done);
    EXPECT_EQ(Do(1, Kind::Throw, Ground(100.0f, 115.0f)), Result::TooFar);
    ASSERT_TRUE(Hands(1).items[2]) << "a refused throw keeps the item";
    const auto landing = Ground(100.0f, 106.0f);
    const auto thrown = Luminumbra::TestSupport::Value(Hands(1).items[2]).id;
    ASSERT_EQ(Do(1, Kind::Throw, landing), Result::Done);
    EXPECT_FALSE(Hands(1).items[2]);
    EXPECT_FALSE(lying(thrown)) << "it flies first";
    ASSERT_NO_FATAL_FAILURE(UntilLanded());
    ASSERT_TRUE(lying(thrown));
    EXPECT_NEAR(static_cast<double>(session->GetGroundObjects().find(thrown)->z_mm), 106000, 700);
    EXPECT_EQ(Do(1, Kind::Throw, landing), Result::NothingHeld) << "nothing is thrown twice";
    // Both reach for the one item in the same tick.
    const auto last = Drop(at);
    for (int i = 0; i < 20; ++i)
        ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick({}, {{1, Input(1, Kind::PickUp, at)}, {2, Input(2, Kind::PickUp, at)}}));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    EXPECT_EQ(Hands(2).last_result, Result::NothingThere);
    EXPECT_FALSE(lying(last));
}

TEST_F(SessionActionsTest, AThrownItemFliesInAnArcAndLandsWhereItWasAimed) {
    const auto at = Ground(101.0f, 102.0f);
    const auto id = Drop(at);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    ASSERT_EQ(players.actions().deeds().size(), 1u);
    EXPECT_EQ(players.actions().deeds()[0].kind, Kind::PickUp);
    EXPECT_EQ(players.actions().deeds()[0].item, id);

    const auto aim = Ground(100.0f, 107.0f);
    ASSERT_EQ(Do(1, Kind::Throw, aim), Result::Done);
    ASSERT_EQ(Thrown().items().size(), 1u);
    ASSERT_EQ(players.actions().deeds().size(), 1u);
    EXPECT_FALSE(players.actions().deeds()[0].landed);
    auto last = Thrown().items()[0].item;
    EXPECT_LT(last.z_mm, 102000) << "it starts at the player";
    int ticks = 0;
    std::optional<SessionDeed> landing;
    for (; ticks < 90 && !landing; ++ticks) {
        ASSERT_TRUE(Tick());
        if (const auto& thrown = Thrown().items(); !thrown.empty()) {
            EXPECT_GE(thrown[0].item.z_mm, last.z_mm);
            EXPECT_LE(thrown[0].item.z_mm - last.z_mm, 500) << "no jumps";
            last = thrown[0].item;
        }
        if (!Thrown().landed().empty())
            landing = Thrown().landed().back();
    }
    EXPECT_GE(ticks, 8);
    ASSERT_TRUE(landing);
    const auto deed = Luminumbra::TestSupport::Value(landing);
    EXPECT_TRUE(deed.landed);
    EXPECT_EQ(deed.tick, session->GetSimulationTickCount());
    EXPECT_EQ(deed.player, 1u);
    EXPECT_EQ(deed.item, id);
    const auto* lying = session->GetGroundObjects().find(id);
    ASSERT_NE(lying, nullptr);
    EXPECT_NEAR(static_cast<double>(lying->x_mm), 100000, 700);
    EXPECT_NEAR(static_cast<double>(lying->z_mm), 107000, 700);
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(players.actions().deeds().empty()) << "a deed is news for one tick";
    EXPECT_EQ(Thrown().landed().size(), 1u) << "it comes down once";
}

TEST_F(SessionActionsTest, AThrowGoesOnInACheckpointAndDamagedFlightsAreRefused) {
    const auto items = Support::StatefulItems();
    session->SetItems(items);
    const auto made = session->GetSimulationTickCount();
    const auto at = Ground(101.0f, 102.0f);
    const auto id = session->SpawnGroundObject(luminumbra::game::ItemTypeId("berries"), at, 0, 0);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto carried = Support::Value(Hands(1).items.front());
    EXPECT_EQ(carried.state.made_tick, made);
    ASSERT_EQ(Do(1, Kind::Throw, Ground(100.0f, 107.0f)), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_EQ(Thrown().items().size(), 1u);
    EXPECT_EQ(Thrown().items().front().item.state.made_tick, made);

    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto guest = Support::SessionBodyWorld(root.root_string(), jobs, joined, Species());
    guest->SetItems(items);
    auto copy = RuntimeCheckpoint::Restore(checkpoint, std::move(guest), root.path(), report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_EQ(copy->session().Thrown()->items().size(), 1u);
    EXPECT_EQ(copy->session().Thrown()->items().front().item.state.made_tick, made);
    for (int i = 0; i < 60; ++i) {
        const auto record = Next();
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        const auto hash = players.Hash(*session);
        ASSERT_TRUE(hash);
        ASSERT_EQ(joined.Hash(copy->session()), hash) << i;
    }
    EXPECT_TRUE(copy->session().Thrown()->items().empty());
    const auto* landed = copy->session().GetGroundObjects().find(id);
    ASSERT_NE(landed, nullptr);
    EXPECT_EQ(landed->state.made_tick, made);
    EXPECT_EQ(copy->session().GetGroundObjects().size(), session->GetGroundObjects().size());
}

TEST_F(SessionActionsTest, FlightsThatNoThrowMakesAreRefused) {
    ThrownItems flights;
    GroundObject item;
    item.id = 5;
    item.type = 7;
    item.x_mm = 100000;
    item.y_mm = 90000;
    item.z_mm = 100000;
    ASSERT_TRUE(flights.Throw(1, item, {101000, 90000, 103000}));
    EXPECT_FALSE(flights.Throw(1, item, {900000, 90000, 103000})) << "too far for any arm";
    EXPECT_FALSE(flights.Throw(1, item, {101000, 90000, 103000})) << "one item flies once";
    EXPECT_FALSE(flights.Launch(0, item, {})) << "nobody threw it";

    const auto codec = flights.Codec();
    const entt::registry nobody;
    entt::registry entities;
    std::vector<ComponentRecord> good;
    ASSERT_TRUE(codec.encode(&flights, nobody, good));
    ASSERT_EQ(good.size(), 1u);
    const auto allowed = [&](const ComponentRecord& record) {
        std::string reason;
        return codec.validate(std::span(&record, 1), reason);
    };
    ASSERT_TRUE(allowed(good[0]));
    ThrownItems copy;
    codec.decode(&copy, entities, good);
    std::vector<ComponentRecord> again;
    ASSERT_TRUE(codec.encode(&copy, nobody, again));
    EXPECT_EQ(again, good);

    const auto& bytes = good[0].bytes;
    for (std::size_t size = 0; size < bytes.size(); ++size)
        EXPECT_FALSE(allowed({5, bytes.substr(0, size)})) << size;
    EXPECT_FALSE(allowed({5, bytes + '\0'}));
    EXPECT_FALSE(allowed({6, bytes})) << "a record of another item";
    auto fast = bytes;
    fast[bytes.size() - 3] = 127; // the highest byte of the last speed
    EXPECT_FALSE(allowed({5, fast}));
    auto old = bytes;
    old.back() = 127; // the highest byte of its age
    EXPECT_FALSE(allowed({5, old}));

    // In any order of throwing, the same items make the same state.
    for (item.id = 1000; flights.items().size() < ThrownItems::kMaxItems; --item.id)
        ASSERT_TRUE(flights.Throw(1, item, {101000, 90000, 103000}));
    EXPECT_TRUE(std::ranges::is_sorted(
        flights.items(), {}, [](const ThrownItem& thrown) { return thrown.item.id; }));
    EXPECT_FALSE(flights.Throw(1, item, {101000, 90000, 103000}));
}

TEST_F(SessionActionsTest, APlayerThatLeavesPutsItsItemsDown) {
    const auto id = Drop(Ground(101.0f, 102.0f));
    ASSERT_EQ(Do(1, Kind::PickUp, Ground(101.0f, 102.0f)), Result::Done);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    EXPECT_NE(players.actions().Find(1), nullptr) << "a lost link keeps them";
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_EQ(players.actions().Find(1), nullptr);
    ASSERT_NE(session->GetGroundObjects().find(id), nullptr);
}

// The numbers are sent and saved, so each deed keeps its own.
TEST(SessionActionKinds, EveryNumberFromDiggingToThePackIsKnown) {
    // Each number of the wire, by the table. A branch that adds a deed adds its numbers here.
    const auto in = [](int number, std::initializer_list<std::pair<int, int>> spans) {
        return std::ranges::any_of(
            spans, [&](const auto& span) { return number >= span.first && number <= span.second; });
    };
    for (int number = 0; number <= 255; ++number)
        EXPECT_EQ(KnownSessionAction(static_cast<std::uint8_t>(number)),
                  in(number, {{1, 31}, {32, 33}}))
            << number;
    EXPECT_EQ(static_cast<int>(Kind::InstallCell), 26);
    EXPECT_EQ(static_cast<int>(Kind::CrankCell), 31);
    for (std::uint8_t kind = 1; kind <= 25; ++kind)
        EXPECT_FALSE(GuardedSessionAction(Kind{kind})) << "the old numbers need no guard";
    for (std::uint8_t kind = 26; kind <= 31; ++kind)
        EXPECT_TRUE(GuardedSessionAction(Kind{kind})) << int{kind};
    EXPECT_FALSE(GuardedSessionAction(Kind::MakeItem));
    EXPECT_FALSE(GuardedSessionAction(Kind::RepairItem));
    EXPECT_EQ(static_cast<int>(Kind::MakeItem), 32);
    EXPECT_EQ(static_cast<int>(Kind::RepairItem), 33);
    EXPECT_EQ(static_cast<int>(Result::Stale), 20);
    EXPECT_EQ(static_cast<int>(Result::Contested), 24);
    EXPECT_EQ(static_cast<int>(Result::Missing), 30);
    EXPECT_EQ(static_cast<int>(Result::NeedsTool), 31);
    EXPECT_EQ(static_cast<int>(Result::NeedsFire), 32);
    EXPECT_EQ(static_cast<int>(Result::Whole), 33);
    for (int number = 0; number <= 255; ++number)
        EXPECT_EQ(KnownSessionResult(static_cast<std::uint8_t>(number)),
                  in(number, {{0, 24}, {30, 33}}))
            << number;
    EXPECT_EQ(static_cast<int>(Kind::TendFire), 11);
    EXPECT_EQ(static_cast<int>(Kind::Eat), 12);
    EXPECT_EQ(static_cast<int>(Kind::OpenContainer), 13);
    EXPECT_EQ(static_cast<int>(Kind::PutIn), 16);
    EXPECT_EQ(static_cast<int>(Kind::TakeToPack), 17);
    EXPECT_EQ(static_cast<int>(Kind::EatFromPack), 23);
    EXPECT_EQ(static_cast<int>(Kind::ChooseDeathCost), 24);
    EXPECT_EQ(static_cast<int>(Kind::Watch), 25);
    EXPECT_EQ(static_cast<int>(Result::NotFood), 13);
    EXPECT_EQ(static_cast<int>(Result::NotOpen), 14);
    EXPECT_EQ(static_cast<int>(Result::NotHungry), 17);
    EXPECT_EQ(static_cast<int>(Result::Spoiled), 18);
    EXPECT_EQ(static_cast<int>(Result::Down), 19);
}

// Making, mending and a tool in the pack, asked by a player who is a guest of the host.
class SessionToolsTest : public SessionActionsTest {
protected:
    void BeforeOpen(GameSession& world) override {
        std::string error;
        static const auto items = [] {
            std::string read_error;
            auto read = luminumbra::game::ItemCatalogue::Installed(
                Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), read_error);
            if (!read)
                throw std::runtime_error("Items: " + read_error);
            return read;
        }();
        world.SetItems(items);
        if (!world.RegisterPlayModules(error))
            throw std::runtime_error(error);
    }
    BodyPacks& Packs() const {
        return *session->Packs();
    }
    void Put(std::uint64_t player,
             std::size_t slot,
             const char* item,
             std::uint32_t count,
             std::uint8_t condition = 100) {
        auto pack = Packs().Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count, {}};
        pack.slots[slot].state.condition = condition;
        ASSERT_TRUE(Packs().Set(SessionBodyKey(player).id, pack));
    }
    std::uint32_t Recipe(std::string_view id) const {
        const auto recipes = session->Items()->Making()->Recipes();
        for (std::size_t i = 0; i < recipes.size(); ++i)
            if (recipes[i].id == id)
                return static_cast<std::uint32_t>(i);
        throw std::runtime_error("No recipe");
    }
    std::uint64_t Wait(std::uint64_t player) const {
        return Hands(player).ready_tick;
    }
};

TEST_F(SessionToolsTest, EveryPlayerMakesAndMendsInThePack) {
    const auto aim = Ground(100.0f, 104.0f);
    for (const std::uint64_t player : {std::uint64_t{1}, std::uint64_t{2}}) {
        ASSERT_NO_FATAL_FAILURE(Put(player, 0, "stone", 1));
        ASSERT_NO_FATAL_FAILURE(Put(player, 1, "stick", 1));
        ASSERT_NO_FATAL_FAILURE(Put(player, 2, "fibre", 1));
        EXPECT_EQ(Do(player,
                     Kind::MakeItem,
                     aim,
                     PackSubject({PackAct::Make, 0, 0, Recipe("make-hatchet")})),
                  Result::Missing)
            << "a hatchet takes two sticks and two lengths of fibre";
        ASSERT_EQ(Do(player,
                     Kind::MakeItem,
                     aim,
                     PackSubject({PackAct::Make, 0, 0, Recipe("make-knife")})),
                  Result::Done)
            << player;
        const auto busy = Wait(player) - session->GetSimulationTickCount();
        EXPECT_GE(busy, 80u) << "making takes its time";
        const auto pack = Packs().Of(SessionBodyKey(player).id);
        std::uint32_t knives = 0, others = 0;
        for (const auto& stack : pack.slots) {
            knives += stack.item_id == "knife" ? stack.count : 0u;
            others += !stack.empty() && stack.item_id != "knife" ? stack.count : 0u;
        }
        EXPECT_EQ(knives, 1u);
        EXPECT_EQ(others, 0u) << "exactly the inputs are gone";

        ASSERT_NO_FATAL_FAILURE(Put(player, 0, "knife", 1, 30));
        ASSERT_NO_FATAL_FAILURE(Put(player, 1, "stone", 1));
        ASSERT_EQ(Do(player,
                     Kind::RepairItem,
                     aim,
                     PackSubject({PackAct::Repair, 0, 0, ContainerItemTag("knife")})),
                  Result::Done);
        EXPECT_GT(Packs().Of(SessionBodyKey(player).id).slots[0].state.condition, 30);
        EXPECT_TRUE(Packs().Of(SessionBodyKey(player).id).slots[1].empty());
    }
}

TEST_F(SessionToolsTest, ADiggingToolIsQuickerWearsAndStaysWhenWornOut) {
    const auto ready = [&](std::uint64_t player) {
        return Wait(player) - session->GetSimulationTickCount();
    };
    for (const std::uint64_t player : {std::uint64_t{1}, std::uint64_t{2}}) {
        // Use three mutually non-overlapping ground points (> 3 m dig radius apart and
        // away from both players, well within the 7 m terrain reach).
        const float px = player == 1 ? 100.0f : 102.0f;
        const float side = player == 1 ? -1.0f : 1.0f;
        ASSERT_EQ(Do(player, Kind::Dig, Ground(px + side * 4.0f, 100.0f)), Result::Done);
        const auto bare = ready(player);
        ASSERT_NO_FATAL_FAILURE(Put(player, 0, "digging_stick", 1));
        ASSERT_EQ(Do(player, Kind::Dig, Ground(px + side * 2.5f, 103.0f)), Result::Done);
        const auto quick = ready(player);
        EXPECT_LT(quick, bare) << "a new digging stick is quicker than hands";
        const auto worn = Packs().Of(SessionBodyKey(player).id).slots[0];
        EXPECT_LT(worn.state.condition, 100) << "the stick wore";

        ASSERT_NO_FATAL_FAILURE(Put(player, 0, "digging_stick", 1, 0));
        ASSERT_EQ(Do(player, Kind::Dig, Ground(px + side * 2.5f, 97.0f)), Result::Done);
        EXPECT_EQ(ready(player), bare) << "worn out, no better than hands";
        EXPECT_EQ(Packs().Of(SessionBodyKey(player).id).slots[0].item_id, "digging_stick")
            << "and still there";
    }
}

// The busy tick is the player's ready tick: saved with the players, hashed with them. A world
// that goes on from a checkpoint in the middle of a make is as busy as the one that made it.
TEST_F(SessionToolsTest, ACheckpointInTheMiddleOfAMakeKeepsThePlayerBusy) {
    const auto aim = Ground(100.0f, 104.0f);
    const auto make = PackSubject({PackAct::Make, 0, 0, Recipe("make-knife")});
    ASSERT_NO_FATAL_FAILURE(Put(1, 0, "stone", 2));
    ASSERT_NO_FATAL_FAILURE(Put(1, 1, "stick", 2));
    ASSERT_NO_FATAL_FAILURE(Put(1, 2, "fibre", 2));
    ASSERT_EQ(Do(1, Kind::MakeItem, aim, make), Result::Done);
    const auto free_at = Wait(1);
    ASSERT_GT(free_at, session->GetSimulationTickCount() + 60);
    for (int i = 0; i < 20; ++i)
        ASSERT_TRUE(Tick());

    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(
        checkpoint,
        Support::SessionBodyWorld(root.root_string(),
                                  jobs,
                                  joined,
                                  Species(),
                                  [this](GameSession& world) { BeforeOpen(world); }),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session));
    ASSERT_EQ(joined.actions().Find(1)->ready_tick, free_at) << "the busy tick is in the save";

    const auto knives = [](GameSession& world) {
        std::uint32_t count = 0;
        for (const auto& stack : world.Packs()->Of(SessionBodyKey(1).id).slots)
            count += stack.item_id == "knife" ? stack.count : 0u;
        return count;
    };
    const auto both = [&](std::vector<SessionInput> inputs) {
        const auto record = Next({}, std::move(inputs));
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
        ASSERT_EQ(copy->session().Packs()->Of(SessionBodyKey(1).id),
                  session->Packs()->Of(SessionBodyKey(1).id))
            << record.tick;
    };
    // Asked again too soon, both answer with the pause and use up nothing.
    ASSERT_NO_FATAL_FAILURE(both({{1, Input(1, Kind::MakeItem, aim, make)}}));
    EXPECT_EQ(Hands(1).last_result, Result::TooSoon);
    EXPECT_EQ(joined.actions().Find(1)->last_result, Result::TooSoon);
    EXPECT_EQ(knives(*session), 1u);
    EXPECT_EQ(knives(copy->session()), 1u);
    while (session->GetSimulationTickCount() + 1 < free_at)
        ASSERT_NO_FATAL_FAILURE(both({}));
    ASSERT_NO_FATAL_FAILURE(both({{1, Input(1, Kind::MakeItem, aim, make)}}));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    EXPECT_EQ(joined.actions().Find(1)->last_result, Result::Done);
    EXPECT_EQ(knives(*session), 2u);
    EXPECT_EQ(knives(copy->session()), 2u);
}

// The way to a first tool, only through what a player can ask for: a chest of a ruin holds a
// log and a stone, the player has empty hands, and every step is an action of the session.
// The chest holds the least that its loot gives and still lets a tool be made (one log,
// one stone).
class SessionFirstToolTest : public SessionToolsTest {
protected:
    using Counts = std::map<std::string, std::uint32_t>;
    Vec3 chest_at{};
    std::uint32_t chest = 0;

    void FillTheChest() {
        chest_at = Ground(100.0f, 101.5f);
        auto& boxes = *session->PlacedContainers();
        chest = boxes.Place("ruin_chest", Support::Value(SessionActionAim(chest_at)), 0);
        ASSERT_NE(chest, 0u);
        auto& state = const_cast<Luminumbra::Containers::ContainerComponent&>(
            *boxes.StateOf(*boxes.Find(chest)));
        state.store.slots[0] = {"log", 1, {}};
        state.store.slots[1] = {"stone", 1, {}};
    }
    Counts InPack(std::uint64_t player) const {
        Counts counts;
        for (const auto& stack : Packs().Of(SessionBodyKey(player).id).slots)
            if (!stack.empty())
                counts[stack.item_id] += stack.count;
        return counts;
    }
    Result Ask(std::string_view recipe) {
        return Do(1, Kind::MakeItem, chest_at, PackSubject({PackAct::Make, 0, 0, Recipe(recipe)}));
    }
    void TakeEverythingFromTheChest() {
        ASSERT_EQ(session->HeldItemOf(SessionBodyKey(1)), nullptr) << "empty hands";
        ASSERT_TRUE(InPack(1).empty());
        ASSERT_EQ(
            Do(1, Kind::OpenContainer, chest_at, ContainerSubject({ContainerAct::Open, chest})),
            Result::Done);
        for (int i = 0; i < 12; ++i)
            ASSERT_TRUE(Tick());
        ASSERT_EQ(Do(1, Kind::TakeAll, chest_at, ContainerSubject({ContainerAct::TakeAll, chest})),
                  Result::Done);
        ASSERT_EQ(InPack(1), (Counts{{"log", 1}, {"stone", 1}}));
    }
    // One log is broken into three sticks, one of them is peeled into two strips of bark and
    // the strips are twisted into three lengths of fibre: two sticks and the fibre are left.
    void FromTheLogToFibre() {
        ASSERT_EQ(Ask("break-log"), Result::Done);
        ASSERT_EQ(InPack(1), (Counts{{"stick", 3}, {"stone", 1}}));
        ASSERT_EQ(Ask("peel-stick"), Result::Done);
        ASSERT_EQ(InPack(1), (Counts{{"bark_strip", 2}, {"stick", 2}, {"stone", 1}}));
        ASSERT_EQ(Ask("twist-fibre"), Result::Done);
        ASSERT_EQ(InPack(1), (Counts{{"fibre", 3}, {"stick", 2}, {"stone", 1}}));
    }
};

TEST_F(SessionFirstToolTest, OneLogFromAChestIsEnoughForAKnifeAndPeelingWithItIsQuicker) {
    ASSERT_NO_FATAL_FAILURE(FillTheChest());
    ASSERT_NO_FATAL_FAILURE(TakeEverythingFromTheChest());
    ASSERT_NO_FATAL_FAILURE(FromTheLogToFibre());
    ASSERT_EQ(Ask("make-knife"), Result::Done);
    EXPECT_EQ(InPack(1), (Counts{{"fibre", 2}, {"knife", 1}, {"stick", 1}}));

    // The knife is a tool that the quicker way needs, and it wears.
    const auto before = Packs().Of(SessionBodyKey(1).id);
    ASSERT_EQ(Ask("peel-stick-with-knife"), Result::Done);
    const auto quick = Wait(1) - session->GetSimulationTickCount();
    EXPECT_EQ(InPack(1), (Counts{{"bark_strip", 2}, {"fibre", 2}, {"knife", 1}}));
    std::uint32_t before_condition = 0, after_condition = 0;
    for (const auto& stack : before.slots)
        before_condition += stack.item_id == "knife" ? stack.state.condition : 0u;
    for (const auto& stack : Packs().Of(SessionBodyKey(1).id).slots)
        after_condition += stack.item_id == "knife" ? stack.state.condition : 0u;
    EXPECT_LT(after_condition, before_condition);
    ASSERT_NO_FATAL_FAILURE(Put(1, 5, "stick", 1));
    ASSERT_EQ(Ask("peel-stick"), Result::Done);
    const auto by_hand = Wait(1) - session->GetSimulationTickCount();
    EXPECT_LT(quick, by_hand);
}

TEST_F(SessionFirstToolTest, OneLogFromAChestIsEnoughForAHatchet) {
    ASSERT_NO_FATAL_FAILURE(FillTheChest());
    ASSERT_NO_FATAL_FAILURE(TakeEverythingFromTheChest());
    ASSERT_NO_FATAL_FAILURE(FromTheLogToFibre());
    ASSERT_EQ(Ask("make-hatchet"), Result::Done);
    EXPECT_EQ(InPack(1), (Counts{{"fibre", 1}, {"hatchet", 1}}));
}

// A swing is body input, see test/common/LiveCombat_test.cpp. The old request must not push too.
TEST_F(SessionActionsTest, TheOldStrikeDoesNothing) {
    const auto body = [&] {
        return session->BodyRoster()
            .Find(Luminumbra::World::SessionBodyKey(2))
            ->ledger.state()
            .position_mm;
    };
    const auto before = body();
    ASSERT_EQ(Do(1, Kind::Strike, avatars[1].position + Vec3(0.0f, 1.0f, 0.0f)),
              Result::Unsupported);
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Tick());
    EXPECT_LE(std::abs(body()[0] - before[0]), 20);
}

TEST_F(SessionActionsTest, ADamagedActionDoesNothingAndNeverFailsATick) {
    const auto at = Ground(100.0f, 104.0f);
    const auto good = Input(1, Kind::Dig, at);
    ASSERT_EQ(good.size(), 1 + kSessionActionBytes);
    for (std::size_t size = 1; size < good.size(); ++size)
        ASSERT_TRUE(Tick({}, {{1, Bytes(good.data(), good.data() + size)}})) << size;
    EXPECT_EQ(players.actions().Find(1), nullptr);
    EXPECT_FLOAT_EQ(Ground(100.0f, 104.0f).y, at.y);
    // A damaged body input behind it costs only the movement.
    auto trailing = good;
    trailing.push_back(0xFF);
    ASSERT_TRUE(Tick({}, {{1, trailing}}));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
}

TEST_F(SessionActionsTest, EarlierActionRulesHaveADifferentJoinFingerprint) {
    ASSERT_EQ(SessionActions::kStateVersion, 6u);
    const auto current = RuntimeCheckpoint::Fingerprint(*session);
    ASSERT_EQ(session->UnregisterModule("actions"), SessionModuleResult::Ok);
    SessionModule earlier;
    earlier.checkpoint =
        SessionModuleState{.version = 5,
                           .max_bytes = SessionActions::kMaxStateBytes,
                           .state = &players,
                           .capture = [](const void*, std::string&) { return true; },
                           .restore =
                               [](void*, std::string_view) {
                                   return true;
                               }};
    ASSERT_EQ(session->RegisterModule("actions", std::move(earlier)), SessionModuleResult::Ok);
    EXPECT_NE(RuntimeCheckpoint::Fingerprint(*session), current);
    EXPECT_EQ(kSessionJoinVersion, 7u);
}

TEST_F(SessionActionsTest, AGroundReturnOverUnreadableSavedTerrainLatchesTheFault) {
    const auto at = Ground(101.0f, 102.0f);
    const auto id = Drop(at);
    ASSERT_NE(id, 0u);
    auto object = session->TakeGroundObject(id);
    if (!object)
        FAIL() << "expected the dropped object";
    ASSERT_FALSE(session->GetRegionSchedulerFault());
    // Far from every loaded chunk, so the saved chunk below the item is the only record.
    object->x_mm += 400'000'000;
    const auto cell = [](std::int64_t mm) {
        return static_cast<int>(mm / 16000 - (mm % 16000 < 0 ? 1 : 0));
    };
    session->GetWorldSystem()->remember_durable_chunks(
        {{cell(object->x_mm), cell(object->y_mm - 1), cell(object->z_mm)}});
    EXPECT_FALSE(session->ReturnGroundObject(*object));
    EXPECT_TRUE(session->GetRegionSchedulerFault().has_value())
        << "a drop must not stall silently over a broken saved chunk";
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(SessionActionsTest, AWaitingDropKeepsItsPlaceAgainstNewSpawns) {
    const auto at = Ground(101.0f, 102.0f);
    ASSERT_NE(Drop(at), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto& slot = Hands(1).items.front();
    if (!slot)
        FAIL() << "expected an occupied slot";
    const auto id = slot->id;
    // Fill the ground, once the delivery of earlier spawns has drained, until nothing more fits.
    bool full = false;
    for (int round = 0; round < 64 && !full; ++round) {
        full = Drop(at) == 0;
        while (Drop(at) != 0) {}
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Tick());
    }
    ASSERT_TRUE(full);
    ASSERT_TRUE(session->TakeGroundObject(session->GetGroundObjects().objects().rbegin()->first));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick());
    session->GetSimulationEventBus().publish(
        session->GetSimulationTickCount() + 2,
        "ground.spawned",
        std::string(GroundObjectStore::kMaxFileBytes - 300, 'x'));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    ASSERT_EQ(session->WaitingDrops().size(), 1u);
    // Delivery drains during the next step, after that tick's retry. The room is free
    // again, but it belongs to the drop that waits for it.
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->WaitingDrops().size(), 1u);
    while (Drop(at) != 0) {}
    for (int i = 0; i < 4 && !session->WaitingDrops().empty(); ++i)
        ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->WaitingDrops().empty());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(SessionActionsTest, ACheckpointContinuesWithTheSameHands) {
    const auto wheat = luminumbra::foliage::SpeciesId16("test_wheat");
    Drop(Ground(101.0f, 102.0f));
    ASSERT_EQ(Do(1, Kind::PickUp, Ground(101.0f, 102.0f)), Result::Done);
    ASSERT_EQ(Do(2, Kind::Plant, Ground(101.0f, 103.0f), wheat), Result::Done);
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;

    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(
        checkpoint,
        Support::SessionBodyWorld(root.root_string(), jobs, joined, Species()),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session));
    const auto both = [&](std::vector<SessionInput> inputs) {
        const auto record = Next({}, std::move(inputs));
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
    };
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    ASSERT_NO_FATAL_FAILURE(both({{1, Input(1, Kind::Throw, Ground(100.0f, 104.0f))},
                                  {2, Input(2, Kind::Water, Ground(101.0f, 103.0f))}}));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    for (int i = 0; i < 10; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    ASSERT_NO_FATAL_FAILURE(both({{1, Input(1, Kind::Dig, Ground(100.0f, 104.0f))}}));
    EXPECT_EQ(Hands(1).last_result, Result::Done);

    SessionPlayers other;
    EXPECT_FALSE(
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, other),
                                   root.path(),
                                   report))
        << "a world that knows other species cannot continue this one";
}

TEST_F(SessionActionsTest, AtTheDepartureLimitAPickupCanRecoverAWaitingDrop) {
    const auto at = Ground(101.0f, 102.0f);
    const auto first = Drop(at);
    ASSERT_NE(first, 0u);
    auto drop = Support::Value(session->TakeGroundObject(first));
    auto& actions = const_cast<SessionActions&>(players.actions());
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    std::string bytes;
    actions.Capture(bytes);
    SessionBytes::PutItem(bytes, drop);
    for (std::size_t i = 1; i < SessionActions::kMaxOutstanding; ++i) {
        ASSERT_TRUE(ledger.allocate_persistent_id(drop.id));
        SessionBytes::PutItem(bytes, drop);
    }
    ASSERT_TRUE(actions.Restore(bytes));
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(drop.id));
    } while (ground.insert(drop));
    const auto full = ground.size();
    ASSERT_GT(full, 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    EXPECT_EQ(Support::Value(Hands(1).items.front()).id, first);
    EXPECT_EQ(ground.size(), full);
    ASSERT_TRUE(actions.ItemsFit(*session));
    ASSERT_EQ(Do(1, Kind::Throw, Ground(100.0f, 104.0f)), Result::Done);
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    EXPECT_EQ(ground.size(), full - 1);
    EXPECT_TRUE(actions.ItemsFit(*session));
}

TEST_F(SessionActionsTest, CustodyFullQueueMakesBoundedProgressWithoutBlockingDeparture) {
    const auto at = Ground(101.0f, 102.0f);
    ASSERT_NE(Drop(at), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto carried = Support::Value(Hands(1).items.front());
    auto& actions = const_cast<SessionActions&>(players.actions());
    std::string bytes;
    actions.Capture(bytes);
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    std::vector<std::uint64_t> ids;
    auto waiting = carried;
    for (std::size_t i = 0; i < SessionActions::kMaxWaiting; ++i) {
        ASSERT_TRUE(ledger.allocate_persistent_id(waiting.id));
        ids.push_back(waiting.id);
        SessionBytes::PutItem(bytes, waiting);
    }
    ASSERT_TRUE(actions.Restore(bytes));
    ASSERT_TRUE(actions.ItemsFit(*session));
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    auto filler = carried;
    filler.flags = GroundObject::kSettled;
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(filler.id));
    } while (ground.insert(filler));
    const auto full = ground.size();
    ASSERT_GT(full, 2u);
    ASSERT_TRUE(players.Apply(*session, avatars, Next({{SessionEventKind::Depart, 1, 1, {}}})));
    EXPECT_EQ(players.roster().Find(1), nullptr);
    EXPECT_EQ(actions.Find(1), nullptr);
    actions.Capture(bytes);
    ASSERT_EQ(bytes.size(), 12 + (ids.size() + 1) * SessionActions::kItemBytes);
    std::size_t offset = 12;
    const auto budget = SessionActions::kRetriesPerTick;
    ASSERT_LT(budget, ids.size());
    EXPECT_EQ(SessionBytes::GetItem(bytes, offset).id, ids.at(budget));
    ASSERT_TRUE(actions.Restore(bytes));
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    // Make space for an object and its spawn notification through player input alone.
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick());
    EXPECT_GT(ground.size(), full - 2);
    ASSERT_TRUE(actions.ItemsFit(*session));
    actions.Capture(bytes);
    offset = 12 + SessionActions::kPlayerBytes;
    ASSERT_LT(bytes.size(), offset + (ids.size() + 1) * SessionActions::kItemBytes);
    std::vector<std::uint64_t> remaining;
    while (offset < bytes.size()) {
        remaining.push_back(SessionBytes::GetItem(bytes, offset).id);
    }
    ids.push_back(carried.id);
    for (const auto id : ids) {
        const auto held = std::ranges::count_if(
            Hands(2).items, [&](const auto& slot) { return slot && slot->id == id; });
        EXPECT_EQ(std::ranges::count(remaining, id) + held + (ground.find(id) != nullptr), 1);
    }
}

TEST_F(SessionActionsTest, WaitingDropsDrainEightPerTickInSavedOrder) {
    auto& actions = const_cast<SessionActions&>(players.actions());
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    auto item = Support::Value(session->TakeGroundObject(Drop(Ground(101.0f, 102.0f))));
    ASSERT_TRUE(Tick());
    std::string bytes;
    actions.Capture(bytes);
    std::vector<std::uint64_t> ids{item.id};
    for (std::size_t i = 0; i < SessionActions::kMaxWaiting; ++i) {
        ASSERT_TRUE(ledger.allocate_persistent_id(item.id));
        ids.push_back(item.id);
    }
    // The retry cursor can wrap, so sorting by id would change who gets room first.
    std::rotate(ids.begin(), ids.begin() + 11, ids.end());
    for (const auto id : ids) {
        item.id = id;
        SessionBytes::PutItem(bytes, item);
    }
    ASSERT_TRUE(actions.Restore(bytes));
    const auto& ground = session->GetGroundObjects();
    const auto before = ground.size();
    constexpr std::size_t batch = 8;
    for (std::size_t offset = 0; offset < ids.size(); offset += batch) {
        ASSERT_TRUE(players.Apply(*session, avatars, Next()));
        const auto end = std::min(ids.size(), offset + batch);
        const auto events = session->CaptureGroundNotifications().events;
        ASSERT_EQ(events.size(), end - offset);
        for (std::size_t i = offset; i < end; ++i) {
            const auto& event = events.at(i - offset);
            EXPECT_EQ(event.topic, "ground.spawned");
            EXPECT_TRUE(event.payload.starts_with(std::to_string(ids.at(i)) + ","));
        }
        ASSERT_EQ(ground.size(), before + end);
        ASSERT_EQ(actions.WaitingDrops().size(), ids.size() - end);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            EXPECT_EQ(ground.find(ids.at(i)) != nullptr, i < end) << i;
            if (i >= end) {
                EXPECT_EQ(actions.WaitingDrops().at(i - end).id, ids.at(i));
            }
        }
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(session->GetRegionSchedulerFault());
    }
    EXPECT_TRUE(actions.WaitingDrops().empty());
    ASSERT_TRUE(Tick());
    EXPECT_EQ(ground.size(), before + ids.size());
}

TEST_F(SessionActionsTest, CustodyOrphanActionsCannotReplaceCheckpointPlayers) {
    const auto at = Ground(101.0f, 102.0f);
    ASSERT_NE(Drop(at), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    auto& actions = const_cast<SessionActions&>(players.actions());
    std::string bytes;
    actions.Capture(bytes);
    bytes.at(12) = 3; // The first player follows the seed digest and player count.
    ASSERT_TRUE(actions.Restore(bytes));
    ASSERT_NE(actions.Find(3), nullptr);
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string checkpoint;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto receiver = Support::SessionBodyWorld(root.root_string(), jobs, joined, Species());
    EXPECT_FALSE(RuntimeCheckpoint::Restore(checkpoint, std::move(receiver), root.path(), report));
    EXPECT_TRUE(joined.roster().entries().empty());
    EXPECT_EQ(joined.actions().Find(3), nullptr);
}

TEST_F(SessionActionsTest, MembershipMayKeepActionHistoryButNoVisitorItems) {
    const auto at = Ground(101.0f, 102.0f);
    ASSERT_NE(Drop(at), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    SessionRecord record;
    players.Save(record);
    std::string error;
    EXPECT_FALSE(AdmitSessionRecord(EncodeSessionRecord(record, {}), error));
    EXPECT_NE(error.find("legacy inline session inventory"), std::string::npos);
    ASSERT_EQ(Do(1, Kind::Throw, Ground(100.0f, 104.0f)), Result::Done);
    players.Save(record);
    EXPECT_TRUE(AdmitSessionRecord(EncodeSessionRecord(record, {}), error)) << error;
}

TEST_F(SessionActionsTest, CustodySavedVisitorAndWaitingIdsMustPrecedeTheAllocator) {
    const auto at = Ground(101.0f, 102.0f);
    ASSERT_NE(Drop(at), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    auto& slot = const_cast<SessionHands&>(Hands(1)).items.front();
    if (!slot)
        FAIL() << "expected an occupied slot";
    const auto carried = Support::Value(slot);
    SessionRecord record;
    for (const auto& entry : players.roster().entries()) {
        record.members.members.push_back({.player = entry.player, .epoch = entry.epoch});
    }
    slot->id = session->GetActiveRegionLedger().next_persistent_id();
    const auto future = Support::Value(slot);
    players.Save(record);
    SessionPlayers saved;
    std::string error;
    EXPECT_FALSE(saved.AdoptSaved(*session, avatars, record, error));
    slot = carried;
    players.Save(record);
    SessionBytes::PutItem(record.actions, future);
    EXPECT_FALSE(saved.AdoptSaved(*session, avatars, record, error));
    EXPECT_TRUE(saved.roster().entries().empty());
    players.Save(record);
    EXPECT_TRUE(saved.AdoptSaved(*session, avatars, record, error)) << error;
}

TEST_F(SessionActionsTest, DepartureRetainsAnItemUntilGroundSpaceReturns) {
    const auto at = Ground(101.0f, 102.0f);
    Drop(at);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto carried = Support::Value(Hands(1).items.front());
    // Fill only the store. Remove the temporary objects before advancing the world.
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    const auto before = ground;
    auto filler = carried;
    filler.id = 1'000'000;
    while (ground.insert(filler)) {
        ++filler.id;
    }
    ASSERT_GT(filler.id, 1'000'000u);
    const auto depart = Next({{SessionEventKind::Depart, 1, 1, {}}});
    ASSERT_TRUE(players.Apply(*session, avatars, depart));
    ASSERT_EQ(ground.find(carried.id), nullptr);
    ASSERT_EQ(players.actions().Find(1), nullptr);
    std::string bytes;
    players.actions().Capture(bytes);
    SessionActions saved;
    ASSERT_TRUE(saved.RestoreSaved(bytes));
    ground = before;
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(Tick());
    const auto* returned = ground.find(carried.id);
    ASSERT_NE(returned, nullptr);
    EXPECT_EQ(returned->state, carried.state);
    ASSERT_TRUE(session->TakeGroundObject(carried.id));
    ASSERT_TRUE(Tick());
    EXPECT_EQ(ground.find(carried.id), nullptr);
    saved.RetryDrops(*session);
    EXPECT_NE(ground.find(carried.id), nullptr);
}

TEST_F(SessionActionsTest, ACheckpointCannotGiveAGroundItemToAVisitorToo) {
    const auto at = Ground(101.0f, 102.0f);
    Drop(at);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto held = Support::Value(Hands(1).items.front());
    // Capture the clean checkpoint before tampering with the live ground store.
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;

    // A live world that holds the same item both on the ground and in a visitor's hand is
    // refused at capture time, and a forged checkpoint carrying both is refused at restore time.
    ASSERT_TRUE(session->ReturnGroundObject(held));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, report));
    const auto ground = session->GetGroundObjects().serialize();
    ASSERT_FALSE(ground.empty());
    ASSERT_TRUE(Support::ReplaceCheckpointMember(checkpoint, 4, ground));
    SessionPlayers joined;
    auto receiver = Support::SessionBodyWorld(root.root_string(), jobs, joined, Species());
    const auto copy =
        RuntimeCheckpoint::Restore(checkpoint, std::move(receiver), root.path(), report);
    EXPECT_FALSE(copy);
    EXPECT_NE(report.error.find("visitor item"), std::string::npos) << report.error;
    EXPECT_TRUE(joined.roster().entries().empty());
    EXPECT_EQ(joined.actions().Find(1), nullptr);
}

TEST_F(SessionActionsTest, HandsAreHashedAndDamagedHandsAreRefused) {
    const auto before = players.Hash(*session);
    ASSERT_EQ(Do(1, Kind::Equip, Ground(100.0f, 101.0f), 0), Result::NothingHeld);
    EXPECT_NE(players.Hash(*session), before);
    Drop(Ground(101.0f, 102.0f));
    ASSERT_EQ(Do(1, Kind::PickUp, Ground(101.0f, 102.0f)), Result::Done);
    ASSERT_EQ(Do(2, Kind::Equip, Ground(100.0f, 101.0f), 0), Result::NothingHeld);
    std::string good;
    players.actions().Capture(good);
    ASSERT_EQ(good.size(), 12 + 2 * SessionActions::kPlayerBytes);
    SessionActions hands;
    hands.SetSeeds(MakeSessionSeeds(Species()));
    ASSERT_TRUE(hands.Restore(good));
    std::string again;
    hands.Capture(again);
    EXPECT_EQ(again, good);

    for (const std::size_t size : {std::size_t{0}, std::size_t{11}, good.size() - 1})
        EXPECT_FALSE(hands.Restore(std::string_view(good).substr(0, size))) << size;
    EXPECT_FALSE(hands.Restore(good + '\0'));
    const auto damaged = [&](std::size_t at, char value) {
        auto bytes = good;
        bytes[at] = value;
        return bytes;
    };
    constexpr std::size_t kFirst = 12;
    constexpr std::size_t kSecond = kFirst + SessionActions::kPlayerBytes;
    EXPECT_FALSE(hands.Restore(damaged(0, static_cast<char>(good[0] + 1)))) << "species";
    EXPECT_FALSE(hands.Restore(damaged(8, 127))) << "count";
    EXPECT_FALSE(hands.Restore(damaged(kSecond, 1))) << "the same player twice";
    EXPECT_FALSE(hands.Restore(damaged(kFirst + 12, static_cast<char>(FirstUnknownKind()))))
        << "kind";
    EXPECT_FALSE(
        hands.Restore(damaged(kFirst + 13, static_cast<char>(kLastSessionActionResult) + 1)))
        << "result";
    EXPECT_FALSE(hands.Restore(damaged(kFirst + 26, 4))) << "hand";
    EXPECT_FALSE(hands.Restore(damaged(kFirst + 28, 2))) << "item flag";
    EXPECT_FALSE(hands.Restore(damaged(kFirst + 28, 0))) << "an item in an empty place";
    constexpr auto kState =
        kFirst + 29 + SessionActions::kItemBytes - Luminumbra::Containers::ItemState::kBytes;
    EXPECT_FALSE(hands.Restore(damaged(kState, 101))) << "condition exceeds full";
    EXPECT_FALSE(hands.Restore(damaged(kState + 1, 127))) << "made after pickup";
    auto twice = good;
    twice.replace(kSecond + 28,
                  1 + SessionActions::kItemBytes,
                  good,
                  kFirst + 28,
                  1 + SessionActions::kItemBytes);
    EXPECT_FALSE(hands.Restore(twice)) << "two owners";
    again.clear();
    hands.Capture(again);
    EXPECT_EQ(again, good) << "a refused state changes nothing";
}

class HarvestedItemsTest : public SessionActionsTest {
protected:
    void BeforeOpen(GameSession& world) override {
        std::string error;
        items = luminumbra::game::ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!items)
            throw std::runtime_error(error);
        world.SetItems(items);
        SessionActionsTest::BeforeOpen(world);
    }
    // Model a producer that knew a type no longer in the installed catalogue.
    std::uint64_t LegacyDrop() {
        session->SetItems(nullptr);
        return Drop(Ground(101.0f, 102.0f));
    }
    void RefuseLegacyCheckpoint(const char* reason) {
        ASSERT_EQ(items->FindByType(7), nullptr);
        // Capture from the legacy producer before re-applying the installed catalogue.
        session->SetItems(nullptr);
        RuntimeCheckpointReport report;
        std::string checkpoint;
        const auto captured = RuntimeCheckpoint::Capture(*session, report);
        session->SetItems(items);
        ASSERT_TRUE(captured) << report.error;
        ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
        SessionPlayers joined;
        auto receiver = Support::SessionBodyWorld(
            root.root_string(), jobs, joined, Species(), [&](GameSession& world) {
                world.SetItems(items);
                SessionActionsTest::BeforeOpen(world);
            });
        EXPECT_FALSE(
            RuntimeCheckpoint::Restore(checkpoint, std::move(receiver), root.path(), report));
        EXPECT_NE(report.error.find(reason), std::string::npos) << report.error;
        EXPECT_FALSE(joined.actions().HasItems());
    }
    std::size_t Lying(const char* name) const {
        const auto* item = items->FindByName(name);
        std::size_t count = 0;
        for (const auto& [id, object] : session->GetGroundObjects().objects())
            count += item && object.type == item->type ? 1u : 0u;
        return count;
    }
    std::shared_ptr<const luminumbra::game::ItemCatalogue> items;
};

TEST_F(HarvestedItemsTest, JoinKeepsOnlyTypesAdmittedByTheHostCatalogue) {
    const auto at = Ground(101.0f, 102.0f);
    const auto cursor = session->GetActiveRegionLedger().next_persistent_id();
    ASSERT_EQ(items->FindByType(7), nullptr);
    EXPECT_EQ(Drop(at), 0u);
    EXPECT_EQ(session->GetActiveRegionLedger().next_persistent_id(), cursor);
    const auto* seed = items->FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    const auto id = session->SpawnGroundObject(seed->type, at, 0, 0);
    ASSERT_NE(id, 0u);
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto receiver = Support::SessionBodyWorld(
        root.root_string(), jobs, joined, Species(), [&](GameSession& world) {
            world.SetItems(items);
            SessionActionsTest::BeforeOpen(world);
        });
    auto copy = RuntimeCheckpoint::Restore(checkpoint, std::move(receiver), root.path(), report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_NE(copy->session().GetGroundObjects().find(id), nullptr);
    EXPECT_EQ(copy->session().GetGroundObjects().find(id)->type, seed->type);
    EXPECT_EQ(joined.Hash(copy->session()), players.Hash(*session));
}

TEST_F(HarvestedItemsTest, AnUnknownGripRefusesTheCheckpoint) {
    const auto id = LegacyDrop();
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(1), id));
    ASSERT_TRUE(Tick());
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    ASSERT_NO_FATAL_FAILURE(RefuseLegacyCheckpoint("unknown held item type"));
}

TEST_F(HarvestedItemsTest, AnUnknownSlotRefusesTheSaveAndCheckpoint) {
    ASSERT_NE(LegacyDrop(), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, Ground(101.0f, 102.0f)), Result::Done);
    SessionRecord saved;
    players.Save(saved);
    for (const auto& entry : players.roster().entries())
        saved.members.members.push_back({.player = entry.player, .epoch = entry.epoch});
    std::string error;
    const auto text = EncodeSessionRecord(saved, SessionCredential{});
    ASSERT_TRUE(AdmitSessionRecord(text, error, true, nullptr)) << error;
    EXPECT_FALSE(AdmitSessionRecord(text, error, true, items.get()));
    EXPECT_NE(error.find("unknown carried item type"), std::string::npos) << error;
    ASSERT_NO_FATAL_FAILURE(RefuseLegacyCheckpoint("module restore refused: actions"));
    SessionPlayers reopened;
    EXPECT_FALSE(reopened.AdoptSaved(*session, avatars, saved, error));
    EXPECT_TRUE(reopened.roster().entries().empty());
    EXPECT_FALSE(reopened.actions().HasItems());
}

TEST_F(HarvestedItemsTest, AnUnknownWaitingDropRefusesTheSaveAndCheckpoint) {
    const auto id = LegacyDrop();
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, Ground(101.0f, 102.0f)), Result::Done);
    session->SetItems(items);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    ASSERT_EQ(session->WaitingDrops().size(), 1u);
    EXPECT_EQ(session->WaitingDrops().front().id, id);
    SessionRecord record;
    players.Save(record);
    const auto text = EncodeSessionRecord(record, SessionCredential{});
    std::string error;
    ASSERT_TRUE(AdmitSessionRecord(text, error, true, nullptr)) << error;
    EXPECT_FALSE(AdmitSessionRecord(text, error, true, items.get()));
    EXPECT_NE(error.find("unknown carried item type"), std::string::npos) << error;
    ASSERT_NO_FATAL_FAILURE(RefuseLegacyCheckpoint("module restore refused: actions"));
}

TEST_F(HarvestedItemsTest, AnUnknownFlightRefusesTheCheckpoint) {
    const auto id = LegacyDrop();
    ASSERT_NE(id, 0u);
    const auto item = session->TakeGroundObject(id);
    if (!item)
        FAIL() << "expected the dropped item";
    ASSERT_TRUE(session->Thrown()->Launch(1, *item, {0, 1000, 0}));
    ASSERT_TRUE(Thrown().Flies(id));
    ASSERT_NO_FATAL_FAILURE(RefuseLegacyCheckpoint("unknown thrown item type"));
}

TEST_F(HarvestedItemsTest, AHarvestLaysOneThingOnTheGround) {
    const auto wheat = luminumbra::foliage::SpeciesId16("test_wheat");
    const auto& world = *session->GetWorldSystem();
    const auto clearing = luminumbra::foliage::WildTreeClearing(world);
    std::optional<Vec3> at;
    for (const float z : {103.0f, 97.0f, 102.0f, 98.0f})
        for (const float x : {100.0f, 101.0f, 102.0f})
            if (!at && !luminumbra::foliage::WildTreeInReach(world, clearing, Ground(x, z)))
                at = Ground(x, z);
    if (!at) {
        FAIL() << "at is missing";
    }
    ASSERT_EQ(Do(1, Kind::Plant, *at, wheat), Result::Done);
    EXPECT_EQ(Do(1, Kind::Harvest, *at), Result::NotRipe);
    EXPECT_EQ(Lying("garden-greens"), 0u) << "nothing before it is ripe";
    Ripen();
    ASSERT_EQ(Do(1, Kind::Harvest, *at), Result::Done);
    EXPECT_EQ(Lying("garden-greens"), 1u);
    EXPECT_NE(Do(2, Kind::Harvest, *at), Result::Done);
    EXPECT_EQ(Lying("garden-greens"), 1u) << "a second harvest gives nothing";
}

TEST_F(HarvestedItemsTest, ACellKeepsItsChargeFromTheGroundThroughTheHandsAndAFlight) {
    const auto* cell = items->FindByName("power-cell");
    ASSERT_NE(cell, nullptr);
    Luminumbra::Containers::ItemState state;
    state.cell = {
        .serial = 4001, .charge = 37, .progress = 9, .damaged = 0, .last_turn_plus_one = 0};
    const auto at = Ground(101.0f, 102.0f);
    const auto mm = Support::Value(SessionActionAim(at));
    const auto id = session->SpawnGroundObject(cell->type, mm[0], mm[1], mm[2], 0, 0, state);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    EXPECT_EQ(Support::Value(Hands(1).items[0]).state, state);
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr) << "one place at a time";
    ASSERT_EQ(Do(1, Kind::Throw, Ground(100.0f, 106.0f)), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_EQ(Thrown().items().size(), 1u);
    EXPECT_EQ(Thrown().items().front().item.state, state);
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    EXPECT_FALSE(Hands(1).items[0]);
    ASSERT_NO_FATAL_FAILURE(UntilLanded());
    const auto* landed = session->GetGroundObjects().find(id);
    ASSERT_NE(landed, nullptr);
    EXPECT_EQ(landed->state, state);
    EXPECT_EQ(landed->despawn_after, 0u) << "a cell never expires on the ground";
}

TEST_F(HarvestedItemsTest, OneCellInTwoPlacesOrACellNeverAllocatedFailsTheWorldCheck) {
    const auto* cell = items->FindByName("power-cell");
    ASSERT_NE(cell, nullptr);
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    std::uint64_t serial = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(serial));
    Luminumbra::Containers::ItemState state;
    state.cell = {.serial = serial, .charge = 37};
    const auto at = Ground(101.0f, 102.0f);
    const auto mm = Support::Value(SessionActionAim(at));
    ASSERT_NE(session->SpawnGroundObject(cell->type, mm[0], mm[1], mm[2], 0, 0, state), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto& actions = players.actions();
    ASSERT_EQ(Support::Value(Hands(1).items[0]).state.cell.serial, serial);
    EXPECT_TRUE(actions.ItemsFit(*session)) << "one cell in one hand";

    // The same cell also lying on the ground is a cell that exists twice.
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    auto twin = Support::Value(Hands(1).items[0]);
    ASSERT_TRUE(ledger.allocate_persistent_id(twin.id));
    twin.flags = GroundObject::kSettled;
    ASSERT_TRUE(ground.insert(twin));
    EXPECT_FALSE(actions.ItemsFit(*session)) << "held and lying down at once";
    ASSERT_TRUE(session->TakeGroundObject(twin.id).has_value());
    EXPECT_TRUE(actions.ItemsFit(*session));

    // A serial beyond the allocator's cursor was never handed out.
    twin.state.cell.serial = ledger.next_persistent_id() + 7;
    ASSERT_TRUE(ledger.allocate_persistent_id(twin.id));
    ASSERT_TRUE(ground.insert(twin));
    EXPECT_FALSE(actions.ItemsFit(*session));
}

TEST_F(HarvestedItemsTest, ACellOfAPlayerWhoLeavesIsPutDownAndWaitsWithItsChargeWhenThereIsNoRoom) {
    const auto* cell = items->FindByName("power-cell");
    ASSERT_NE(cell, nullptr);
    Luminumbra::Containers::ItemState state;
    state.cell = {
        .serial = 4002, .charge = 91, .progress = 4, .damaged = 0, .last_turn_plus_one = 0};
    const auto at = Ground(101.0f, 102.0f);
    const auto mm = Support::Value(SessionActionAim(at));
    ASSERT_NE(session->SpawnGroundObject(cell->type, mm[0], mm[1], mm[2], 0, 0, state), 0u);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    const auto carried = Support::Value(Hands(1).items.front());
    ASSERT_EQ(carried.state, state);
    // Fill only the store with ordinary objects, so that the cell has no place to lie.
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    const auto before = ground;
    auto filler = carried;
    filler.state = {};
    filler.id = 1'000'000;
    while (ground.insert(filler))
        ++filler.id;
    ASSERT_GT(filler.id, 1'000'000u);
    ASSERT_TRUE(players.Apply(*session, avatars, Next({{SessionEventKind::Depart, 1, 1, {}}})));
    ASSERT_EQ(ground.find(carried.id), nullptr);
    // The cell waits in the saved bytes with its serial and charge.
    std::string bytes;
    players.actions().Capture(bytes);
    ASSERT_GE(bytes.size(), SessionActions::kItemBytes);
    std::size_t at_end = bytes.size() - SessionActions::kItemBytes;
    const auto waiting = SessionBytes::GetItem(bytes, at_end);
    EXPECT_EQ(waiting.id, carried.id);
    EXPECT_EQ(waiting.state, state);
    SessionActions saved;
    ASSERT_TRUE(saved.RestoreSaved(bytes));
    ground = before;
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(Tick());
    const auto* returned = ground.find(carried.id);
    ASSERT_NE(returned, nullptr);
    EXPECT_EQ(returned->state, state) << "put down with the charge it had";
}

TEST_F(SessionActionsTest, SerialsAndChargeInHandsAreSavedWholeAndNeverNamedTwice) {
    const auto at = Ground(101.0f, 102.0f);
    Drop(at);
    Drop(at);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    std::string good;
    players.actions().Capture(good);
    ASSERT_EQ(good.size(), 12 + 2 * SessionActions::kPlayerBytes);
    constexpr std::size_t kFirstItem = 12 + 29;
    constexpr std::size_t kSecondItem = 12 + SessionActions::kPlayerBytes + 29;
    auto marked = good;
    MakeCell(marked, kFirstItem, 5001, 100);
    SessionActions hands;
    hands.SetSeeds(MakeSessionSeeds(Species()));
    ASSERT_TRUE(hands.Restore(marked));
    std::string again;
    hands.Capture(again);
    EXPECT_EQ(again, marked) << "saving and loading changes no charge";
    const auto* kept = hands.Find(1);
    ASSERT_NE(kept, nullptr);
    const auto item = Support::Value(kept->items[0]);
    EXPECT_EQ(item.state.cell.serial, 5001u);
    EXPECT_EQ(item.state.cell.charge, 100u);
    EXPECT_EQ(item.state.cell.progress, 3u);

    const auto refused = [&](const std::string& bytes) {
        return !hands.Restore(bytes);
    };
    auto twice = marked;
    MakeCell(twice, kSecondItem, 5001, 100);
    EXPECT_TRUE(refused(twice)) << "one cell in two hands is a copy";
    auto shared = marked;
    Overwrite(shared, kSecondItem + StateField::kToolSerial, 5001, 8);
    EXPECT_TRUE(refused(shared)) << "tools and cells share one serial space";
    auto same = marked;
    Overwrite(same, kFirstItem + StateField::kToolSerial, 5001, 8);
    EXPECT_TRUE(refused(same)) << "an item cannot be its own socket";
    auto nameless = good;
    Overwrite(nameless, kFirstItem + StateField::kCharge, 5, 2);
    EXPECT_TRUE(refused(nameless)) << "charge without a serial";
    auto burnt = marked;
    Overwrite(burnt, kFirstItem + StateField::kDamaged, 2, 1);
    EXPECT_TRUE(refused(burnt));
    auto turned = marked;
    Overwrite(turned, kFirstItem + StateField::kLastTurn, ~std::uint64_t{0}, 8);
    EXPECT_TRUE(refused(turned)) << "a crank turn after the end of time";
    // The same cell on the waiting list of those who left.
    auto copy = Support::Value(session->TakeGroundObject(Drop(at)));
    copy.state.cell.serial = 5001;
    copy.state.cell.charge = 100;
    auto waiting = marked;
    SessionBytes::PutItem(waiting, copy);
    EXPECT_TRUE(refused(waiting)) << "a waiting copy of a carried cell";
    copy.state.cell.serial = 5002;
    waiting = marked;
    SessionBytes::PutItem(waiting, copy);
    EXPECT_FALSE(refused(waiting)) << "a different cell may wait";
    ASSERT_TRUE(hands.Restore(marked));
    again.clear();
    hands.Capture(again);
    EXPECT_EQ(again, marked) << "a refused state changes nothing";
}

TEST_F(SessionActionsTest, HandsSavedBeforeCellsOpenWithNoCellAndNothingElseChanges) {
    const auto at = Ground(101.0f, 102.0f);
    Drop(at);
    Drop(at);
    ASSERT_EQ(Do(1, Kind::PickUp, at), Result::Done);
    ASSERT_EQ(Do(2, Kind::PickUp, at), Result::Done);
    const auto waiting = Support::Value(session->TakeGroundObject(Drop(at)));
    std::string current;
    players.actions().Capture(current);
    SessionBytes::PutItem(current, waiting);
    constexpr std::size_t kExtension = Luminumbra::Containers::ItemState::kBytes -
                                       Luminumbra::Containers::ItemState::kPreviousBytes;
    // The older layout is the same bytes without what follows the condition and the made tick.
    std::string older(current, 0, 12);
    std::size_t from = 12;
    const auto item = [&] {
        older.append(current, from, SessionActions::kPreviousItemBytes);
        from += SessionActions::kItemBytes;
    };
    for (int player = 0; player < 2; ++player) {
        older.append(current, from, 28);
        from += 28;
        for (std::size_t slot = 0; slot < kSessionCarriedItems; ++slot) {
            older.push_back(current[from++]);
            item();
        }
    }
    item();
    ASSERT_EQ(from, current.size());
    ASSERT_EQ(older.size() + kExtension * (2 * kSessionCarriedItems + 1), current.size());

    auto bytes = older;
    ASSERT_TRUE(SessionActions::UpgradeSaved(bytes));
    EXPECT_EQ(bytes, current);
    SessionActions hands;
    hands.SetSeeds(MakeSessionSeeds(Species()));
    EXPECT_FALSE(hands.Restore(older)) << "the current reader does not guess the old layout";
    ASSERT_TRUE(hands.Restore(bytes));
    for (const std::uint64_t player : {1u, 2u}) {
        const auto* kept = hands.Find(player);
        ASSERT_NE(kept, nullptr);
        ASSERT_TRUE(kept->items[0]);
        EXPECT_FALSE(Support::Value(kept->items[0]).state.Serialized());
    }

    // What no old save could have written is refused and the bytes stay as they were.
    for (const auto& damaged :
         {older.substr(0, older.size() - 1), older + '\0', older.substr(0, 11), [&] {
              auto forged = older;
              forged[8] = 127;
              return forged;
          }()}) {
        auto copy = damaged;
        EXPECT_FALSE(SessionActions::UpgradeSaved(copy));
        EXPECT_EQ(copy, damaged);
    }
}

TEST_F(SessionActionsTest, FlightsKeepACellAndFlightsFromBeforeCellsOpenWithNone) {
    std::string error;
    const auto items = luminumbra::game::ItemCatalogue::Installed(
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
    ASSERT_TRUE(items) << error;
    const auto* cell = items->CellItem();
    ASSERT_NE(cell, nullptr);
    session->SetItems(items);
    auto& flights = *session->Thrown();
    GroundObject item;
    item.id = 5;
    item.type = cell->type;
    item.x_mm = 100000;
    item.y_mm = 90000;
    item.z_mm = 100000;
    item.state.cell = {
        .serial = 77, .charge = 55, .progress = 3, .damaged = 0, .last_turn_plus_one = 0};
    ThrownItems bare;
    EXPECT_FALSE(bare.Throw(1, item, {101000, 90000, 103000}))
        << "a serialized cell cannot fly without a catalogue to check it";
    ASSERT_TRUE(flights.Throw(1, item, {101000, 90000, 103000}));
    const auto codec = flights.Codec();
    const entt::registry nobody;
    entt::registry entities;
    std::vector<ComponentRecord> flying;
    ASSERT_TRUE(codec.encode(&flights, nobody, flying));
    ThrownItems copy;
    codec.decode(&copy, entities, flying);
    ASSERT_EQ(copy.items().size(), 1u);
    EXPECT_EQ(copy.items().front().item.state, item.state) << "a flight keeps the charge";

    item.id = 6;
    ASSERT_TRUE(flights.Throw(1, item, {101000, 90000, 103000}));
    std::vector<ComponentRecord> twice;
    ASSERT_TRUE(codec.encode(&flights, nobody, twice));
    std::string reason;
    EXPECT_FALSE(codec.validate(twice, reason)) << "two flights of one cell";

    ThrownItems plain;
    item.id = 5;
    item.type = 7;
    item.state = {};
    ASSERT_TRUE(plain.Throw(1, item, {101000, 90000, 103000}));
    std::vector<ComponentRecord> now;
    ASSERT_TRUE(codec.encode(&plain, nobody, now));
    auto older = now;
    for (auto& record : older)
        record.bytes.erase(SessionBytes::kPreviousItemBytes,
                           Luminumbra::Containers::ItemState::kBytes -
                               Luminumbra::Containers::ItemState::kPreviousBytes);
    ASSERT_NE(codec.upgrade, nullptr);
    EXPECT_EQ(codec.previous_version + 1, codec.version);
    ASSERT_TRUE(codec.upgrade(older, reason)) << reason;
    EXPECT_EQ(older, now);
    auto cut = now;
    for (auto& record : cut)
        record.bytes.pop_back();
    EXPECT_FALSE(codec.upgrade(cut, reason)) << "an older record is the older size";
}

TEST_F(SessionActionsTest, AWildTreeIsTendedLikeAPlantAndKeepsStanding) {
    namespace Farm = luminumbra::foliage;
    const auto& world = *session->GetWorldSystem();
    const auto clearing = Farm::WildTreeClearing(world);
    // The nearest tree on a line of samples through the wood.
    std::optional<Vec3> tree;
    for (int z = 0; z < 60 && !tree; ++z)
        for (int x = 0; x < 60 && !tree; ++x) {
            const auto at = Ground(100.0f + 4.0f * static_cast<float>(x),
                                   100.0f + 4.0f * static_cast<float>(z));
            if (Farm::WildTreeInReach(world, clearing, at))
                tree = at;
        }
    ASSERT_TRUE(tree) << "the test world has trees";
    const auto at = Luminumbra::TestSupport::Value(tree);
    ASSERT_TRUE(Tick({Support::Arrival(3, Support::StandingEye(*session, at.x, at.z - 2.0f))}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Tick());

    const auto before = Plants();
    ASSERT_EQ(Do(3, Kind::Water, at), Result::Done);
    EXPECT_EQ(Plants(), before + 1);
    ASSERT_EQ(Do(3, Kind::Harvest, at), Result::Done) << "a wild tree is grown";
    EXPECT_EQ(Hands(3).harvests, 1u);
    EXPECT_EQ(Plants(), before + 1) << "it stays and is not counted twice";
    EXPECT_EQ(Do(3, Kind::Harvest, at), Result::NotRipe);
    EXPECT_EQ(Do(3, Kind::Fertilize, at), Result::Done);
    EXPECT_EQ(Plants(), before + 1);
}

class SessionEatingTest : public SessionActionsTest {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(SessionActionsTest::SetUp());
        std::string error;
        items = luminumbra::game::ItemCatalogue::Installed(LUMINUMBRA_SOURCE_ROOT, error);
        ASSERT_TRUE(items) << error;
        session->SetItems(items);
    }
    // The thing lies in front of both players, and one of them takes it.
    void Carry(std::uint64_t player, const std::string& name) {
        std::uint32_t type = 0;
        for (const auto& [number, id] : items->Types())
            if (id == name)
                type = number;
        ASSERT_NE(type, 0u) << name;
        const auto at = Ground(101.0f, 102.0f);
        const auto mm = Luminumbra::TestSupport::Value(SessionActionAim(at));
        ASSERT_NE(session->SpawnGroundObject(type, mm[0], mm[1], mm[2], 0, 0), 0u);
        ASSERT_EQ(Do(player, Kind::PickUp, at), Result::Done);
    }
    std::uint32_t Food(std::uint64_t player) const {
        return session->Needs()->Find(SessionBodyKey(player).id)->needs.food;
    }
    void SetFood(std::uint64_t player, const std::string& part) {
        ASSERT_EQ(session
                      ->SubmitCommand("needs.set " + std::to_string(SessionBodyKey(player).id) +
                                          " 1 0 " + part,
                                      {Luminumbra::Commands::EntryPoint::Headless,
                                       Luminumbra::Commands::Authority::Authoritative,
                                       Luminumbra::Commands::Permission::Modify})
                      .status,
                  Luminumbra::Commands::Status::Queued);
        ASSERT_TRUE(Tick());
    }
    Vec3 Eye(std::uint64_t player) const {
        return avatars[player - 1].position;
    }
    std::shared_ptr<const luminumbra::game::ItemCatalogue> items;
};

TEST_F(SessionEatingTest, SavedVisitorItemsMustFitTheWorldBeforeAdoption) {
    items = Support::StatefulItems();
    session->SetItems(items);
    ASSERT_NO_FATAL_FAILURE(Carry(1, "berries"));
    auto& slot = const_cast<SessionHands&>(Hands(1)).items.front();
    if (!slot)
        FAIL() << "expected an occupied slot";
    const auto item = Support::Value(slot);
    SessionRecord record;
    for (const auto& entry : players.roster().entries()) {
        record.members.members.push_back({.player = entry.player, .epoch = entry.epoch});
    }
    SessionPlayers saved;
    std::string error;
    const auto restore = [&] {
        players.Save(record);
        return saved.AdoptSaved(*session, avatars, record, error);
    };
    slot->spawn_tick = session->GetSimulationTickCount() + 1;
    slot->state.made_tick = slot->spawn_tick;
    EXPECT_FALSE(restore());
    slot = item;
    slot->state = {.condition = 42};
    EXPECT_FALSE(restore());
    slot = item;
    ASSERT_TRUE(session->ReturnGroundObject(item));
    EXPECT_FALSE(restore());
    EXPECT_TRUE(saved.roster().entries().empty());
    EXPECT_EQ(saved.actions().Find(1), nullptr);
    ASSERT_TRUE(session->TakeGroundObject(item.id));
    EXPECT_TRUE(restore()) << error;
}

TEST_F(SessionEatingTest, CompositeIncludesTheVisitorBatchDate) {
    items = Support::StatefulItems();
    session->SetItems(items);
    ASSERT_NO_FATAL_FAILURE(Carry(1, "berries"));
    const auto parts = Luminumbra::Persistence::AuthorityCaptureParts::Composite;
    const auto fresh = session->CaptureAuthorityHashes({}, parts);
    if (!fresh.capture)
        FAIL() << "expected the original authority hash";
    auto& slot = const_cast<SessionHands&>(Hands(1)).items.front();
    if (!slot)
        FAIL() << "expected an occupied slot";
    ASSERT_GT(slot->state.made_tick, 0u);
    --slot->state.made_tick;
    const auto older = session->CaptureAuthorityHashes({}, parts);
    if (!older.capture)
        FAIL() << "expected the updated authority hash";
    EXPECT_NE(fresh.capture->composite, older.capture->composite);
}

TEST_F(SessionEatingTest, AHungryPlayerEatsWhatItCarriesOnce) {
    EXPECT_EQ(Do(1, Kind::Eat, Eye(1)), Result::NothingHeld);
    ASSERT_NO_FATAL_FAILURE(Carry(1, "cooked-fish"));
    EXPECT_EQ(Do(1, Kind::Eat, Eye(1)), Result::NotHungry);
    ASSERT_TRUE(Hands(1).items[0]) << "a full player keeps its food";
    ASSERT_NO_FATAL_FAILURE(SetFood(1, "0.2"));
    ASSERT_NO_FATAL_FAILURE(SetFood(2, "0.2"));

    ASSERT_EQ(Do(1, Kind::Eat, Eye(1)), Result::Done);
    EXPECT_FALSE(Hands(1).items[0]);
    EXPECT_NEAR(Food(1), 600'000, 1'000);
    EXPECT_NEAR(Food(2), 200'000, 1'000) << "nobody else is fed";
    EXPECT_EQ(Do(1, Kind::Eat, Eye(1)), Result::NothingHeld);
    EXPECT_NEAR(Food(1), 600'000, 1'000);
}

TEST_F(SessionEatingTest, FoodInTheHandOfTheBodyIsEatenInTheSameTick) {
    namespace body = luminumbra::body;
    std::uint32_t fish = 0;
    for (const auto& [number, id] : items->Types())
        if (id == "cooked-fish")
            fish = number;
    const auto mm = Luminumbra::TestSupport::Value(SessionActionAim(Ground(100.4f, 100.4f)));
    const auto id = session->SpawnGroundObject(fish, mm[0], mm[1], mm[2], 0, 0);
    ASSERT_NE(id, 0u);
    const auto& state = session->BodyRoster().Find(SessionBodyKey(1))->ledger.state();
    auto poll = SessionWalkInput(state, 0.0f, 0.0f);
    body::BodyEdge grab;
    grab.verb_namespace = body::verbs::kHandling;
    grab.verb = body::verbs::kGrab;
    grab.target = luminumbra::game::GroundItemKey(id);
    poll.edges.push_back(grab);
    body::BodyIntentV1 command;
    ASSERT_EQ(luminumbra::ai::SealLocalInput(*session->BodyPlan()->profile, state, poll, command),
              luminumbra::ai::WishStatus::Ready);
    ASSERT_TRUE(Tick({}, {{1, EncodeSessionIntents({&command, 1})}}));
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Tick());
    ASSERT_EQ(session->BodyCustody().size(), 1u);
    EXPECT_EQ(Do(1, Kind::Eat, Eye(1)), Result::NotHungry);
    ASSERT_EQ(session->BodyCustody().size(), 1u);
    ASSERT_NO_FATAL_FAILURE(SetFood(1, "0.2"));

    ASSERT_EQ(Do(1, Kind::Eat, Eye(1)), Result::Done);
    EXPECT_TRUE(session->BodyCustody().empty());
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    EXPECT_NEAR(Food(1), 600'000, 1'000);
}

TEST_F(SessionEatingTest, CarriedFoodCannotBeEatenAfterItSpoils) {
    items = Support::StatefulItems();
    session->SetItems(items);
    ASSERT_NO_FATAL_FAILURE(SetFood(1, "0.2"));
    ASSERT_NO_FATAL_FAILURE(Carry(1, "berries"));
    const auto before = Hands(1).items;
    ASSERT_TRUE(before.front());
    ASSERT_EQ(Do(1, Kind::Eat, Eye(1)), Result::Spoiled);
    EXPECT_EQ(Hands(1).items, before);
    EXPECT_NEAR(Food(1), 200'000, 1'000);
}

TEST_F(SessionEatingTest, WhatIsNotFoodStaysInTheHand) {
    ASSERT_NO_FATAL_FAILURE(SetFood(1, "0.2"));
    const auto stone = std::ranges::find_if(items->Types(), [&](const auto& entry) {
        return items->FindByType(entry.first)->food_milli == 0;
    });
    ASSERT_NE(stone, items->Types().end());
    ASSERT_NO_FATAL_FAILURE(Carry(1, stone->second));
    EXPECT_EQ(Do(1, Kind::Eat, Eye(1)), Result::NotFood);
    EXPECT_TRUE(Hands(1).items[0]);
    EXPECT_NEAR(Food(1), 200'000, 1'000);
}

TEST_F(SessionEatingTest, ALoadedWorldAndTheLiveOneEatAlike) {
    const auto made = session->GetSimulationTickCount();
    ASSERT_NO_FATAL_FAILURE(Carry(1, "cooked-fish"));
    ASSERT_NO_FATAL_FAILURE(SetFood(1, "0.2"));
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(checkpoint,
                                           Support::SessionBodyWorld(root.root_string(),
                                                                     jobs,
                                                                     joined,
                                                                     Species(),
                                                                     [this](GameSession& world) {
                                                                         BeforeOpen(world);
                                                                         world.SetItems(items);
                                                                     }),
                                           root.path(),
                                           report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    const auto* restored = joined.actions().Find(1);
    ASSERT_NE(restored, nullptr);
    const auto carried = Support::Value(restored->items.front());
    EXPECT_EQ(carried.state.made_tick, made);
    for (int i = 0; i < 20; ++i) {
        const auto record = i == 10 ? Next({}, {{1, Input(1, Kind::Eat, Eye(1))}}) : Next();
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
    }
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    EXPECT_NEAR(Food(1), 600'000, 1'000);
    EXPECT_EQ(copy->session().Needs()->Find(SessionBodyKey(1).id)->needs.food, Food(1));
}

// --- Food on the fire, for the players of a shared world ---

class SessionCookingTest : public SessionEatingTest {
protected:
    static std::uint32_t Subject(std::uint32_t id, HearthAction action, std::uint32_t place = 0) {
        return id | static_cast<std::uint32_t>(action) << 8 | place << 16;
    }
    std::uint32_t TypeOf(const char* name) const {
        return items->FindByName(name)->type;
    }
    Hearths& Fires() const {
        return *session->Fires();
    }
    // A hearth within reach of both players. Returns the place the actions aim at.
    Vec3 Light() {
        EXPECT_TRUE(Fires().Place(Ground(100.0f, 101.5f), 1000, 3).ok());
        return Fires().Find(1)->Position();
    }
    Result Tend(std::uint64_t player,
                const Vec3& at,
                HearthAction action,
                std::uint32_t place = 0,
                std::uint32_t id = 1) {
        return Do(player, Kind::TendFire, at, Subject(id, action, place));
    }
    // The thing in the body's hand, as a thrown or picked-up item is: it lies at the feet and
    // the body takes it in its next step.
    void Hold(std::uint64_t player, const char* name) {
        const auto key = SessionBodyKey(player);
        const auto feet = session->BodyParticipantMotion(key);
        if (!feet)
            FAIL() << "expected a body for the player";
        const auto object = session->SpawnGroundObject(TypeOf(name), feet->position, 0, 0);
        ASSERT_NE(object, 0u);
        ASSERT_TRUE(session->GiveGroundItem(key, object));
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Tick());
        ASSERT_NE(session->HeldItemOf(key), nullptr) << name;
    }
    // Every thing of this type: on the fire, carried, in the hand of a body or on the ground.
    std::size_t Count(const char* name) const {
        const auto type = TypeOf(name);
        std::size_t count = 0;
        for (const auto& hearth : Fires().All())
            for (const auto& place : hearth.cook)
                for (std::size_t i = 0; i < place.count; ++i)
                    count += place.items[i].type == type ? 1u : 0u;
        for (const std::uint64_t player : {1u, 2u})
            if (const auto* hands = players.actions().Find(player))
                for (const auto& carried : hands->items)
                    count += carried && carried->type == type ? 1u : 0u;
        for (const auto& held : session->BodyCustody())
            count += held.retained && held.retained->type == type ? 1u : 0u;
        for (const auto& [id, object] : session->GetGroundObjects().objects())
            count += object.type == type ? 1u : 0u;
        return count;
    }
    std::size_t OnGround() const {
        return session->GetGroundObjects().objects().size();
    }
    // The heat that a place has had, set the quick way: through the record of the hearths.
    void Heat(std::size_t place, std::uint32_t units) {
        auto codec = Fires().Module().components.front();
        std::vector<ComponentRecord> records;
        const entt::registry none;
        ASSERT_TRUE(codec.encode(&Fires(), none, records));
        ASSERT_EQ(records.size(), 1u);
        constexpr std::size_t kPlaceBytes = 1 + 4 + 4 * 12;
        const std::size_t first =
            records[0].bytes.size() - luminumbra::game::kCookPlaces * kPlaceBytes;
        for (int i = 0; i < 4; ++i)
            records[0].bytes[first + place * kPlaceBytes + 1 + i] =
                static_cast<char>((units >> (8 * i)) & 0xff);
        std::string reason;
        ASSERT_TRUE(codec.validate(records, reason)) << reason;
        entt::registry entities;
        codec.decode(&Fires(), entities, records);
    }
    // Both ask in the very same tick, in this order.
    void BothAsk(const Vec3& at, std::uint32_t subject) {
        for (const std::uint64_t player : {1u, 2u})
            while (const auto* hands = players.actions().Find(player)) {
                if (session->GetSimulationTickCount() + 1 >= hands->ready_tick)
                    break;
                ASSERT_TRUE(Tick());
            }
        ASSERT_TRUE(Tick({},
                         {{1, Input(1, Kind::TendFire, at, subject)},
                          {2, Input(2, Kind::TendFire, at, subject)}}));
    }
};

TEST_F(SessionCookingTest, AVisitorFeedsTheFireFromThePackAndEveryRefusalKeepsTheFoodWhereItWas) {
    const auto at = Light();
    EXPECT_EQ(Tend(1, at, HearthAction::Give), Result::NothingHeld);
    ASSERT_NO_FATAL_FAILURE(Carry(2, "stone"));
    EXPECT_EQ(Tend(2, at, HearthAction::Give), Result::NotAccepted) << "a stone is no fuel or food";
    EXPECT_TRUE(Hands(2).items[0]) << "and it stays with the player";
    ASSERT_NO_FATAL_FAILURE(Carry(1, "wild-root"));
    ASSERT_EQ(Count("wild-root"), 1u);
    const auto before = Fires().Find(1)->cook;

    // The spit takes fish only (refuses wild-root). Place 4 does not exist. Nothing but a give
    // names a place, and nothing at all may sit in the bits above the place.
    EXPECT_EQ(Tend(1, at, HearthAction::Give, 1), Result::NotAccepted);
    EXPECT_EQ(Tend(1, at, HearthAction::Give, luminumbra::game::kCookPlaces + 1),
              Result::Unsupported);
    EXPECT_EQ(Do(1, Kind::TendFire, at, Subject(1, HearthAction::Give) | 1u << 24),
              Result::Unsupported);
    EXPECT_EQ(Tend(1, at, HearthAction::Collect, 1), Result::Unsupported);
    EXPECT_EQ(Tend(1, at, HearthAction::Give, 0, 2), Result::NothingThere) << "no hearth 2";
    // Food from the future is as good as spoiled.
    auto& slot = const_cast<SessionHands&>(Hands(1)).items.front();
    if (!slot)
        FAIL() << "expected an occupied slot";
    const auto fresh = slot->state;
    slot->state.made_tick = session->GetSimulationTickCount() + 1000;
    EXPECT_EQ(Tend(1, at, HearthAction::Give), Result::Spoiled);
    slot->state = fresh;
    EXPECT_EQ(Fires().Find(1)->cook, before);
    ASSERT_TRUE(Hands(1).items[0]) << "a refusal keeps the food";
    slot.reset();
    ASSERT_NO_FATAL_FAILURE(Carry(1, "raw-fish"));
    EXPECT_EQ(Count("raw-fish"), 1u);

    // The spit takes it, and the pack is empty.
    EXPECT_EQ(Tend(1, at, HearthAction::Give, 1), Result::Done);
    EXPECT_FALSE(Hands(1).items[0]);
    EXPECT_EQ(Fires().Find(1)->cook[0].count, 1u);
    EXPECT_EQ(Count("raw-fish"), 1u);
    // A second fish for the busy spit stays with the player.
    ASSERT_NO_FATAL_FAILURE(Carry(1, "raw-fish"));
    EXPECT_EQ(Tend(1, at, HearthAction::Give, 1), Result::NoRoom);
    ASSERT_TRUE(Hands(1).items[0]);
    EXPECT_EQ(Count("raw-fish"), 2u);
    EXPECT_EQ(Support::Value(Hands(1).items[0]).type, TypeOf("raw-fish"));
}

TEST_F(SessionCookingTest, WhatTheBodyHoldsGoesOntoTheFireBeforeWhatThePlayerCarries) {
    const auto at = Light();
    ASSERT_NO_FATAL_FAILURE(Carry(1, "wild-root"));
    ASSERT_NO_FATAL_FAILURE(Hold(1, "raw-fish"));
    ASSERT_EQ(Tend(1, at, HearthAction::Give), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Fires().Find(1)->cook[0].count, 1u) << "the fish from the hand";
    EXPECT_EQ(Fires().Find(1)->cook[1].count, 0u);
    EXPECT_TRUE(Hands(1).items[0]) << "the root is still carried";
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(1)), nullptr);

    // A hand that holds something the fire does not want does not stop what is carried.
    ASSERT_NO_FATAL_FAILURE(Hold(1, "stone"));
    ASSERT_EQ(Tend(1, at, HearthAction::Give), Result::Done);
    EXPECT_EQ(Fires().Find(1)->cook[1].count, 1u) << "the root went to the embers";
    EXPECT_FALSE(Hands(1).items[0]);
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(1))->type, TypeOf("stone"));
}

TEST_F(SessionCookingTest, TwoPlayersGivingToTheSamePlaceInOneTickLoseAndDoubleNothing) {
    const auto at = Light();
    ASSERT_NO_FATAL_FAILURE(Hold(1, "raw-fish"));
    ASSERT_NO_FATAL_FAILURE(Hold(2, "raw-fish"));
    ASSERT_EQ(Count("raw-fish"), 2u);
    // Both asked while the spit was free; only the accepted hand reservation settles as Done.
    ASSERT_NO_FATAL_FAILURE(BothAsk(at, Subject(1, HearthAction::Give, 1)));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    EXPECT_EQ(Hands(2).last_result, Result::Unavailable);
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Tick());
    EXPECT_EQ(Fires().Find(1)->cook[0].count, 1u);
    EXPECT_EQ(Count("raw-fish"), 2u) << "one fish is on the fire and the other was not lost";
    const bool first = session->HeldItemOf(SessionBodyKey(1)) != nullptr;
    const bool second = session->HeldItemOf(SessionBodyKey(2)) != nullptr;
    EXPECT_NE(first, second) << "the one who came second keeps its fish in the hand";
    EXPECT_EQ(OnGround(), 0u);
}

TEST_F(SessionCookingTest, APlayerWhoLeavesWithAFishOnItsWayToTheFireLosesNoFish) {
    const auto at = Light();
    ASSERT_NO_FATAL_FAILURE(Hold(1, "raw-fish"));
    const auto key = SessionBodyKey(1);
    ASSERT_TRUE(Fires().GiveFromHand(*session, key, 1, at, 1).ok()) << "queued, not yet done";
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    for (int i = 0; i < 6; ++i)
        ASSERT_TRUE(Tick());
    EXPECT_EQ(Count("raw-fish"), 1u) << "neither lost nor on the fire and the ground both";
    EXPECT_EQ(session->HeldItemOf(key), nullptr);
}

TEST_F(SessionCookingTest, ADishWaitsOnTheFireWhileTheHandIsFullOrAlreadyTakingAnother) {
    const auto at = Light();
    ASSERT_TRUE(Fires().Give(1, at, TypeOf("raw-fish"), {}, 0, 1).ok());
    ASSERT_TRUE(Fires().Give(1, at, TypeOf("wild-root"), {}, 0, 2).ok());
    const auto& recipes = items->Cooking()->Recipes();
    ASSERT_NO_FATAL_FAILURE(Heat(0, recipes[0].cook_units));
    ASSERT_NO_FATAL_FAILURE(Heat(1, recipes[1].cook_units));
    const auto cooked = Fires().Find(1)->cook;

    // A full hand cannot take the dish, and the dish does not leave the fire.
    ASSERT_NO_FATAL_FAILURE(Hold(2, "stone"));
    EXPECT_EQ(Tend(2, at, HearthAction::Collect), Result::HandsFull);
    EXPECT_EQ(Fires().Find(1)->cook, cooked);
    EXPECT_EQ(OnGround(), 0u);
    const auto lying = OnGround();

    // The hand is free, but takes only one thing in a tick: the second dish stays on the
    // fire instead of lying beside it as if it was taken.
    const auto key = SessionBodyKey(1);
    ASSERT_TRUE(Fires().CollectToHand(*session, key, 1, at).ok());
    const auto second = Fires().CollectToHand(*session, key, 1, at);
    EXPECT_EQ(second.refusal, HearthRefusal::HandsFull);
    EXPECT_EQ(OnGround(), lying + 1) << "only the dish for the hand exists";
    EXPECT_EQ(Fires().Find(1)->cook[0].count, 0u);
    EXPECT_EQ(Fires().Find(1)->cook[1].count, 1u) << "the second dish never left the fire";
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Tick());
    ASSERT_NE(session->HeldItemOf(key), nullptr);
    EXPECT_EQ(session->HeldItemOf(key)->type, TypeOf("cooked-fish"));
    EXPECT_EQ(OnGround(), lying);
}

TEST_F(SessionCookingTest, TwoPlayersCollectingTheSameDishInOneTickGetOneDish) {
    const auto at = Light();
    EXPECT_EQ(Tend(1, at, HearthAction::Collect), Result::NothingThere);
    ASSERT_TRUE(Fires().Give(1, at, TypeOf("raw-fish"), {}, 0, 1).ok());
    ASSERT_NO_FATAL_FAILURE(Heat(0, items->Cooking()->Recipes()[0].cook_units));
    EXPECT_EQ(Tend(1, at, HearthAction::Collect, 0, 2), Result::NothingThere) << "no hearth 2";
    ASSERT_NO_FATAL_FAILURE(BothAsk(at, Subject(1, HearthAction::Collect)));
    EXPECT_EQ(Hands(1).last_result, Result::Done);
    EXPECT_EQ(Hands(2).last_result, Result::NothingThere);
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Tick());
    EXPECT_EQ(Count("cooked-fish"), 1u);
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(2)), nullptr);
    EXPECT_EQ(Fires().Find(1)->cook[0], CookPlace{});
}

TEST_F(SessionCookingTest, ABurntDishComesOutAsBurntFood) {
    const auto at = Light();
    ASSERT_TRUE(Fires().Give(1, at, TypeOf("raw-fish"), {}, 0, 1).ok());
    const auto& recipe = items->Cooking()->Recipes()[0];
    ASSERT_NO_FATAL_FAILURE(Heat(0, recipe.cook_units + recipe.burn_units));
    ASSERT_EQ(Tend(1, at, HearthAction::Collect), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick());
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(1))->type, TypeOf("burnt-food"));
    EXPECT_EQ(Count("cooked-fish"), 0u);
    EXPECT_EQ(Fires().Find(1)->cook[0], CookPlace{});
}

} // namespace
