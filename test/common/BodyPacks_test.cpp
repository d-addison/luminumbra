// The packs of the players: places and stacks, the hand, saves, joining players and leaving.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/MakingTable.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Result = SessionActionResult;

std::shared_ptr<const ItemCatalogue> Shipped() {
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

void WithItems(GameSession& world) {
    std::string error;
    world.SetItems(Shipped());
    if (!world.RegisterPlayModules(error))
        throw std::runtime_error(error);
}

using Counts = std::map<std::string, std::uint32_t>;
// Every serialized item (cell or socketed tool) with its whole state.
using Individuals = std::vector<std::pair<std::string, Box::ItemState>>;

const std::string& CellName() {
    static const auto name = Shipped()->CellItem()->container_id;
    return name;
}
const std::string& SpadeName() {
    static const auto name = Shipped()->FindByName("relic-spade")->container_id;
    return name;
}
Box::ItemState CellState(std::uint64_t serial, std::uint16_t charge, std::uint16_t progress = 0) {
    return {.cell = {.serial = serial, .charge = charge, .progress = progress}};
}

class BodyPacksTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 104.0f, 100.0f))}));
        ASSERT_TRUE(Wait(10));
    }
    bool Tick(std::vector<SessionEvent> events = {}) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*session, avatars, players, record);
    }
    bool Wait(int ticks) {
        for (int i = 0; i < ticks; ++i)
            if (!Tick())
                return false;
        return true;
    }
    BodyPacks& Packs() const {
        return *session->Packs();
    }
    void Give(std::uint64_t player,
              std::size_t slot,
              const char* item,
              std::uint32_t count,
              Box::ItemState state = {}) const {
        auto pack = Packs().Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count, state};
        ASSERT_TRUE(Packs().Set(SessionBodyKey(player).id, pack));
    }
    Box::ItemStack Place(std::uint64_t player, std::size_t slot) const {
        return Packs().Of(SessionBodyKey(player).id).slots[slot];
    }
    // One act, and the tick in which the hand changes.
    // An item that is more than its kind is chosen by the guard, never by its tag alone.
    Result
    Do(std::uint64_t player, const PackRequest& request, const SessionGuard* guard = nullptr) {
        const auto result = Packs().Use(SessionBodyKey(player), request, std::nullopt, guard);
        EXPECT_TRUE(Wait(2));
        return result;
    }
    Result Socket(std::uint64_t player, SessionActionKind kind, const SessionGuard& guard) {
        const auto result = Packs().Socket(SessionBodyKey(player), kind, guard);
        EXPECT_TRUE(Wait(2));
        return result;
    }
    // Hands the item of a place to the player, named by its serial.
    Result Take(std::uint64_t player, std::uint8_t place, std::uint64_t serial) {
        const SessionGuard guard{.place = place, .place_serial = serial};
        return Do(player,
                  {PackAct::Hold, place, 0, ContainerItemTag(Place(player, place).item_id)},
                  &guard);
    }
    // The whole of what a player has in the pack and the hand, to compare after a refusal.
    std::tuple<Box::ItemStore, std::uint64_t, std::uint32_t, Box::ItemState>
    Whole(std::uint64_t player) const {
        const auto* held = Held(player);
        return {Packs().Of(SessionBodyKey(player).id),
                held ? held->id : 0,
                held ? held->type : 0,
                held ? held->state : Box::ItemState{}};
    }
    // Every cell wherever it is (loose, in a tool, in the hand, on the ground) with all its state.
    static std::map<std::uint64_t, decltype(Box::ItemState{}.cell)>
    CellsOf(const GameSession& game) {
        std::map<std::uint64_t, decltype(Box::ItemState{}.cell)> cells;
        for (const auto& [name, state] : IndividualsOf(game)) {
            if (state.cell.serial != 0) {
                EXPECT_TRUE(cells.emplace(state.cell.serial, state.cell).second)
                    << "cell " << state.cell.serial << " exists twice";
            }
        }
        return cells;
    }
    const GroundObject* Held(std::uint64_t player) const {
        return session->HeldItemOf(SessionBodyKey(player));
    }
    // The packs that somebody left behind.
    static std::vector<const Box::ContainerComponent*> Left(const GameSession& game) {
        std::vector<const Box::ContainerComponent*> left;
        const auto& all = *game.PlacedContainers();
        for (const auto& placed : all.All())
            if (const auto* state = all.StateOf(placed);
                state && state->definition_id == WorldContainers::kLeftPack)
                left.push_back(state);
        return left;
    }
    // Everything in packs, in left packs, in hands and on the ground.
    static Counts Everything(const GameSession& game) {
        Counts counts;
        const auto add = [&](std::uint32_t type) {
            const auto* item = Shipped()->FindByType(type);
            ++counts[item ? item->container_id : "?"];
        };
        for (const auto& pack : game.Packs()->All())
            for (const auto& stack : pack.store.slots)
                if (!stack.empty())
                    counts[stack.item_id] += stack.count;
        for (const auto* state : Left(game))
            for (const auto& stack : state->store.slots)
                if (!stack.empty())
                    counts[stack.item_id] += stack.count;
        for (const auto& held : game.BodyCustody())
            if (held.retained)
                add(held.retained->type);
        for (const auto& [id, object] : game.GetGroundObjects().objects())
            add(object.type);
        return counts;
    }
    // Every serialized item wherever it is, sorted, so that two lists compare whole states.
    static Individuals IndividualsOf(const GameSession& game) {
        Individuals all;
        const auto add = [&](const std::string& name, const Box::ItemState& state) {
            if (state.Serialized())
                all.emplace_back(name, state);
        };
        const auto stacks = [&](const Box::ItemStore& store) {
            for (const auto& stack : store.slots)
                if (!stack.empty())
                    add(stack.item_id, stack.state);
        };
        for (const auto& pack : game.Packs()->All())
            stacks(pack.store);
        for (const auto* state : Left(game))
            stacks(state->store);
        const auto object = [&](const GroundObject& thing) {
            const auto* item = Shipped()->FindByType(thing.type);
            add(item ? item->container_id : "?", thing.state);
        };
        for (const auto& held : game.BodyCustody())
            if (held.retained)
                object(*held.retained);
        for (const auto& [id, thing] : game.GetGroundObjects().objects())
            object(thing);
        std::ranges::sort(all, [](const auto& a, const auto& b) {
            return std::tie(a.second.tool_serial, a.second.cell.serial) <
                   std::tie(b.second.tool_serial, b.second.cell.serial);
        });
        return all;
    }
};

TEST(PackRequestTest, ARequestSurvivesItsActionAndItsCommand) {
    const PackRequest request{PackAct::Arrange, 11, 4, ContainerItemTag("wild_root")};
    EXPECT_EQ(PackRequestOf(PackAct::Arrange, PackSubject(request)), request);
    EXPECT_EQ(PackCommand({PackAct::Hold, 3, 0, 7}), "pack.use hold 3 0 7");
    EXPECT_EQ(PackCommand({PackAct::Make, 0, 0, 5}), "pack.use make 0 0 5");
    EXPECT_EQ(PackRequestOf(PackAct::Repair, PackSubject({PackAct::Repair, 4, 0, 9})),
              (PackRequest{PackAct::Repair, 4, 0, 9}));
}

