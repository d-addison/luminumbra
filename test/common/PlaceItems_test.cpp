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
#include <stdexcept>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace places = luminumbra::world::places;
using luminumbra::game::PlaceItemLedger;
using luminumbra::game::PlaceItemResult;
using luminumbra::game::SpawnPlaceItems;
using Luminumbra::world::GameSession;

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
            R"({"sites":[{"place":"net-mender-home","x_mm":0,"z_mm":0,"quarter_turns":0}]})",
            settings,
            errors));
        return places::ArrangeAll(Places(), settings, 1234, Ground());
    }
    static int ItemThings(const std::vector<places::Arrangement>& arranged) {
        int count = 0;
        for (const auto& arrangement : arranged) {
            for (const auto& thing : arrangement.things)
                count += thing.kind == places::ThingKind::Item ? 1 : 0;
        }
        return count;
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
        if (arranged.front().things[i].kind == places::ThingKind::Item) {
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
