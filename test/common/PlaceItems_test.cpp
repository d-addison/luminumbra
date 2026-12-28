// Pick-up things of a place are real items put into a running world once: a second call, a
// saved and loaded ledger and a joining player's world never add them a second time, and a
// thing the catalogue does not know is counted and left out of the ledger.

#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/PlaceItems.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/PlaceData.h"
#include "luminumbra_common/world/PlaceSettings.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace places = luminumbra::world::places;
using luminumbra::game::PlaceItemLedger;
using luminumbra::game::PlaceItemResult;
using luminumbra::game::SpawnPlaceItems;
using Luminumbra::world::GameSession;
using Luminumbra::world::GroundObject;

std::shared_ptr<const luminumbra::game::ItemCatalogue> Items() {
    static const auto items = [] {
        std::string error;
        auto read = luminumbra::game::ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!read)
            throw std::runtime_error("Items: " + error);
        return read;
    }();
    return items;
}

void WithItems(GameSession& world) {
    std::string error;
    world.SetItems(Items());
    if (!world.RegisterPlayModules(error))
        throw std::runtime_error(error);
}

const places::Catalogue& Places() {
    static const places::Catalogue catalogue = [] {
        places::Catalogue loaded;
        std::vector<std::string> errors;
        const auto dir =
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "common" / "places";
        if (!places::LoadCatalogue(dir, loaded, errors))
            throw std::runtime_error("places do not load: " +
                                     (errors.empty() ? std::string() : errors.front()));
        return loaded;
    }();
    return catalogue;
}

class PlaceItemsTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    Luminumbra::world::SessionPlayers players;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
    }
    places::GroundQuery Ground() const {
        GameSession* world = session.get();
        return [world](std::int64_t x_mm, std::int64_t z_mm) {
            const float y = world->GetWorldSystem()->GetTerrainHeightAt(
                static_cast<float>(x_mm) / 1000.0f, static_cast<float>(z_mm) / 1000.0f);
            return static_cast<std::int64_t>(std::llround(static_cast<double>(y) * 1000.0));
        };
    }
    std::vector<places::Arrangement> Arranged() const {
        places::PlaceSettings settings;
        std::vector<std::string> errors;
        EXPECT_TRUE(places::ParsePlaceSettings(
            R"({"sites":[{"place":"net-mender-home","x_mm":20000,"z_mm":20000,"quarter_turns":0}]})",
            settings,
            errors));
        const auto ground = Ground();
        for (std::uint64_t seed = 1234; seed < 1400; ++seed) {
            auto arranged = places::ArrangeAll(Places(), settings, seed, ground);
            int visible = 0, hidden = 0, positive = 0, above = 0;
            for (const auto& arrangement : arranged) {
                for (const auto& thing : arrangement.things) {
                    if (thing.kind != places::ThingKind::Item)
                        continue;
                    if (thing.hidden) {
                        ++hidden;
                    } else {
                        ++visible;
                        if (thing.x_mm > 0 && thing.z_mm > 0)
                            ++positive;
                        if (thing.y_mm > ground(thing.x_mm, thing.z_mm) + 100)
                            ++above;
                    }
                }
            }
            if (visible >= 3 && hidden > 0 && positive > 0 && above > 0)
                return arranged;
        }
        return places::ArrangeAll(Places(), settings, 1234, ground);
    }
    // An item thing that lies in view; hidden finds are not put into the world.
    static bool OnTheGround(const places::PlacedThing& thing) {
        return thing.kind == places::ThingKind::Item && !thing.hidden;
    }
    static int ItemThings(const std::vector<places::Arrangement>& arranged) {
        int count = 0;
        for (const auto& arrangement : arranged) {
            for (const auto& thing : arrangement.things)
                count += OnTheGround(thing) ? 1 : 0;
        }
        return count;
    }
    static int HiddenItemThings(const std::vector<places::Arrangement>& arranged) {
        int count = 0;
        for (const auto& arrangement : arranged) {
            for (const auto& thing : arrangement.things)
                count += thing.kind == places::ThingKind::Item && thing.hidden ? 1 : 0;
        }
        return count;
    }
    std::size_t Permanent() const {
        std::size_t count = 0;
        for (const auto& [id, object] : session->GetGroundObjects().objects())
            count += object.despawn_after == 0 ? 1 : 0;
        return count;
    }
    std::set<std::uint64_t> GroundIds() const {
        std::set<std::uint64_t> ids;
        for (const auto& [id, object] : session->GetGroundObjects().objects())
            ids.insert(id);
        return ids;
    }
    void TickPast(std::uint32_t ticks) {
        for (std::uint32_t tick = 0; tick <= ticks + 5; ++tick)
            ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    }
};