TEST_F(BodyPacksTest, AnItemGoesFromThePackToTheHandAndBack) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "log", 2));
    const auto before = Everything(*session);
    const auto log = ContainerItemTag("log");
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::NothingHeld);
    EXPECT_EQ(Do(1, {PackAct::Hold, 3, 0, log}), Result::NothingThere);
    EXPECT_EQ(Do(1, {PackAct::Hold, 2, 0, ContainerItemTag("stone")}), Result::NothingThere)
        << "another item than the player saw";
    EXPECT_EQ(Do(1, {PackAct::Hold, 12, 0, log}), Result::Unsupported);
    ASSERT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Place(1, 2).count, 1u);
    EXPECT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::HandsFull);
    EXPECT_EQ(Everything(*session), before);
    ASSERT_EQ(Do(1, {PackAct::Stow}), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Place(1, 2).count, 2u) << "with its own kind";
    EXPECT_EQ(Everything(*session), before);
    EXPECT_TRUE(Place(2, 2).empty()) << "everybody has a pack of their own";
}

TEST_F(BodyPacksTest, AFullPackRefusesAndTheHandKeepsItsItem) {
    const auto* log = Shipped()->FindByContainerId("log");
    ASSERT_NE(log, nullptr);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 0, 0, ContainerItemTag("log")}), Result::Done);
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "log", log->stack));
    const auto before = Everything(*session);
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::NoRoom);
    EXPECT_NE(Held(1), nullptr);
    EXPECT_EQ(Everything(*session), before);
    ASSERT_NO_FATAL_FAILURE(Give(1, 7, "log", log->stack - 1));
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::Done);
    EXPECT_EQ(Place(1, 7).count, log->stack);
}

TEST_F(BodyPacksTest, PlacesJoinTheSameKindAndSwapAnother) {
    const auto limit = Shipped()->FindByContainerId("stone")->stack;
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "stone", 3));
    ASSERT_NO_FATAL_FAILURE(Give(1, 1, "stone", limit - 1));
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "berries", 4));
    const auto stone = ContainerItemTag("stone");
    ASSERT_EQ(Do(1, {PackAct::Arrange, 0, 1, stone}), Result::Done);
    EXPECT_EQ(Place(1, 0).count, 2u);
    EXPECT_EQ(Place(1, 1).count, limit);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 0, 1, stone}), Result::NoRoom);
    ASSERT_EQ(Do(1, {PackAct::Arrange, 0, 2, stone}), Result::Done);
    EXPECT_EQ(Place(1, 0).item_id, "berries");
    EXPECT_EQ(Place(1, 2).item_id, "stone");
    ASSERT_EQ(Do(1, {PackAct::Arrange, 2, 11, stone}), Result::Done);
    EXPECT_TRUE(Place(1, 2).empty());
    EXPECT_EQ(Place(1, 11).count, 2u);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 11, 11, stone}), Result::Unsupported);
}

TEST_F(BodyPacksTest, SingleItemsOfOneKindTradePlacesAndKeepTheirOwnState) {
    const auto first = CellState(41, 30, 5), second = CellState(42, 90);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, CellName().c_str(), 1, first));
    ASSERT_NO_FATAL_FAILURE(Give(1, 1, CellName().c_str(), 1, second));
    const auto before = IndividualsOf(*session);
    const auto cell = ContainerItemTag(CellName());
    // Two cells have the same tag: only the serial says which one is meant.
    const SessionGuard unknown{.place = 0, .place_serial = 99};
    const SessionGuard wrong_place{.place = 1, .place_serial = 41};
    const auto kept = Whole(1);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 0, 1, cell}), Result::Stale) << "no serial named";
    EXPECT_EQ(Do(1, {PackAct::Arrange, 0, 1, cell}, &unknown), Result::Stale);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 0, 1, cell}, &wrong_place), Result::Stale);
    EXPECT_EQ(Whole(1), kept) << "a refusal changes nothing";
    const SessionGuard at_first{.place = 0, .place_serial = 41};
    ASSERT_EQ(Do(1, {PackAct::Arrange, 0, 1, cell}, &at_first), Result::Done);
    EXPECT_EQ(Place(1, 0), (Box::ItemStack{CellName(), 1, second}));
    EXPECT_EQ(Place(1, 1), (Box::ItemStack{CellName(), 1, first}));
    EXPECT_EQ(IndividualsOf(*session), before);
    // Onto an empty place, and back again.
    const SessionGuard now_second{.place = 1, .place_serial = 41};
    ASSERT_EQ(Do(1, {PackAct::Arrange, 1, 9, cell}, &now_second), Result::Done);
    EXPECT_TRUE(Place(1, 1).empty());
    EXPECT_EQ(Place(1, 9), (Box::ItemStack{CellName(), 1, first}));
    const SessionGuard moved{.place = 9, .place_serial = 41};
    EXPECT_EQ(Do(1, {PackAct::Arrange, 9, 9, cell}, &moved), Result::Unsupported);
    EXPECT_EQ(IndividualsOf(*session), before);
}

TEST_F(BodyPacksTest, APackRefusesTheSameSerialTwice) {
    const auto id = SessionBodyKey(1).id;
    const auto cell = CellState(51, 20);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, CellName().c_str(), 1, cell));
    const auto before = Packs().Of(id);
    auto copy = before;
    copy.slots[5] = {CellName(), 1, cell};
    EXPECT_FALSE(Packs().Set(id, copy)) << "the same cell in two places";
    copy.slots[5] = {SpadeName(), 1, {.tool_serial = 52, .cell = cell.cell}};
    EXPECT_FALSE(Packs().Set(id, copy)) << "the cell loose and in a tool";
    copy.slots[5] = {SpadeName(), 1, {.tool_serial = 51}};
    EXPECT_FALSE(Packs().Set(id, copy)) << "a tool with the serial of the cell";
    copy.slots[5] = {SpadeName(), 1, {.tool_serial = 52, .cell = CellState(53, 20).cell}};
    EXPECT_TRUE(Packs().Set(id, copy)) << "different serials are fine";
    EXPECT_FALSE(Packs().Set(id,
                             [&] {
                                 auto big = copy;
                                 big.slots[5].count = 2;
                                 return big;
                             }()))
        << "a stack of two tools";
    EXPECT_EQ(Packs().Of(id).slots, copy.slots) << "refusals changed nothing";
    // A cell that is not a cell at all.
    copy.slots[6] = {CellName(), 1, {}};
    EXPECT_FALSE(Packs().Set(id, copy));
}