TEST_F(PlaceItemsTest, EveryItemThingBecomesOneGroundObjectAndASecondCallAddsNone) {
    const auto arranged = Arranged();
    const int wanted = ItemThings(arranged);
    ASSERT_GT(wanted, 0);
    const auto before = session->GetGroundObjects().objects().size();
    PlaceItemLedger ledger;
    const PlaceItemResult first = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(first.unknown, 0);
    EXPECT_EQ(first.refused, 0);
    EXPECT_EQ(first.spawned, wanted);
    EXPECT_EQ(session->GetGroundObjects().objects().size(),
              before + static_cast<std::size_t>(first.spawned));
    EXPECT_EQ(ledger.spawned.size(), static_cast<std::size_t>(first.spawned));

    const PlaceItemResult second = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(second.spawned, 0);
    EXPECT_EQ(second.already, first.spawned);
    EXPECT_EQ(session->GetGroundObjects().objects().size(),
              before + static_cast<std::size_t>(first.spawned));
}

TEST_F(PlaceItemsTest, ASavedLedgerKeepsAnItemThatWasTakenFromComingBack) {
    const auto arranged = Arranged();
    PlaceItemLedger ledger;
    const auto first = SpawnPlaceItems(*session, arranged, ledger);
    ASSERT_GT(first.spawned, 0);

    // A pick-up removes the object; the ledger, saved and read again, still holds its id.
    const auto id = session->GetGroundObjects().objects().rbegin()->first;
    ASSERT_TRUE(session->TakeGroundObject(id).has_value());
    const auto after_take = session->GetGroundObjects().objects().size();

    PlaceItemLedger loaded;
    std::string error;
    ASSERT_TRUE(PlaceItemLedger::FromJson(ledger.ToJson(), loaded, error)) << error;
    EXPECT_EQ(loaded.spawned, ledger.spawned);
    const auto again = SpawnPlaceItems(*session, arranged, loaded);
    EXPECT_EQ(again.spawned, 0);
    EXPECT_EQ(session->GetGroundObjects().objects().size(), after_take);

    // A world that never had the ledger (a different save) puts the whole set in once more.
    PlaceItemLedger fresh;
    EXPECT_EQ(SpawnPlaceItems(*session, arranged, fresh).spawned, first.spawned);
}

TEST_F(PlaceItemsTest, AnItemTheCatalogueDoesNotKnowIsCountedAndNotRecorded) {
    auto arranged = Arranged();
    ASSERT_FALSE(arranged.empty());
    std::size_t index = arranged.front().things.size();
    for (std::size_t i = 0; i < arranged.front().things.size(); ++i) {
        if (OnTheGround(arranged.front().things[i])) {
            index = i;
            break;
        }
    }
    ASSERT_LT(index, arranged.front().things.size());
    const auto unknown_id = arranged.front().things[index].id;
    arranged.front().things[index].ref = "no_such_item_in_the_catalogue";
    PlaceItemLedger ledger;
    const auto result = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(result.unknown, 1);
    EXPECT_FALSE(ledger.spawned.contains(unknown_id));
}

// The ground objects that came from the arranged item things, matched by position.
struct Spawned {
    std::int64_t x_mm, y_mm, z_mm;
    auto operator<=>(const Spawned&) const = default;
};

TEST_F(PlaceItemsTest, EveryItemRestsWhereTheArrangementPutIt) {
    const auto arranged = Arranged();
    const auto ground = Ground();
    std::multiset<Spawned> wanted;
    int above = 0;
    for (const auto& arrangement : arranged) {
        for (const auto& thing : arrangement.things) {
            if (!OnTheGround(thing))
                continue;
            wanted.insert({thing.x_mm, thing.y_mm, thing.z_mm});
            above += thing.y_mm > ground(thing.x_mm, thing.z_mm) + 100 ? 1 : 0;
        }
    }
    ASSERT_GT(above, 0) << "the home has items on tables and shelves, well above the ground";

    const std::set<std::uint64_t> old_ids = [&] {
        std::set<std::uint64_t> ids;
        for (const auto& [id, object] : session->GetGroundObjects().objects())
            ids.insert(id);
        return ids;
    }();
    PlaceItemLedger ledger;
    ASSERT_EQ(SpawnPlaceItems(*session, arranged, ledger).refused, 0);

    std::multiset<Spawned> got;
    for (const auto& [id, object] : session->GetGroundObjects().objects()) {
        if (old_ids.contains(id))
            continue;
        got.insert({object.x_mm, object.y_mm, object.z_mm});
        EXPECT_TRUE(object.settled()) << "a placed thing never settles onto the terrain again";
        EXPECT_EQ(object.despawn_after, 0u) << "a placed thing never ages out";
    }
    EXPECT_TRUE(got == wanted) << "the spawned positions are the arranged positions";
}

TEST_F(PlaceItemsTest, APlacedItemStaysWhileAnOrdinaryDropAgesOut) {
    auto arranged = Arranged();
    // A seed item has the shortest despawn time of the catalogue (900 ticks).
    const auto* seed_item = Items()->FindByName("farming-seed");
    ASSERT_NE(seed_item, nullptr);
    // The placed item lies in the region of the control drop below (both coordinates positive),
    // so it is due on the same clock and its age shows that time passed for it.
    const places::PlacedThing* placed = nullptr;
    for (auto& arrangement : arranged) {
        for (auto& thing : arrangement.things) {
            if (!placed && OnTheGround(thing) && thing.x_mm > 0 && thing.z_mm > 0) {
                thing.ref = "farming-seed";
                placed = &thing;
            }
        }
    }
    ASSERT_NE(placed, nullptr) << "the home has an item at positive x and z";
    const auto before = session->GetGroundObjects().objects().size();
    PlaceItemLedger ledger;
    ASSERT_GE(SpawnPlaceItems(*session, arranged, ledger).spawned, 1);
    const auto placed_count = session->GetGroundObjects().objects().size();
    ASSERT_GT(placed_count, before);

    // The control: an ordinary drop of the same item ages out on the same clock.
    const std::uint64_t dropped = session->SpawnGroundObject(
        seed_item->type, 1000, 0, 1000, seed_item->despawn_after, seed_item->payload);
    ASSERT_NE(dropped, 0u);
    ASSERT_GT(seed_item->despawn_after, 0u);
    ASSERT_LE(seed_item->despawn_after, 2000u);
    TickPast(seed_item->despawn_after);
    EXPECT_EQ(session->GetGroundObjects().objects().count(dropped), 0u)
        << "an ordinary drop still ages out";
    EXPECT_EQ(session->GetGroundObjects().objects().size(), placed_count)
        << "every placed item is still there";
    // The chosen one has been through more ticks than an ordinary drop lives, and is there.
    const GroundObject* seen = nullptr;
    for (const auto& [id, object] : session->GetGroundObjects().objects()) {
        if (object.x_mm == placed->x_mm && object.y_mm == placed->y_mm &&
            object.z_mm == placed->z_mm && object.type == seed_item->type)
            seen = &object;
    }
    ASSERT_NE(seen, nullptr);
    EXPECT_GE(seen->active_age, seed_item->despawn_after) << "time passed for it";
    EXPECT_EQ(seen->despawn_after, 0u);
    // And the ledger still holds them, so a placed item is never put in twice or lost.
    EXPECT_EQ(SpawnPlaceItems(*session, arranged, ledger).spawned, 0);
}

TEST_F(PlaceItemsTest, APlacedItemThatAHandHadAgesOutLikeAnyDroppedOne) {
    auto arranged = Arranged();
    const auto* seed_item = Items()->FindByName("farming-seed");
    ASSERT_NE(seed_item, nullptr);
    ASSERT_GT(seed_item->despawn_after, 0u);
    ASSERT_LE(seed_item->despawn_after, 2000u);
    for (auto& arrangement : arranged) {
        for (auto& thing : arrangement.things) {
            if (OnTheGround(thing))
                thing.ref = "farming-seed";
        }
    }
    const auto old_ids = GroundIds();
    PlaceItemLedger ledger;
    ASSERT_GE(SpawnPlaceItems(*session, arranged, ledger).spawned, 3);

    // One placed item stays untouched, in the region of the two that are set down again below.
    std::uint64_t untouched = 0;
    std::vector<std::uint64_t> handled;
    for (const auto& [id, object] : session->GetGroundObjects().objects()) {
        if (old_ids.contains(id))
            continue;
        if (!untouched && object.x_mm > 0 && object.z_mm > 0)
            untouched = id;
        else if (handled.size() < 2)
            handled.push_back(id);
    }
    ASSERT_NE(untouched, 0u);
    ASSERT_EQ(handled.size(), 2u);

    // Both ways out of a hand: dropped on the ground and let go on a surface.
    auto first = session->TakeGroundObject(handled[0]);
    auto second = session->TakeGroundObject(handled[1]);
    if (!first || !second)
        FAIL() << "Both placed items must be picked up before returning them";
    first->x_mm = 2000;
    first->z_mm = 1000;
    first->y_mm = 0;
    second->x_mm = 3000;
    second->z_mm = 1000;
    second->y_mm = 0;
    ASSERT_TRUE(session->ReturnGroundObject(*first));
    ASSERT_TRUE(session->RestGroundObject(*second));

    TickPast(seed_item->despawn_after);
    const auto& objects = session->GetGroundObjects().objects();
    EXPECT_EQ(objects.count(handled[0]), 0u) << "dropped again, it ages out";
    EXPECT_EQ(objects.count(handled[1]), 0u) << "let go again, it ages out";
    ASSERT_EQ(objects.count(untouched), 1u) << "an untouched placed item stays";
    EXPECT_GE(objects.at(untouched).active_age, seed_item->despawn_after)
        << "and time did pass for it";
    EXPECT_EQ(objects.at(untouched).despawn_after, 0u);
    // The ledger still holds all of them: nothing that left is put in again.
    EXPECT_EQ(SpawnPlaceItems(*session, arranged, ledger).spawned, 0);
}