TEST_F(BodyPacksTest, ACellKeepsItsStateThroughHandAndPackAndAFullPackRefuses) {
    const auto state = CellState(61, 73, 400);
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, CellName().c_str(), 1, state));
    const auto before = IndividualsOf(*session);
    ASSERT_EQ(before.size(), 1u);
    EXPECT_EQ(Take(1, 3, 62), Result::Stale) << "another serial than the one there";
    EXPECT_EQ(Do(1, {PackAct::Hold, 3, 0, ContainerItemTag(CellName())}), Result::Stale)
        << "a cell is never taken by its tag alone";
    EXPECT_EQ(Held(1), nullptr);
    ASSERT_EQ(Take(1, 3, 61), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state, state);
    EXPECT_TRUE(Place(1, 3).empty()) << "one cell, in one place";
    EXPECT_EQ(IndividualsOf(*session), before);
    // The pack fills with other things; the hand then keeps the cell.
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "log", 1));
    const SessionGuard stow{.held = Held(1)->id, .place_serial = 61};
    EXPECT_EQ(Do(1, {PackAct::Stow}, &stow), Result::NoRoom);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state, state);
    EXPECT_EQ(IndividualsOf(*session), before);
    ASSERT_NO_FATAL_FAILURE(Give(1, 8, "", 0));
    const SessionGuard other_object{.held = Held(1)->id + 1, .place_serial = 61};
    const SessionGuard other_serial{.held = Held(1)->id, .place_serial = 62};
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::Stale) << "no guard for an item with a serial";
    EXPECT_EQ(Do(1, {PackAct::Stow}, &other_object), Result::Stale);
    EXPECT_EQ(Do(1, {PackAct::Stow}, &other_serial), Result::Stale);
    EXPECT_NE(Held(1), nullptr);
    ASSERT_EQ(Do(1, {PackAct::Stow}, &stow), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Place(1, 8), (Box::ItemStack{CellName(), 1, state}));
    EXPECT_EQ(IndividualsOf(*session), before);
}

// A spade with a cell in its socket (or none), in the hand of player 1.
#define HOLD_SPADE(tool, cell_state, place)                                                        \
    do {                                                                                           \
        ASSERT_NO_FATAL_FAILURE(                                                                   \
            Give(1, place, SpadeName().c_str(), 1, {.tool_serial = tool, .cell = cell_state}));    \
        ASSERT_EQ(Take(1, place, tool), Result::Done);                                             \
        ASSERT_NE(Held(1), nullptr);                                                               \
    } while (false)

TEST_F(BodyPacksTest, ACellGoesIntoAToolAndBackOutWithItsWholeState) {
    const auto cell = CellState(71, 80, 6);
    HOLD_SPADE(70, Box::ItemState{}.cell, 0);
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, cell));
    const auto cells = CellsOf(*session);
    ASSERT_EQ(cells.size(), 1u);
    const auto held = Held(1)->id;

    const SessionGuard install{.held = held, .tool_serial = 70, .place = 4, .place_serial = 71};
    ASSERT_EQ(Socket(1, SessionActionKind::InstallCell, install), Result::Done);
    EXPECT_EQ(Held(1)->id, held) << "the same object in the hand";
    EXPECT_EQ(Held(1)->state.tool_serial, 70u);
    EXPECT_EQ(Held(1)->state.cell, cell.cell);
    EXPECT_TRUE(Place(1, 4).empty()) << "one cell, in one place";
    EXPECT_EQ(CellsOf(*session), cells);
    // The same request again names a cell that is not there any more.
    const auto kept = Whole(1);
    EXPECT_EQ(Socket(1, SessionActionKind::InstallCell, install), Result::Stale);
    EXPECT_EQ(Whole(1), kept);

    const SessionGuard eject{.held = held, .tool_serial = 70, .socket_cell = 71, .place = 9};
    ASSERT_EQ(Socket(1, SessionActionKind::EjectCell, eject), Result::Done);
    EXPECT_EQ(Held(1)->state.cell, Box::ItemState{}.cell);
    EXPECT_EQ(Place(1, 9), (Box::ItemStack{CellName(), 1, cell}));
    EXPECT_EQ(CellsOf(*session), cells);
    EXPECT_EQ(Socket(1, SessionActionKind::EjectCell, eject), Result::Stale) << "nothing in it now";
}

TEST_F(BodyPacksTest, AFullPackStillSwapsAndNeverEjectsIntoARefusedPlace) {
    const auto inside = CellState(71, 80, 6), spare = CellState(72, 15);
    HOLD_SPADE(70, inside.cell, 0);
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, spare));
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot) {
        if (slot != 4) {
            ASSERT_NO_FATAL_FAILURE(Give(1, slot, "log", 1));
        }
    }
    const auto cells = CellsOf(*session);
    ASSERT_EQ(cells.size(), 2u);
    const auto held = Held(1)->id;
    // No free place: an ejection has nowhere to go, and the cell stays where it is.
    const SessionGuard eject{.held = held, .tool_serial = 70, .socket_cell = 71, .place = 4};
    const auto kept = Whole(1);
    EXPECT_EQ(Socket(1, SessionActionKind::EjectCell, eject), Result::Stale);
    EXPECT_EQ(Whole(1), kept);
    // A swap uses the place of the cell that comes in.
    const SessionGuard swap{
        .held = held, .tool_serial = 70, .socket_cell = 71, .place = 4, .place_serial = 72};
    ASSERT_EQ(Socket(1, SessionActionKind::SwapCell, swap), Result::Done);
    EXPECT_EQ(Held(1)->state.cell, spare.cell);
    EXPECT_EQ(Place(1, 4), (Box::ItemStack{CellName(), 1, inside}));
    EXPECT_EQ(CellsOf(*session), cells);
    // A swap that names the cell already out of the tool, or a socket that is not what was seen.
    EXPECT_EQ(Socket(1, SessionActionKind::SwapCell, swap), Result::Stale);
    EXPECT_EQ(Held(1)->state.cell, spare.cell);
}

TEST_F(BodyPacksTest, TwoToolsTradeTheirCellsAndAnEmptyToolTakesOne) {
    const auto mine = CellState(71, 80), theirs = CellState(73, 20, 9);
    HOLD_SPADE(70, mine.cell, 0);
    ASSERT_NO_FATAL_FAILURE(
        Give(1, 2, SpadeName().c_str(), 1, {.tool_serial = 72, .cell = theirs.cell}));
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, SpadeName().c_str(), 1, {.tool_serial = 74}));
    const auto cells = CellsOf(*session);
    ASSERT_EQ(cells.size(), 2u);
    const auto held = Held(1)->id;
    const SessionGuard trade{.held = held,
                             .tool_serial = 70,
                             .socket_cell = 71,
                             .place = 2,
                             .place_serial = 72,
                             .place_cell = 73};
    const SessionGuard stale{.held = held,
                             .tool_serial = 70,
                             .socket_cell = 71,
                             .place = 2,
                             .place_serial = 72,
                             .place_cell = 75};
    const auto kept = Whole(1);
    EXPECT_EQ(Socket(1, SessionActionKind::SwapToolCells, stale), Result::Stale);
    EXPECT_EQ(Whole(1), kept);
    ASSERT_EQ(Socket(1, SessionActionKind::SwapToolCells, trade), Result::Done);
    EXPECT_EQ(Held(1)->state.cell, theirs.cell);
    EXPECT_EQ(Place(1, 2).state.cell, mine.cell);
    EXPECT_EQ(Place(1, 2).state.tool_serial, 72u);
    EXPECT_EQ(CellsOf(*session), cells);
    // The other spade has an empty socket: the cell of the hand moves over and the hand's is empty.
    const SessionGuard move{
        .held = held, .tool_serial = 70, .socket_cell = 73, .place = 3, .place_serial = 74};
    ASSERT_EQ(Socket(1, SessionActionKind::SwapToolCells, move), Result::Done);
    EXPECT_EQ(Held(1)->state.cell, Box::ItemState{}.cell);
    EXPECT_EQ(Place(1, 3).state.cell, theirs.cell);
    EXPECT_EQ(CellsOf(*session), cells);
}

TEST_F(BodyPacksTest, WhatCannotBeUsedIsRefusedAndChangesNothing) {
    const auto damaged = [] {
        auto cell = CellState(72, 40, 3);
        cell.cell.damaged = 1;
        return cell;
    }();
    HOLD_SPADE(70, Box::ItemState{}.cell, 0);
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, damaged));
    ASSERT_NO_FATAL_FAILURE(Give(1, 5, "log", 1));
    const auto held = Held(1)->id;
    const auto kept = Whole(1);
    const auto cells = CellsOf(*session);
    const auto refused = [&](SessionActionKind kind, const SessionGuard& guard, Result expected) {
        EXPECT_EQ(Socket(1, kind, guard), expected) << static_cast<int>(kind);
        EXPECT_EQ(Whole(1), kept) << "a refusal changes nothing";
        EXPECT_EQ(CellsOf(*session), cells);
    };
    const SessionGuard install{.held = held, .tool_serial = 70, .place = 4, .place_serial = 72};
    refused(SessionActionKind::InstallCell, install, Result::NotUsable);
    // Not the cell that was seen, not the tool that was seen, not the object in the hand.
    auto guard = install;
    guard.place_serial = 99;
    refused(SessionActionKind::InstallCell, guard, Result::Stale);
    guard = install;
    guard.tool_serial = 71;
    refused(SessionActionKind::InstallCell, guard, Result::Stale);
    guard = install;
    guard.held = held + 1;
    refused(SessionActionKind::InstallCell, guard, Result::Stale);
    guard = install;
    guard.place = 5; // the place holds a log
    refused(SessionActionKind::InstallCell, guard, Result::Stale);
    // Something else in the hand: no socket. Nothing in the hand at all.
    const SessionGuard stow{.held = held, .place_serial = 70};
    ASSERT_EQ(Do(1, {PackAct::Stow}, &stow), Result::Done);
    ASSERT_NO_FATAL_FAILURE(Give(1, 6, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 6, 0, ContainerItemTag("log")}), Result::Done);
    const auto log = Whole(1);
    const SessionGuard on_log{
        .held = Held(1)->id, .tool_serial = 70, .place = 4, .place_serial = 72};
    EXPECT_EQ(Socket(1, SessionActionKind::InstallCell, on_log), Result::NoSocket);
    EXPECT_EQ(Whole(1), log);
    ASSERT_EQ(Do(1, {PackAct::Stow}), Result::Done);
    EXPECT_EQ(Socket(1, SessionActionKind::InstallCell, install), Result::NothingHeld);
}

TEST_F(BodyPacksTest, AMealWaitingInTheHandKeepsTheHandAndThePackAsTheyWere) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, CellState(72, 40)));
    ASSERT_NO_FATAL_FAILURE(Give(1, 7, "berries", 1));
    ASSERT_EQ(session
                  ->SubmitCommand("needs.set " + std::to_string(SessionBodyKey(1).id) + " 1 0 0.2",
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(Wait(2));
    ASSERT_EQ(Do(1, {PackAct::Hold, 7, 0, ContainerItemTag("berries")}), Result::Done);
    ASSERT_EQ(session->EatHeldItem(SessionBodyKey(1), session->GetSimulationTickCount()),
              Result::Done);
    ASSERT_TRUE(session->HandRequestPending(SessionBodyKey(1)))
        << "the meal is settled at the next step of the body";
    const auto kept = Whole(1);
    const auto cells = CellsOf(*session);
    const SessionGuard install{
        .held = Held(1)->id, .tool_serial = 70, .place = 4, .place_serial = 72};
    EXPECT_EQ(Packs().Socket(SessionBodyKey(1), SessionActionKind::InstallCell, install),
              Result::Contested);
    EXPECT_EQ(Whole(1), kept);
    EXPECT_EQ(CellsOf(*session), cells);
}

TEST_F(BodyPacksTest, ARepairNeedsADamagedCellAndTheMaterialAndMakesNothing) {
    const auto* catalogue = Shipped().get();
    const auto* material = catalogue->FindByName(catalogue->CellItem()->repair_material);
    ASSERT_NE(material, nullptr);
    auto broken = CellState(72, 33, 8);
    broken.cell.damaged = 1;
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, broken));
    const auto cells = CellsOf(*session);
    const SessionGuard repair{.place = 4, .place_serial = 72};
    const auto kept = Whole(1);
    EXPECT_EQ(Socket(1, SessionActionKind::RepairCell, repair), Result::NoMaterial);
    EXPECT_EQ(Whole(1), kept);
    ASSERT_NO_FATAL_FAILURE(Give(1, 6, material->container_id.c_str(), 2));
    const SessionGuard wrong_place{.place = 3, .place_serial = 72};
    const SessionGuard wrong_serial{.place = 4, .place_serial = 73};
    const auto stocked = Whole(1);
    EXPECT_EQ(Socket(1, SessionActionKind::RepairCell, wrong_place), Result::Stale);
    EXPECT_EQ(Socket(1, SessionActionKind::RepairCell, wrong_serial), Result::Stale);
    EXPECT_EQ(Whole(1), stocked);
    ASSERT_EQ(Socket(1, SessionActionKind::RepairCell, repair), Result::Done);
    auto fixed = broken;
    fixed.cell.damaged = 0;
    EXPECT_EQ(Place(1, 4), (Box::ItemStack{CellName(), 1, fixed}))
        << "serial, charge and progress kept";
    EXPECT_EQ(Place(1, 6).count, 1u) << "one unit of the material goes";
    EXPECT_EQ(CellsOf(*session).at(72).charge, 33);
    EXPECT_EQ(CellsOf(*session).size(), cells.size());
    EXPECT_EQ(Socket(1, SessionActionKind::RepairCell, repair), Result::NotUsable)
        << "nothing to repair";
    EXPECT_EQ(Place(1, 6).count, 1u);
}