TEST_F(PlaceItemsTest, APlacedItemInTheHandOfABodyThatLeavesAgesOutLikeADroppedOne) {
    using Luminumbra::Net::SessionEvent;
    using Luminumbra::Net::SessionEventKind;
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto tick = [&](std::vector<SessionEvent> events = {}) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*session, avatars, players, record);
    };
    auto arranged = Arranged();
    const auto* seed_item = Items()->FindByName("farming-seed");
    ASSERT_NE(seed_item, nullptr);
    ASSERT_GT(seed_item->despawn_after, 0u);
    ASSERT_LE(seed_item->despawn_after, 2000u);
    for (auto& arrangement : arranged) {
        for (auto& thing : arrangement.things) {
            if (OnTheGround(thing))
                thing.ref = "farming-seed";
        }
    }
    const auto old_ids = GroundIds();
    PlaceItemLedger ledger;
    ASSERT_GE(SpawnPlaceItems(*session, arranged, ledger).spawned, 1);
    std::uint64_t placed = 0;
    for (const auto& [id, object] : session->GetGroundObjects().objects()) {
        if (!old_ids.contains(id) && !placed)
            placed = id;
    }
    ASSERT_NE(placed, 0u);

    // A body comes in and takes the placed item into its hand.
    const auto key = Luminumbra::World::SessionBodyKey(1);
    ASSERT_TRUE(tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f))}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(tick());
    ASSERT_TRUE(session->GiveGroundItem(key, placed));
    for (int i = 0; i < 2; ++i)
        ASSERT_TRUE(tick());
    ASSERT_NE(session->HeldItemOf(key), nullptr);
    ASSERT_EQ(session->HeldItemOf(key)->id, placed);
    EXPECT_EQ(session->HeldItemOf(key)->despawn_after, 0u) << "a placed item does not age";

    // The body leaves the session with the item in its hand: it lies on the ground as a dropped
    // item does, and goes with time.
    ASSERT_TRUE(tick({{SessionEventKind::Depart, 1, 1, {}}}));
    const auto& objects = session->GetGroundObjects().objects();
    ASSERT_EQ(objects.count(placed), 1u) << "the item is on the ground again";
    EXPECT_EQ(objects.at(placed).despawn_after, seed_item->despawn_after);
    TickPast(seed_item->despawn_after);
    EXPECT_EQ(objects.count(placed), 0u) << "left behind by a leaving body, it ages out";
}

TEST_F(PlaceItemsTest, AHiddenFindIsLeftOutOfTheWorldAndTheLedger) {
    const auto arranged = Arranged();
    const int hidden = HiddenItemThings(arranged);
    ASSERT_GT(hidden, 0) << "the home has a hidden item";
    PlaceItemLedger ledger;
    const auto result = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(result.hidden, hidden);
    EXPECT_EQ(result.spawned, ItemThings(arranged));
    for (const auto& arrangement : arranged) {
        for (const auto& thing : arrangement.things)
            EXPECT_EQ(ledger.spawned.contains(thing.id), OnTheGround(thing)) << thing.ref;
    }
}