TEST_F(BodyPacksTest, ACrankedCellKeepsItsSerialAndTheCooldownAndTheCapacityHold) {
    const auto* rules = Shipped()->CellItem()->cell ? &*Shipped()->CellItem()->cell : nullptr;
    ASSERT_NE(rules, nullptr);
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, CellName().c_str(), 1, CellState(72, 10)));
    ASSERT_EQ(Take(1, 4, 72), Result::Done);
    const auto held = Held(1)->id;
    const SessionGuard crank{.held = held, .place_serial = 72};
    ASSERT_EQ(Socket(1, SessionActionKind::CrankCell, crank), Result::Done);
    const auto after = Held(1)->state;
    EXPECT_EQ(after.cell.serial, 72u);
    EXPECT_EQ(after.tool_serial, 0u);
    EXPECT_NE(after.cell, CellState(72, 10).cell) << "the turn is paid in progress or in charge";
    EXPECT_GE(after.cell.charge, 10);
    EXPECT_EQ(Socket(1, SessionActionKind::CrankCell, crank), Result::TooSoon);
    EXPECT_EQ(Held(1)->state, after) << "a turn that is too soon changes nothing";
    const SessionGuard other{.held = held, .place_serial = 73};
    EXPECT_EQ(Socket(1, SessionActionKind::CrankCell, other), Result::Stale);
    ASSERT_TRUE(Wait(rules->crank_cooldown_ticks + 1));
    ASSERT_EQ(Socket(1, SessionActionKind::CrankCell, crank), Result::Done);
    // A full cell takes no turn, and a cell that was not charged by the turn is not made.
    auto full = Held(1)->state;
    ASSERT_NE(session->HeldItemStateForEdit(SessionBodyKey(1), held), nullptr);
    full.cell.charge = rules->capacity;
    full.cell.progress = 0;
    full.cell.last_turn_plus_one = 0;
    *session->HeldItemStateForEdit(SessionBodyKey(1), held) = full;
    EXPECT_EQ(Socket(1, SessionActionKind::CrankCell, crank), Result::Unavailable);
    EXPECT_EQ(Held(1)->state, full);
}

TEST_F(BodyPacksTest, FoodIsEatenFromThePack) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, "berries", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 5, "stone", 1));
    const auto berries = ContainerItemTag("berries");
    EXPECT_EQ(Do(1, {PackAct::Eat, 5, 0, ContainerItemTag("stone")}), Result::NotFood);
    EXPECT_EQ(Do(1, {PackAct::Eat, 4, 0, berries}), Result::NotHungry);
    EXPECT_EQ(Place(1, 4).count, 2u) << "nothing is wasted";
    ASSERT_EQ(session
                  ->SubmitCommand("needs.set " + std::to_string(SessionBodyKey(1).id) + " 1 0 0.2",
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Do(1, {PackAct::Eat, 4, 0, berries}), Result::Done);
    EXPECT_EQ(Place(1, 4).count, 1u);
}

TEST_F(BodyPacksTest, ALostLinkKeepsThePackAndLeavingPutsItDownWhole) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    ASSERT_NO_FATAL_FAILURE(Give(1, 7, "stone", 5));
    ASSERT_NO_FATAL_FAILURE(Give(2, 0, "stone", 2));
    const auto before = Everything(*session);
    const auto feet = avatars[0].position;
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    EXPECT_EQ(Place(1, 0).count, 3u);
    EXPECT_TRUE(Left(*session).empty());
    ASSERT_TRUE(Tick({{SessionEventKind::Resume, 1, 2, {}}}));
    EXPECT_EQ(Place(1, 0).count, 3u);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 2, {}}}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 2, {}}}));
    EXPECT_TRUE(Place(1, 0).empty());
    EXPECT_TRUE(session->GetGroundObjects().objects().empty()) << "not one object for each piece";
    const auto left = Left(*session);
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0]->store.slots[0].count, 3u);
    EXPECT_EQ(left[0]->store.slots[7].count, 5u);
    const auto at = session->PlacedContainers()->All().front().Position();
    EXPECT_NEAR(at.x, feet.x, 0.1f);
    EXPECT_NEAR(at.y, feet.y, 0.5f);
    EXPECT_NEAR(at.z, feet.z, 0.1f);
    EXPECT_EQ(Place(2, 0).count, 2u);
    EXPECT_EQ(Everything(*session), before);
    // Nobody has to be near, and time does not take it.
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, TheHandJoinsTheLeftPackOnlyWhenThePlaceExpires) {
    const auto log = ContainerItemTag("log");
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "log", 1));
    ASSERT_NO_FATAL_FAILURE(Give(2, 2, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_EQ(Do(2, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    ASSERT_NE(Held(2), nullptr);
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_NE(Held(1), nullptr) << "kept with the place";
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_TRUE(session->GetGroundObjects().objects().empty());
    ASSERT_EQ(Left(*session).size(), 1u) << "also when the pack was empty";
    EXPECT_EQ(Left(*session)[0]->store.slots[0].item_id, "log");
    EXPECT_EQ(Left(*session)[0]->store.slots[0].count, 1u);
    EXPECT_EQ(Everything(*session), before);

    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    EXPECT_EQ(session->GetGroundObjects().objects().size(), 1u) << "left by choice";
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, FullStoresKeepDepartingItemsAndFlights) {
    const auto* log = Shipped()->FindByContainerId("log");
    ASSERT_NE(log, nullptr);
    const auto at = avatars.front().position;
    const auto spawn = [&] {
        return session->SpawnGroundObject(log->type, at, log->despawn_after, log->payload);
    };
    const auto belt = spawn();
    ASSERT_NE(belt, 0u);
    SessionTickRecord pick;
    pick.tick = session->GetSimulationTickCount() + 1;
    const auto aim = Support::Value(SessionActionAim(at));
    const SessionAction action{1, SessionActionKind::PickUp, aim, 0};
    pick.inputs.push_back({1, JoinSessionInput(action, {})});
    ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, pick));
    ASSERT_NE(players.actions().Find(1), nullptr);
    ASSERT_EQ(Support::Value(players.actions().Find(1)->items.front()).id, belt);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_EQ(Do(1, hold), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    const auto grip = Held(1)->id;
    const auto stack = Shipped()->FindByContainerId("stone")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "stone", stack));
    ASSERT_NO_FATAL_FAILURE(Give(2, 0, "log", 1));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    const auto flight = Support::Value(session->TakeGroundObject(spawn()));
    auto& thrown = *session->Thrown();
    ASSERT_TRUE(thrown.Launch(1, flight, {0, -1000, 0}));

    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    const auto before = ground;
    auto filler = flight;
    filler.flags = GroundObject::kSettled;
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(filler.id));
    } while (ground.insert(filler));
    ASSERT_EQ(Packs().Use(SessionBodyKey(2), hold), Result::Unavailable);
    ASSERT_EQ(Place(2, 0).count, 1u);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    for (std::uint64_t i = 0; i <= ThrownItems::kMaxTicks; ++i)
        thrown.Step(*session, session->GetSimulationTickCount() + i);
    ASSERT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(players.actions().Find(1), nullptr);
    ASSERT_EQ(session->WaitingDrops().size(), 2u);
    for (const auto id : {belt, grip}) {
        EXPECT_EQ(std::ranges::count(session->WaitingDrops(), id, &GroundObject::id), 1);
        EXPECT_EQ(ground.find(id), nullptr);
    }
    ASSERT_TRUE(thrown.Flies(flight.id));
    EXPECT_EQ(ground.find(flight.id), nullptr);
    ASSERT_TRUE(players.actions().ItemsFit(*session));

    ground = before;
    ASSERT_TRUE(Wait(2));
    EXPECT_TRUE(session->WaitingDrops().empty());
    EXPECT_TRUE(thrown.items().empty());
    for (const auto id : {belt, grip, flight.id})
        EXPECT_NE(ground.find(id), nullptr);
    const auto counts = Everything(*session);
    EXPECT_EQ(counts.at("log"), 4u);
    EXPECT_EQ(counts.at("stone"), BodyPacks::kPlaces * stack);
}

TEST_F(BodyPacksTest, WhatFindsNoRoomInTheLeftPackLiesOnTheGround) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 0, 0, ContainerItemTag("log")}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    const auto stack = Shipped()->FindByContainerId("stone")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "stone", stack));
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_EQ(session->GetGroundObjects().objects().size(), 1u);
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, ALeftPackGoesOnceItIsEmptyAndClosed) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    const auto before = Everything(*session);
    auto& all = *session->PlacedContainers();
    const auto feet = SessionActionAim(avatars[1].position);
    if (!feet) {
        FAIL() << "nobody stands there";
        return;
    }
    const auto id = all.LeavePack(Packs().Of(SessionBodyKey(1).id),
                                  {(*feet)[0] + 500, (*feet)[1] + 3000, (*feet)[2]});
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, Packs().Of(99)));
    EXPECT_NEAR(all.Find(id)->Position().y, avatars[1].position.y, 0.5f) << "it does not float";
    ASSERT_TRUE(Wait(3));
    const auto use = [&](ContainerAct act) {
        const auto answer = all.Use(SessionBodyKey(2), {act, id});
        EXPECT_TRUE(Wait(2));
        return answer;
    };
    ASSERT_EQ(use(ContainerAct::Open), ContainerAnswer::Done);
    ASSERT_EQ(use(ContainerAct::TakeAll), ContainerAnswer::Done);
    EXPECT_NE(all.Find(id), nullptr) << "still open";
    EXPECT_EQ(Place(2, 0).count, 3u);
    ASSERT_EQ(use(ContainerAct::Close), ContainerAnswer::Done);
    EXPECT_EQ(all.Find(id), nullptr);
    EXPECT_TRUE(Left(*session).empty());
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, AFullPackCanBeLeft) {
    std::size_t slot = 0;
    std::uint64_t serial = 100;
    // Place cells and socketed tools first so all shipped individual items fit in the pack.
    for (const bool individual_only : {true, false}) {
        for (const auto& [type, id] : Shipped()->Types()) {
            const auto* item = Shipped()->FindByType(type);
            if (!item || item->payload != 0 || slot >= BodyPacks::kPlaces)
                continue;
            const bool individual = item->cell || item->socket;
            if (individual != individual_only)
                continue;
            // Cells and socketed tools are individual items: each leaves with its own serial,
            // charge and installed cell.
            Box::ItemState state;
            if (item->cell) {
                state = CellState(++serial, 37, 11);
            } else if (item->socket) {
                const auto tool_serial = ++serial;
                const auto cell_serial = ++serial;
                state = {.tool_serial = tool_serial, .cell = CellState(cell_serial, 64).cell};
            }
            ASSERT_NO_FATAL_FAILURE(
                Give(1, slot++, item->container_id.c_str(), item->stack, state));
        }
    }
    while (slot < BodyPacks::kPlaces)
        ASSERT_NO_FATAL_FAILURE(
            Give(1, slot++, "stone", Shipped()->FindByContainerId("stone")->stack));
    const auto before = Everything(*session);
    const auto individuals = IndividualsOf(*session);
    ASSERT_GE(individuals.size(), 3u) << "the shipped cell and both tools";
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_TRUE(session->Packs()->All().empty());
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(IndividualsOf(*session), individuals) << "same serials, same charge, none new";
}

TEST_F(BodyPacksTest, AJoiningPlayerSeesTheSamePacks) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    ASSERT_NO_FATAL_FAILURE(Give(2, 11, "berries", 7));
    // The host can provision the next player before the join reaches the roster.
    ASSERT_NO_FATAL_FAILURE(Give(3, 3, "log", 4));
    ASSERT_NO_FATAL_FAILURE(Give(3, 4, "log", 3));
    ASSERT_TRUE(Wait(2));
    ASSERT_EQ(Place(3, 3).count, 4u);
    ASSERT_EQ(Place(3, 4).count, 3u);
    ASSERT_TRUE(Left(*session).empty());
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(
        checkpoint,
        Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithItems),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    EXPECT_EQ(Everything(copy->session()), Everything(*session));
    EXPECT_EQ(copy->session().Packs()->Of(SessionBodyKey(2).id).slots[11].count, 7u);
    EXPECT_EQ(joined.Hash(copy->session()), players.Hash(*session));

    SessionTickRecord arrival;
    arrival.tick = session->GetSimulationTickCount() + 1;
    arrival.events = {Support::Arrival(3, Support::StandingEye(*session, 108.0f, 100.0f))};
    ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, arrival));
    ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, arrival));
    const auto provisioned = copy->session().Packs()->Of(SessionBodyKey(3).id);
    EXPECT_EQ(provisioned.slots[3].count, 4u);
    EXPECT_EQ(provisioned.slots[4].count, 3u);
    EXPECT_TRUE(Left(copy->session()).empty());
    EXPECT_EQ(joined.Hash(copy->session()), players.Hash(*session));
}

// A replay is told before its start which recorded packages are scripts that it has to load.
TEST_F(BodyPacksTest, TheContentOfTheGameIsNotAScriptPackage) {
    const auto recorded = session->PackageIdentities();
    ASSERT_FALSE(recorded.empty());
    for (const auto& package : recorded)
        EXPECT_TRUE(GameSession::IsPlayContent(package.id)) << package.id;
    EXPECT_FALSE(GameSession::IsPlayContent("test.breeze"));
}

TEST_F(BodyPacksTest, ASaveKeepsEveryPack) {
    session = std::make_unique<GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("Packs", "1337", "default")) << session->GetWorldOpenError();
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "log", 2));
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "stone", 1));
    const auto before = Everything(*session);
    const auto save = root.path() / "packs";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "berries", 9));
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "berries", 9));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(Place(1, 3).count, 2u);
    EXPECT_EQ(Place(5, 0).count, 1u);
}

// Making, wearing and repairing in the pack, for the owner and for a guest alike.
std::uint32_t RecipeNumber(std::string_view id) {
    const auto recipes = Shipped()->Making()->Recipes();
    for (std::size_t i = 0; i < recipes.size(); ++i)
        if (recipes[i].id == id)
            return static_cast<std::uint32_t>(i);
    throw std::runtime_error("No recipe " + std::string(id));
}