TEST_F(PlaceItemsTest, PlacedItemsStopAtTheCapAndTheRestComeWhenThereIsRoom) {
    const auto arranged = Arranged();
    const int wanted = ItemThings(arranged);
    ASSERT_GT(wanted, 2);
    PlaceItemLedger ledger;
    const auto capped = SpawnPlaceItems(*session, arranged, ledger, Permanent() + 2);
    EXPECT_EQ(capped.spawned, 2);
    EXPECT_EQ(capped.capped, wanted - 2);
    EXPECT_EQ(ledger.spawned.size(), 2u) << "a thing that did not fit is not recorded";
    const auto later = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(later.already, 2);
    EXPECT_EQ(later.spawned, wanted - 2);
    EXPECT_EQ(later.capped, 0);
}

TEST_F(PlaceItemsTest, PlacedItemsKeepHeightAndFlagsThroughASaveAndAJoin) {
    PlaceItemLedger ledger;
    const auto arranged = Arranged();
    ASSERT_GT(SpawnPlaceItems(*session, arranged, ledger).spawned, 0);
    const auto& store = session->GetGroundObjects();
    ASSERT_FALSE(store.objects().empty());
    const std::string bytes = store.serialize();
    Luminumbra::world::GroundObjectStore read;
    std::string error;
    const std::uint64_t next_id = store.objects().rbegin()->first + 1;
    ASSERT_TRUE(Luminumbra::world::GroundObjectStore::parse(bytes, next_id, read, error)) << error;
    EXPECT_EQ(read.objects(), store.objects()) << "heights, flags and ages all survive";
    EXPECT_EQ(read.canonical_bytes(), store.canonical_bytes())
        << "a joining player's hash sees the same bytes";
}

TEST_F(PlaceItemsTest, ARefusedSpawnIsCountedAndNotRecorded) {
    auto arranged = Arranged();
    std::size_t item_things = 0;
    for (auto& arrangement : arranged) {
        for (auto& thing : arrangement.things) {
            if (OnTheGround(thing)) {
                thing.x_mm = Luminumbra::world::GroundObjectStore::kMaxCoordinateMm + 1;
                ++item_things;
            }
        }
    }
    ASSERT_GT(item_things, 0u);
    const auto before = session->GetGroundObjects().objects().size();
    PlaceItemLedger ledger;
    const auto result = SpawnPlaceItems(*session, arranged, ledger);
    EXPECT_EQ(result.spawned, 0);
    EXPECT_EQ(result.refused, static_cast<int>(item_things));
    EXPECT_TRUE(ledger.spawned.empty()) << "a refused thing may be tried again later";
    EXPECT_EQ(session->GetGroundObjects().objects().size(), before);
}

TEST_F(PlaceItemsTest, AWorldWithoutAnItemCatalogueIsLeftAlone) {
    Luminumbra::world::SessionPlayers other_players;
    Luminumbra::JobSystem other_jobs;
    other_jobs.startup(1);
    Support::HeadlessRoot other_root;
    auto bare = Support::SessionBodyWorld(other_root.root_string(), other_jobs, other_players, {});
    ASSERT_EQ(bare->Items(), nullptr);
    const auto before = bare->GetGroundObjects().objects().size();
    PlaceItemLedger ledger;
    const auto result = SpawnPlaceItems(*bare, Arranged(), ledger);
    EXPECT_EQ(result.spawned, 0);
    EXPECT_TRUE(ledger.spawned.empty());
    EXPECT_EQ(bare->GetGroundObjects().objects().size(), before);
}

TEST(PlaceItemLedger, WritesSortedBytesAndReadsThemBack) {
    PlaceItemLedger ledger;
    ledger.spawned = {17, 3, 900000000000ull};
    EXPECT_EQ(ledger.ToJson(), "[3,17,900000000000]");
    PlaceItemLedger read;
    std::string error;
    ASSERT_TRUE(PlaceItemLedger::FromJson(ledger.ToJson(), read, error));
    EXPECT_EQ(read.spawned, ledger.spawned);
    EXPECT_EQ(PlaceItemLedger{}.ToJson(), "[]");
}

TEST(PlaceItemLedger, RejectsWhatIsNotAnArrayOfWholeNumbers) {
    for (const char* bad :
         {"", "{", "{}", "\"3\"", "[-1]", "[1.5]", "[\"7\"]", "[null]", "[[1]]"}) {
        PlaceItemLedger out;
        out.spawned = {5};
        std::string error;
        EXPECT_FALSE(PlaceItemLedger::FromJson(bad, out, error)) << bad;
        EXPECT_FALSE(error.empty()) << bad;
        EXPECT_EQ(out.spawned, std::set<std::uint64_t>{5}) << bad << " must leave the target alone";
    }
}

} // namespace