TEST_F(BodyPacksTest, MakingTakesItsInputsAndAddsItsOutputForEveryPlayer) {
    for (const std::uint64_t player : {std::uint64_t{1}, std::uint64_t{2}}) {
        ASSERT_NO_FATAL_FAILURE(Give(player, 0, "stone", 2));
        ASSERT_NO_FATAL_FAILURE(Give(player, 1, "stick", 3));
        ASSERT_NO_FATAL_FAILURE(Give(player, 2, "fibre", 1));
        ASSERT_EQ(Do(player, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::Done)
            << player;
        EXPECT_EQ(Place(player, 0).count, 1u);
        EXPECT_EQ(Place(player, 1).count, 2u);
        std::uint32_t knives = 0;
        for (const auto& stack : Packs().Of(SessionBodyKey(player).id).slots)
            if (stack.item_id == "knife")
                knives += stack.count;
        EXPECT_EQ(knives, 1u) << player;
        EXPECT_EQ(Do(player, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::Missing)
            << "the fibre is gone";
    }
}

TEST_F(BodyPacksTest, MakingWithoutRoomOrFireChangesNothing) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "stone", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 1, "stick", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "fibre", 2));
    for (std::size_t place = 3; place < BodyPacks::kPlaces; ++place)
        ASSERT_NO_FATAL_FAILURE(Give(1, place, "basket", 1));
    const auto before = Packs().Of(SessionBodyKey(1).id);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::NoRoom);
    EXPECT_EQ(Packs().Of(SessionBodyKey(1).id), before);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, RecipeNumber("make-digging-stick")}), Result::NeedsFire)
        << "a recipe of the fire, and no fire burns here";
    EXPECT_EQ(Packs().Of(SessionBodyKey(1).id), before);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, 9000}), Result::NothingThere) << "no such recipe";
}

TEST_F(BodyPacksTest, AWornToolIsMendedAndNeverLost) {
    // Four stones, a knife at 10 and a repair of 40 points a stone: 50, 90, then 100 (the cap)
    // with the third stone; the fourth repair finds the knife whole and keeps the last stone.
    Box::ItemStack knife{"knife", 1, {}};
    knife.state.condition = 10;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = knife;
    pack.slots[1] = {"stone", 4, {}};
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    ASSERT_EQ(Shipped()->Making()->RepairGain(), 40u) << "the numbers below are for 40";
    const auto mend = [&] {
        return Do(1, {PackAct::Repair, 0, 0, ContainerItemTag("knife")});
    };
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 50);
    EXPECT_EQ(Place(1, 1).count, 3u);
    EXPECT_EQ(Do(1, {PackAct::Repair, 1, 0, ContainerItemTag("stone")}), Result::NotAccepted)
        << "a stone is no tool";
    EXPECT_EQ(Place(1, 1).count, 3u);
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 90);
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 100) << "40 points on 90 stop at whole";
    EXPECT_EQ(Place(1, 1).count, 1u);
    EXPECT_EQ(mend(), Result::Whole);
    EXPECT_EQ(Place(1, 1).count, 1u) << "a whole tool uses no material";
    EXPECT_EQ(Place(1, 0).item_id, "knife");
}

// A worn-out tool without material to mend it is still in the pack.
TEST_F(BodyPacksTest, AWornOutToolWithoutMaterialStays) {
    Box::ItemStack knife{"knife", 1, {}};
    knife.state.condition = 0;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = knife;
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    EXPECT_EQ(Do(1, {PackAct::Repair, 0, 0, ContainerItemTag("knife")}), Result::Missing);
    EXPECT_EQ(Place(1, 0), knife);
}

TEST_F(BodyPacksTest, ASaveKeepsWearAndTheAgeOfDriedFood) {
    session = std::make_unique<GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("Packs", "1337", "default")) << session->GetWorldOpenError();
    // Food cannot be older than the world, so the world ages first.
    for (int i = 0; i < 10; ++i)
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    const auto made = session->GetSimulationTickCount() - 3;
    ASSERT_GE(session->GetSimulationTickCount(), 4u);
    Box::ItemStack hatchet{"hatchet", 1, {}};
    hatchet.state.condition = 37;
    Box::ItemStack dried{"dried_fish", 4, {}};
    dried.state.made_tick = made;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = hatchet;
    pack.slots[1] = dried;
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    const auto save = root.path() / "worn";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    pack.slots[0] = {};
    pack.slots[1] = {};
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Place(1, 0), hatchet);
    EXPECT_EQ(Place(1, 1), dried);
    const auto* fish = Shipped()->FindByContainerId("dried_fish");
    ASSERT_NE(fish, nullptr);
    EXPECT_FALSE(fish->Spoiled(Place(1, 1).state, made + fish->keep_ticks - 1));
    EXPECT_TRUE(fish->Spoiled(Place(1, 1).state, made + fish->keep_ticks));
}

TEST_F(BodyPacksTest, NobodyFindsThePackOfAStranger) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "log", 2));
    // Player 5 was a guest of a session that nobody can return to.
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "stone", 1));
    const auto before = Everything(*session);
    SessionPlayers host;
    auto own = avatars;
    ASSERT_EQ(own.size(), 2u);
    ASSERT_TRUE(host.AdoptHost(*session, own, own.size()));
    EXPECT_EQ(Place(1, 3).count, 2u);
    EXPECT_TRUE(Place(5, 0).empty());
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST(BodyPacksRecordTest, ImpossibleRecordsAreRefused) {
    BodyPacks packs;
    const auto codec = packs.Module().components.front();
    auto pack = packs.Of(1);
    pack.slots[0] = {"log", 4};
    ASSERT_TRUE(packs.Set(1, pack));
    std::vector<Luminumbra::ComponentRecord> records;
    const entt::registry registry;
    ASSERT_TRUE(codec.encode(codec.state, registry, records));
    ASSERT_EQ(records.size(), 1u);
    std::string reason;
    EXPECT_TRUE(codec.validate_with_state(codec.state, records, reason)) << reason;
    const auto refused = [&](auto change) {
        auto bad = records;
        change(bad.front());
        return !codec.validate_with_state(codec.state, bad, reason);
    };
    EXPECT_TRUE(refused([](auto& record) { record.entity = 0; }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes.pop_back(); }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes.push_back('x'); }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes[0] = 0; })) << "an item without a count";
    EXPECT_TRUE(refused([](auto& record) { record.bytes[3] = 127; })) << "far too many";
    EXPECT_TRUE(refused([](auto& record) { record.bytes[5] = ' '; })) << "no item name";
    EXPECT_TRUE(refused([](auto& record) { record.bytes.at(8) = 101; })) << "bad condition";
    pack.slots[0] = {};
    ASSERT_TRUE(packs.Set(1, pack));
    EXPECT_TRUE(packs.All().empty()) << "an empty pack needs no record";
}

// The bytes of a pack record as the saves before cells wrote them: each place ends in the
// condition and the made tick only.
std::string BeforeCells(const std::string& bytes) {
    std::string out;
    std::size_t at = 0;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot) {
        const auto length = static_cast<std::uint8_t>(bytes.at(at + 4));
        out.append(bytes, at, 5 + length + Box::ItemState::kPreviousBytes);
        at += 5 + length + Box::ItemState::kBytes;
    }
    return out;
}

TEST(BodyPacksRecordTest, CellsInAPackAreKeptWholeAndNamedOnce) {
    BodyPacks packs;
    const auto codec = packs.Module().components.front();
    auto pack = packs.Of(1);
    pack.slots[0] = {"log", 4};
    pack.slots[1] = {CellName(), 1, CellState(61, 73, 400)};
    pack.slots[2] = {SpadeName(), 1, {.tool_serial = 62, .cell = CellState(63, 5).cell}};
    ASSERT_TRUE(packs.Set(1, pack));
    std::vector<Luminumbra::ComponentRecord> records;
    const entt::registry registry;
    ASSERT_TRUE(codec.encode(codec.state, registry, records));
    ASSERT_EQ(records.size(), 1u);
    std::string reason;
    ASSERT_TRUE(codec.validate_with_state(codec.state, records, reason)) << reason;

    BodyPacks loaded;
    const auto reader = loaded.Module().components.front();
    entt::registry entities;
    reader.decode(reader.state, entities, records);
    EXPECT_EQ(loaded.Of(1).slots, pack.slots) << "serials and charge survive a save";

    // The cell of the second place written into the third makes one cell exist twice.
    const auto second = 4 + 1 + 3 + Box::ItemState::kBytes;
    const auto serial_at = [&](std::size_t place, std::size_t name) {
        return place + 5 + name + 17;
    };
    auto copied = records;
    const auto from = serial_at(second, CellName().size());
    const auto third = second + 5 + CellName().size() + Box::ItemState::kBytes;
    const auto to = serial_at(third, SpadeName().size()); // the cell inside the tool
    copied.front().bytes.replace(to, 8, copied.front().bytes, from, 8);
    EXPECT_FALSE(codec.validate_with_state(codec.state, copied, reason))
        << "one cell in two places";
    auto torn = records;
    for (std::size_t i = 0; i < 8; ++i)
        torn.front().bytes.at(from + i) = 0;
    EXPECT_FALSE(codec.validate_with_state(codec.state, torn, reason)) << "charge with no serial";
}

TEST(BodyPacksRecordTest, PackSerialsAreClaimedOnceAcrossEveryOwnerOfTheWorld) {
    BodyPacks packs;
    const auto codec = packs.Module().components.front();
    auto pack = packs.Of(1);
    pack.slots[1] = {CellName(), 1, CellState(61, 73, 400)};
    pack.slots[2] = {SpadeName(), 1, {.tool_serial = 62, .cell = CellState(63, 5).cell}};
    ASSERT_TRUE(packs.Set(1, pack));
    std::vector<Luminumbra::ComponentRecord> records;
    const entt::registry registry;
    ASSERT_TRUE(codec.encode(codec.state, registry, records));
    ASSERT_EQ(records.size(), 1u);
    std::string reason;
    constexpr std::uint64_t kCursor = 64;

    std::set<std::uint64_t> world;
    EXPECT_TRUE(BodyPacks::Admit(records.front(), nullptr, 1000, reason, kCursor, &world))
        << reason;
    EXPECT_EQ(world, (std::set<std::uint64_t>{61, 62, 63}));
    // The world check is what finds a cell that is also on the ground or in a container.
    for (const std::uint64_t taken : {61u, 62u, 63u}) {
        std::set<std::uint64_t> other{taken};
        EXPECT_FALSE(BodyPacks::Admit(records.front(), nullptr, 1000, reason, kCursor, &other))
            << taken;
    }
    // A serial the allocator never handed out is no item of this world.
    std::set<std::uint64_t> fresh;
    EXPECT_FALSE(BodyPacks::Admit(records.front(), nullptr, 1000, reason, 63, &fresh));
    // Without the shared set the record is judged alone, as the earlier layouts were.
    EXPECT_TRUE(BodyPacks::Admit(records.front(), nullptr, 1000, reason)) << reason;
    // The live packs claim the same serials, and so does the claim over all of them.
    std::set<std::uint64_t> live;
    EXPECT_TRUE(packs.ClaimSerials(kCursor, 1000, live));
    EXPECT_EQ(live, world);
    EXPECT_FALSE(packs.ClaimSerials(kCursor, 1000, live)) << "a second claim finds them taken";
}

TEST(BodyPacksRecordTest, PacksSavedBeforeCellsOpenFromDiskWithNoCellAndAreRefusedLive) {
    BodyPacks packs;
    const auto codec = packs.Module().components.front();
    auto pack = packs.Of(1);
    pack.slots[0] = {"log", 4};
    pack.slots[4] = {"stone", 2};
    ASSERT_TRUE(packs.Set(1, pack));
    std::vector<Luminumbra::ComponentRecord> now;
    const entt::registry registry;
    ASSERT_TRUE(codec.encode(codec.state, registry, now));
    ASSERT_EQ(now.size(), 1u);
    auto older = now;
    older.front().bytes = BeforeCells(now.front().bytes);
    ASSERT_LT(older.front().bytes.size(), now.front().bytes.size());

    Luminumbra::ComponentRegistry components;
    ASSERT_EQ(components.Add(std::span(&codec, 1)), Luminumbra::ComponentResult::Ok);
    const auto block = [&](std::vector<Luminumbra::ComponentRecord> records) {
        return std::vector<Luminumbra::ComponentBlock>{{std::string(BodyPacks::kComponent),
                                                        BodyPacks::kPreviousComponentVersion,
                                                        true,
                                                        std::move(records)}};
    };
    std::string error;
    auto live = block(older);
    EXPECT_FALSE(components.Admit(live, error)) << "a live peer must name the same layout";
    auto saved = block(older);
    ASSERT_TRUE(components.Admit(saved, error, true)) << error;
    ASSERT_EQ(saved.size(), 1u);
    EXPECT_EQ(saved.front().version, BodyPacks::kComponentVersion);
    EXPECT_EQ(saved.front().records, now) << "the same places with no serial and no cell";
    // An older record that no older save could have written is refused whole.
    auto cut = older;
    cut.front().bytes.pop_back();
    auto bad = block(cut);
    EXPECT_FALSE(components.Admit(bad, error, true));
    auto long_one = older;
    long_one.front().bytes.push_back('x');
    bad = block(long_one);
    EXPECT_FALSE(components.Admit(bad, error, true));
    // The current layout is read as it is, whatever `saved` says.
    auto current = block(now);
    current.front().version = BodyPacks::kComponentVersion;
    EXPECT_TRUE(components.Admit(current, error, true)) << error;
}

} // namespace
