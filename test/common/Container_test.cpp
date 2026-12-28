#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/containers/ContainerPersistence.h"
#include "luminumbra_common/containers/ContainerReplication.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/net/ReplicationProtocol.h"
#include "luminumbra_common/persistence/AuthorityContributor.h"

#include "../support/UniqueTempPath.h"

#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {
namespace C = Luminumbra::Containers;
using Luminumbra::Components::SimulationIdentityComponent;
using Json = nlohmann::json;

constexpr std::uint64_t kChestId = 11;
constexpr std::uint64_t kJarId = 12;

// Synthetic items only: the engine knows no game items.
C::ItemTraitsTable MakeItems() {
    C::ItemTraitsTable items;
    std::string error;
    EXPECT_TRUE(items.Add("test_pebble", {10, 5, 20, {"mineral"}}, error)) << error;
    EXPECT_TRUE(items.Add("test_apple", {150, 200, 10, {"food"}, C::ItemStateKind::Batch}, error))
        << error;
    EXPECT_TRUE(items.Add("test_brick", {2000, 1500, 4, {"heavy"}}, error)) << error;
    EXPECT_TRUE(items.Add("test_flask", {300, 500, 1, {"liquid"}}, error)) << error;
    return items;
}

Json LoadKit() {
    std::ifstream in(CONTAINER_KIT_FIXTURE, std::ios::binary);
    EXPECT_TRUE(in.good());
    return Json::parse(in);
}

C::ContainerDefinitionTable MakeDefinitions() {
    C::ContainerDefinitionTable defs;
    std::string error;
    EXPECT_TRUE(defs.AddFromKitJson(LoadKit(), error)) << error;
    return defs;
}

struct Harness {
    C::ItemTraitsTable items = MakeItems();
    C::ContainerDefinitionTable defs = MakeDefinitions();
    C::ContainerEventStream events;
    C::ContainerComponent chest = C::MakeContainer(*defs.Find("test_chest"));
    C::ContainerComponent jar = C::MakeContainer(*defs.Find("test_jar"));
    C::ItemStore bag = C::MakeStore(4, 50'000, 50'000);
    std::uint64_t tick = 100;

    C::OpContext Ctx() {
        return C::OpContext{items, defs, &events, tick};
    }
    C::Actor Near() {
        return C::Actor{500, 0, 0, &bag};
    }
    C::Actor Far() {
        return C::Actor{9000, 0, 0, &bag};
    }
    void OpenChest() {
        ASSERT_TRUE(C::Open(Ctx(), kChestId, chest, Near()).ok());
        for (int i = 0; i < 8; ++i)
            C::TickContainer(Ctx(), kChestId, chest);
        ASSERT_EQ(chest.lid, C::LidState::Open);
        (void)events.Drain();
    }
    void OpenJar() {
        ASSERT_TRUE(C::Open(Ctx(), kJarId, jar, Near()).ok());
        (void)events.Drain();
    }
    void Give(std::uint32_t slot, const char* id, std::uint32_t count) {
        bag.slots[slot] = C::ItemStack{id, count};
    }
};

class ContainerTest : public ::testing::Test, public Harness {};

// --- Kit definition ------------------------------------------------------------------------------

TEST_F(ContainerTest, FixtureKitParsesTwoContainerPropsAndSkipsPlainParts) {
    EXPECT_EQ(defs.size(), 2u);
    const auto* chest_def = defs.Find("test_chest");
    ASSERT_NE(chest_def, nullptr);
    EXPECT_EQ(chest_def->slots, 4u);
    EXPECT_EQ(chest_def->articulation, "lid_node");
    EXPECT_EQ(chest_def->open_cue.event, "test_chest_open");
    EXPECT_EQ(chest_def->refuse_cue.fallback, "container_refuse");
    EXPECT_TRUE(chest_def->lockable);
    const auto* jar_def = defs.Find("test_jar");
    ASSERT_NE(jar_def, nullptr);
    EXPECT_EQ(jar_def->access_radius_mm, 800u);
    EXPECT_TRUE(jar_def->articulation.empty());
    EXPECT_EQ(defs.Find("test_plain_prop"), nullptr);
}

TEST_F(ContainerTest, DefinitionParserRefusesEveryMalformedField) {
    const Json good = LoadKit().at("parts").at(0).at("container");
    const std::vector<std::pair<const char*, std::function<void(Json&)>>> mutations = {
        {"unknown key",
         [](Json& j) {
             j["bogus"] = 1;
         }},
        {"missing slots",
         [](Json& j) {
             j.erase("slots");
         }},
        {"zero slots",
         [](Json& j) {
             j["slots"] = 0;
         }},
        {"too many slots",
         [](Json& j) {
             j["slots"] = 65;
         }},
        {"float slots",
         [](Json& j) {
             j["slots"] = 4.5;
         }},
        {"negative mass",
         [](Json& j) {
             j["max_mass_g"] = -1;
         }},
        {"zero volume",
         [](Json& j) {
             j["max_volume_ml"] = 0;
         }},
        {"missing access",
         [](Json& j) {
             j.erase("access");
         }},
        {"bad frame name",
         [](Json& j) {
             j["access"]["frame"] = "bad name";
         }},
        {"zero radius",
         [](Json& j) {
             j["access"]["radius_mm"] = 0;
         }},
        {"huge radius",
         [](Json& j) {
             j["access"]["radius_mm"] = 10001;
         }},
        {"bad tag",
         [](Json& j) {
             j["allowed_tags"] = {"Bad"};
         }},
        {"duplicate tag",
         [](Json& j) {
             j["denied_tags"] = {"liquid", "liquid"};
         }},
        {"tag allowed and denied",
         [](Json& j) {
             j["allowed_tags"] = {"liquid"};
         }},
        {"too many tags",
         [](Json& j) {
             j["allowed_tags"] = Json::array();
             for (int i = 0; i < 17; ++i)
                 j["allowed_tags"].push_back("t" + std::to_string(i));
         }},
        {"articulation not a string",
         [](Json& j) {
             j["articulation"] = 3;
         }},
        {"settle too long",
         [](Json& j) {
             j["settle_ticks"]["open"] = 121;
         }},
        {"settle without articulation",
         [](Json& j) {
             j.erase("articulation");
         }},
        {"bad cue event",
         [](Json& j) {
             j["cues"]["open"]["event"] = "Not Valid";
         }},
        {"unknown cue",
         [](Json& j) {
             j["cues"]["scream"] = Json::object();
         }},
        {"lockable not bool",
         [](Json& j) {
             j["lockable"] = "yes";
         }},
    };
    for (const auto& [name, mutate] : mutations) {
        Json bad = good;
        mutate(bad);
        C::ContainerDefinition out;
        std::string error;
        EXPECT_FALSE(C::ParseContainerDefinition(bad, "test_chest", out, error)) << name;
        EXPECT_FALSE(error.empty()) << name;
    }
    C::ContainerDefinition out;
    std::string error;
    EXPECT_FALSE(C::ParseContainerDefinition(good, "Bad-Id", out, error));
    EXPECT_TRUE(C::ParseContainerDefinition(good, "test_chest", out, error)) << error;
}

TEST_F(ContainerTest, KitLoadIsTransactionalAndRefusesDuplicates) {
    Json kit = LoadKit();
    kit["parts"].push_back({{"id", "test_chest"}, {"container", kit["parts"][0]["container"]}});
    C::ContainerDefinitionTable table;
    std::string error;
    EXPECT_FALSE(table.AddFromKitJson(kit, error));
    EXPECT_EQ(table.size(), 0u);
    kit = LoadKit();
    kit["parts"][1]["container"]["slots"] = 0;
    EXPECT_FALSE(table.AddFromKitJson(kit, error));
    EXPECT_EQ(table.size(), 0u);
}

TEST_F(ContainerTest, ItemTableRefusesInvalidIds) {
    C::ItemTraitsTable table;
    std::string error;
    EXPECT_FALSE(table.Add("Bad", {1, 1, 1, {}}, error));
    EXPECT_FALSE(table.Add("farming-seed", {1, 1, 1, {}}, error));
    EXPECT_FALSE(table.Add("ok", {1, 1, 0, {}}, error));
    EXPECT_TRUE(table.Add("ok", {1, 1, 1, {}}, error));
    EXPECT_FALSE(table.Add("ok", {1, 1, 1, {}}, error));
}

// --- Operation validation matrix
// -------------------------------------------------------------------

struct Case {
    const char* name;
    std::function<void(Harness&)> setup;
    std::function<C::OpResult(Harness&)> run;
    C::Refusal expected;
};

TEST_F(ContainerTest, RefusalMatrixLeavesEveryStateUnchangedAndEmitsOneRefusal) {
    const auto open_chest = [](Harness& t) {
        t.OpenChest();
    };
    const std::vector<Case> cases = {
        {"open out of reach",
         [](Harness&) {},
         [](Harness& t) { return C::Open(t.Ctx(), kChestId, t.chest, t.Far()); },
         C::Refusal::OutOfReach},
        {"open unknown definition",
         [](Harness& t) { t.chest.definition_id = "test_missing"; },
         [](Harness& t) { return C::Open(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::UnknownDefinition},
        {"open already open",
         open_chest,
         [](Harness& t) { return C::Open(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::AlreadyOpen},
        {"open while closing",
         [](Harness& t) {
             t.OpenChest();
             ASSERT_TRUE(C::Close(t.Ctx(), kChestId, t.chest, t.Near()).ok());
             (void)t.events.Drain();
         },
         [](Harness& t) { return C::Open(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::Busy},
        {"open locked",
         [](Harness& t) { ASSERT_TRUE(C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 77).ok()); },
         [](Harness& t) { return C::Open(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::Locked},
        {"close already closed",
         [](Harness&) {},
         [](Harness& t) { return C::Close(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::AlreadyClosed},
        {"close while opening",
         [](Harness& t) { ASSERT_TRUE(C::Open(t.Ctx(), kChestId, t.chest, t.Near()).ok()); },
         [](Harness& t) { return C::Close(t.Ctx(), kChestId, t.chest, t.Near()); },
         C::Refusal::Busy},
        {"lock not lockable",
         [](Harness&) {},
         [](Harness& t) { return C::Lock(t.Ctx(), kJarId, t.jar, t.Near(), 5); },
         C::Refusal::NotLockable},
        {"lock when open",
         open_chest,
         [](Harness& t) { return C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 5); },
         C::Refusal::NotClosed},
        {"lock with zero code",
         [](Harness&) {},
         [](Harness& t) { return C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 0); },
         C::Refusal::WrongCode},
        {"lock twice",
         [](Harness& t) { ASSERT_TRUE(C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 5).ok()); },
         [](Harness& t) { return C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 5); },
         C::Refusal::AlreadyLocked},
        {"unlock when not locked",
         [](Harness&) {},
         [](Harness& t) { return C::Unlock(t.Ctx(), kChestId, t.chest, t.Near(), 5); },
         C::Refusal::NotLocked},
        {"unlock wrong code",
         [](Harness& t) { ASSERT_TRUE(C::Lock(t.Ctx(), kChestId, t.chest, t.Near(), 5).ok()); },
         [](Harness& t) { return C::Unlock(t.Ctx(), kChestId, t.chest, t.Near(), 6); },
         C::Refusal::WrongCode},
        {"take while closed",
         [](Harness& t) { t.chest.store.slots[0] = {"test_apple", 2}; },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 0, 1); },
         C::Refusal::NotOpen},
        {"take out of reach",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_apple", 2};
         },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Far(), 0, 1); },
         C::Refusal::OutOfReach},
        {"take invalid slot",
         open_chest,
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 9, 1); },
         C::Refusal::InvalidSlot},
        {"take zero count",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_apple", 2};
         },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 0, 0); },
         C::Refusal::InvalidCount},
        {"take empty slot",
         open_chest,
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 1, 1); },
         C::Refusal::SlotEmpty},
        {"take more than present",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_apple", 2};
         },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 0, 3); },
         C::Refusal::NotEnoughItems},
        {"take without an inventory",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_apple", 2};
         },
         [](Harness& t) {
             return C::Take(t.Ctx(), kChestId, t.chest, C::Actor{0, 0, 0, nullptr}, 0, 1);
         },
         C::Refusal::NoInventory},
        {"take with no room",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_flask", 1};
             t.bag = C::MakeStore(1, 50'000, 50'000);
             t.bag.slots[0] = {"test_pebble", 20};
         },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 0, 1); },
         C::Refusal::NoRoom},
        {"take over the actor mass limit",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_brick", 4};
             t.bag = C::MakeStore(4, 5000, 50'000);
         },
         [](Harness& t) { return C::Take(t.Ctx(), kChestId, t.chest, t.Near(), 0, 3); },
         C::Refusal::MassLimit},
        {"put into a closed container",
         [](Harness& t) { t.Give(0, "test_apple", 2); },
         [](Harness& t) { return C::Put(t.Ctx(), kChestId, t.chest, t.Near(), 0, 1); },
         C::Refusal::NotOpen},
        {"put a filtered item",
         [](Harness& t) {
             t.OpenChest();
             t.Give(0, "test_flask", 1);
         },
         [](Harness& t) { return C::Put(t.Ctx(), kChestId, t.chest, t.Near(), 0, 1); },
         C::Refusal::FilterRejected},
        {"put an item outside the allow list",
         [](Harness& t) {
             t.OpenJar();
             t.Give(0, "test_pebble", 3);
         },
         [](Harness& t) { return C::Put(t.Ctx(), kJarId, t.jar, t.Near(), 0, 1); },
         C::Refusal::FilterRejected},
        {"put an unknown item",
         [](Harness& t) {
             t.OpenChest();
             t.Give(0, "test_unlisted", 3);
         },
         [](Harness& t) { return C::Put(t.Ctx(), kChestId, t.chest, t.Near(), 0, 1); },
         C::Refusal::UnknownItem},
        {"put over the mass limit",
         [](Harness& t) {
             t.OpenChest();
             t.Give(0, "test_brick", 3);
         },
         [](Harness& t) { return C::Put(t.Ctx(), kChestId, t.chest, t.Near(), 0, 3); },
         C::Refusal::MassLimit},
        {"put over the volume limit",
         [](Harness& t) {
             t.OpenJar();
             t.Give(0, "test_apple", 6);
         },
         [](Harness& t) { return C::Put(t.Ctx(), kJarId, t.jar, t.Near(), 0, 6); },
         C::Refusal::VolumeLimit},
        {"put with no slot room",
         [](Harness& t) {
             t.OpenJar();
             t.jar.store.slots[0] = {"test_apple", 1};
             t.jar.store.slots[1] = {"test_flask", 1};
             t.Give(0, "test_apple", 1);
             t.jar.store.slots[0].count = 10; // full stack, cannot merge
         },
         [](Harness& t) { return C::Put(t.Ctx(), kJarId, t.jar, t.Near(), 0, 1); },
         C::Refusal::NoRoom},
        {"put from an invalid actor slot",
         open_chest,
         [](Harness& t) { return C::Put(t.Ctx(), kChestId, t.chest, t.Near(), 7, 1); },
         C::Refusal::InvalidSlot},
        {"transfer to itself",
         open_chest,
         [](Harness& t) {
             return C::Transfer(t.Ctx(), kChestId, t.chest, kChestId, t.chest, t.Near(), 0, 1);
         },
         C::Refusal::SameStore},
        {"transfer with a closed destination",
         [](Harness& t) {
             t.OpenChest();
             t.chest.store.slots[0] = {"test_apple", 2};
         },
         [](Harness& t) {
             return C::Transfer(t.Ctx(), kChestId, t.chest, kJarId, t.jar, t.Near(), 0, 1);
         },
         C::Refusal::NotOpen},
    };
    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.name);
        // Fresh fixture per case so setups cannot leak into each other.
        Harness fresh;
        test_case.setup(fresh);
        if (HasFatalFailure())
            return;
        (void)fresh.events.Drain();
        const C::ContainerComponent chest_before = fresh.chest;
        const C::ContainerComponent jar_before = fresh.jar;
        const C::ItemStore bag_before = fresh.bag;
        const C::OpResult result = test_case.run(fresh);
        EXPECT_EQ(result.refusal, test_case.expected) << C::RefusalName(result.refusal);
        EXPECT_EQ(result.moved, 0u);
        EXPECT_TRUE(fresh.chest.SameState(chest_before));
        EXPECT_TRUE(fresh.jar.SameState(jar_before));
        EXPECT_EQ(fresh.chest.revision, chest_before.revision);
        EXPECT_EQ(fresh.jar.revision, jar_before.revision);
        EXPECT_EQ(fresh.bag, bag_before);
        ASSERT_EQ(fresh.events.pending().size(), 1u);
        const auto& event = fresh.events.pending()[0];
        EXPECT_EQ(event.kind, C::EventKind::Refused);
        EXPECT_EQ(event.refusal, test_case.expected);
        EXPECT_FALSE(event.cue_fallback.empty());
        // Validation-only calls agree with the mutating verbs, so the UI never lies.
    }
}

// --- Successful operations and feedback
// ---------------------------------------------------------------

TEST_F(ContainerTest, OpenWithSettleEmitsStartCueThenSettleCueOnTheLandingTick) {
    ASSERT_TRUE(C::Open(Ctx(), kChestId, chest, Near()).ok());
    EXPECT_EQ(chest.lid, C::LidState::Opening);
    EXPECT_EQ(chest.settle_remaining, 6u);
    ASSERT_EQ(events.pending().size(), 1u);
    EXPECT_EQ(events.pending()[0].kind, C::EventKind::OpenStarted);
    EXPECT_EQ(events.pending()[0].cue, "test_chest_open");
    EXPECT_EQ(events.pending()[0].cue_fallback, "container_open");
    // No item access mid-swing.
    EXPECT_EQ(C::CheckTake(Ctx(), chest, Near(), 0, 1), C::Refusal::NotOpen);
    for (int step = 1; step <= 6; ++step) {
        tick = 100 + static_cast<std::uint64_t>(step);
        C::TickContainer(Ctx(), kChestId, chest);
        EXPECT_EQ(chest.lid, step == 6 ? C::LidState::Open : C::LidState::Opening);
    }
    const auto drained = events.Drain();
    ASSERT_EQ(drained.size(), 2u);
    EXPECT_EQ(drained[1].kind, C::EventKind::OpenSettled);
    EXPECT_EQ(drained[1].tick, 106u);
    // Further ticks are silent: no settle pending, no event.
    C::TickContainer(Ctx(), kChestId, chest);
    EXPECT_TRUE(events.pending().empty());
}

TEST_F(ContainerTest, ContainerWithoutArticulationOpensAndSettlesImmediatelyInOrder) {
    ASSERT_TRUE(C::Open(Ctx(), kJarId, jar, Near()).ok());
    EXPECT_EQ(jar.lid, C::LidState::Open);
    const auto drained = events.Drain();
    ASSERT_EQ(drained.size(), 2u);
    EXPECT_EQ(drained[0].kind, C::EventKind::OpenStarted);
    EXPECT_EQ(drained[1].kind, C::EventKind::OpenSettled);
    EXPECT_EQ(drained[0].ordinal, 0u);
    EXPECT_EQ(drained[1].ordinal, 1u);
}

TEST_F(ContainerTest, EveryStateChangeEmitsFeedbackAndBumpsTheRevisionOnce) {
    const auto revision_after = [&](const char* what, const std::function<C::OpResult()>& op) {
        const std::uint32_t before = chest.revision;
        (void)events.Drain();
        const C::OpResult result = op();
        EXPECT_TRUE(result.ok()) << what;
        EXPECT_FALSE(events.pending().empty()) << what << ": state changed without feedback";
        EXPECT_EQ(chest.revision, before + 1) << what;
    };
    Give(0, "test_apple", 4);
    revision_after("open", [&] { return C::Open(Ctx(), kChestId, chest, Near()); });
    for (int i = 0; i < 6; ++i)
        C::TickContainer(Ctx(), kChestId, chest);
    revision_after("put", [&] { return C::Put(Ctx(), kChestId, chest, Near(), 0, 4); });
    revision_after("take", [&] { return C::Take(Ctx(), kChestId, chest, Near(), 0, 1); });
    revision_after("close", [&] { return C::Close(Ctx(), kChestId, chest, Near()); });
    for (int i = 0; i < 8; ++i)
        C::TickContainer(Ctx(), kChestId, chest);
    revision_after("lock", [&] { return C::Lock(Ctx(), kChestId, chest, Near(), 9); });
    revision_after("unlock", [&] { return C::Unlock(Ctx(), kChestId, chest, Near(), 9); });
}

TEST_F(ContainerTest, TakePutMergeStacksLowestSlotFirstAndKeepEmptiedSlotsClean) {
    OpenChest();
    chest.store.slots[1] = {"test_pebble", 15};
    chest.store.slots[3] = {"test_pebble", 5};
    Give(0, "test_pebble", 12);
    // 12 pebbles: 5 fill slot 1 (cap 20), 7 go into slot 3.
    const auto result = C::Put(Ctx(), kChestId, chest, Near(), 0, 12);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.moved, 12u);
    EXPECT_EQ(chest.store.slots[1].count, 20u);
    EXPECT_EQ(chest.store.slots[3].count, 12u);
    EXPECT_TRUE(bag.slots[0].empty());
    EXPECT_TRUE(bag.slots[0].item_id.empty());
    // Taking the whole of slot 3 clears the id as well as the count.
    ASSERT_TRUE(C::Take(Ctx(), kChestId, chest, Near(), 3, 12).ok());
    EXPECT_EQ(chest.store.slots[3], C::ItemStack{});
    EXPECT_EQ(bag.slots[0], (C::ItemStack{"test_pebble", 12}));
}

TEST_F(ContainerTest, SplitAndMergePreserveTheOldestDateOnlyInTheReceivingStack) {
    OpenChest();
    OpenJar();
    const C::ItemState older{.made_tick = 7};
    const C::ItemState newer{.made_tick = 90};
    bag.slots.front() = {"test_apple", 5, newer};
    chest.store.slots.front() = {"test_apple", 8, older};
    jar.store.slots.front() = {"test_apple", 1, newer};
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 0, 4).ok());
    EXPECT_EQ(bag.slots.front(), (C::ItemStack{"test_apple", 1, newer}));
    EXPECT_EQ(chest.store.slots.front(), (C::ItemStack{"test_apple", 10, older}));
    EXPECT_EQ(chest.store.slots.at(1), (C::ItemStack{"test_apple", 2, newer}));

    ASSERT_TRUE(C::Transfer(Ctx(), kChestId, chest, kJarId, jar, Near(), 0, 2).ok());
    EXPECT_EQ(jar.store.slots.front(), (C::ItemStack{"test_apple", 3, older}));
    EXPECT_EQ(chest.store.slots.front(), (C::ItemStack{"test_apple", 8, older}));
    ASSERT_TRUE(C::Take(Ctx(), kJarId, jar, Near(), 0, 3).ok());
    EXPECT_EQ(bag.slots.front(), (C::ItemStack{"test_apple", 4, older}));
    EXPECT_EQ(jar.store.slots.front(), C::ItemStack{});
    ASSERT_EQ(C::Insert(Ctx(), bag, "test_apple", 1, {}), C::Refusal::None);
    EXPECT_EQ(bag.slots.front().state.made_tick, 0u) << "tick zero is a real date";
}

TEST_F(ContainerTest, AnIndividualItemHasStackOneAndItsInstalledPartRidesInItsCost) {
    std::string error;
    ASSERT_FALSE(items.Add("test_cell", {30, 40, 2, {}, C::ItemStateKind::Cell}, error));
    ASSERT_TRUE(items.Add("test_cell", {30, 40, 1, {}, C::ItemStateKind::Cell}, error)) << error;
    const auto tool = [](C::ItemStateKind kind, std::string socket) {
        return C::ItemTraits{100, 200, 1, {}, kind, std::move(socket)};
    };
    EXPECT_FALSE(items.Add("test_spade", tool(C::ItemStateKind::SocketTool, ""), error))
        << "a socket names its cell";
    EXPECT_FALSE(items.Add("test_spade", tool(C::ItemStateKind::SocketTool, "Bad Id"), error));
    EXPECT_FALSE(items.Add("test_rock", tool(C::ItemStateKind::None, "test_cell"), error))
        << "only a socketed tool names a cell";
    auto stacked = tool(C::ItemStateKind::SocketTool, "test_cell");
    stacked.max_stack = 2;
    EXPECT_FALSE(items.Add("test_spade", stacked, error));
    ASSERT_TRUE(items.Add("test_spade", tool(C::ItemStateKind::SocketTool, "test_cell"), error))
        << error;

    const C::ItemState first{.cell = {.serial = 7, .charge = 5}};
    const C::ItemState second{.cell = {.serial = 8, .charge = 5}};
    const auto before = bag;
    // One serial is one item: a count above one would copy it into several places.
    EXPECT_EQ(C::Insert(Ctx(), bag, "test_cell", 2, first), C::Refusal::InvalidCount);
    EXPECT_EQ(C::Insert(Ctx(), bag, "test_cell", 1), C::Refusal::FilterRejected)
        << "a cell without a serial";
    EXPECT_EQ(C::Insert(Ctx(), bag, "test_pebble", 1, first), C::Refusal::FilterRejected);
    EXPECT_EQ(bag.slots, before.slots) << "a refusal changes nothing";
    ASSERT_EQ(C::Insert(Ctx(), bag, "test_cell", 1, first), C::Refusal::None);
    // Equal charge in another cell never merges with the first.
    ASSERT_EQ(C::Insert(Ctx(), bag, "test_cell", 1, second), C::Refusal::None);
    EXPECT_EQ(bag.slots.at(0), (C::ItemStack{"test_cell", 1, first}));
    EXPECT_EQ(bag.slots.at(1), (C::ItemStack{"test_cell", 1, second}));

    // The cell inside a tool adds its own mass (30 g) and volume (40 ml) to the tool.
    const C::ItemState empty{.tool_serial = 9};
    const C::ItemState loaded{.tool_serial = 9, .cell = {.serial = 7, .charge = 5}};
    auto exact = C::MakeStore(2, 130, 240);
    ASSERT_EQ(C::Insert(Ctx(), exact, "test_spade", 1, loaded), C::Refusal::None);
    EXPECT_EQ(C::StoreMassG(exact, items), 130u);
    EXPECT_EQ(C::StoreVolumeMl(exact, items), 240u);
    auto light = C::MakeStore(2, 129, 240);
    EXPECT_EQ(C::Insert(Ctx(), light, "test_spade", 1, loaded), C::Refusal::MassLimit);
    auto thin = C::MakeStore(2, 130, 239);
    EXPECT_EQ(C::Insert(Ctx(), thin, "test_spade", 1, loaded), C::Refusal::VolumeLimit);
    EXPECT_EQ(C::Insert(Ctx(), light, "test_spade", 1, empty), C::Refusal::None)
        << "the same tool without a cell is lighter";
    EXPECT_EQ(C::StoreMassG(light, items), 100u);
}

// Every serial in a set of stores, with the whole state it travels with. Moving things around
// may reorder this list but never change it.
std::vector<std::pair<std::string, C::ItemState>>
Individuals(std::initializer_list<const C::ItemStore*> stores) {
    std::vector<std::pair<std::string, C::ItemState>> all;
    for (const auto* store : stores)
        for (const auto& stack : store->slots)
            if (!stack.empty() && stack.state.Serialized())
                for (std::uint32_t unit = 0; unit < stack.count; ++unit)
                    all.emplace_back(stack.item_id, stack.state);
    std::ranges::sort(all, [](const auto& a, const auto& b) {
        return std::tie(a.second.tool_serial, a.second.cell.serial) <
               std::tie(b.second.tool_serial, b.second.cell.serial);
    });
    return all;
}

TEST_F(ContainerTest, IndividualItemsMoveWholeAndNeverCopyOrVanish) {
    std::string error;
    ASSERT_TRUE(items.Add("test_cell", {30, 40, 1, {}, C::ItemStateKind::Cell}, error)) << error;
    ASSERT_TRUE(items.Add(
        "test_spade", {100, 200, 1, {}, C::ItemStateKind::SocketTool, "test_cell"}, error))
        << error;
    OpenChest();
    const C::ItemState cell_a{.cell = {.serial = 7, .charge = 5, .progress = 3}};
    const C::ItemState cell_b{.cell = {.serial = 8, .charge = 90, .damaged = 1}};
    const C::ItemState spade{.tool_serial = 21, .cell = {.serial = 9, .charge = 40}};
    bag.slots[0] = {"test_cell", 1, cell_a};
    bag.slots[1] = {"test_cell", 1, cell_b};
    bag.slots[2] = {"test_spade", 1, spade};
    const auto all = Individuals({&bag});
    ASSERT_EQ(all.size(), 3u);

    // The sum over the bag and the chest is the same after every outcome, refused or not.
    const auto whole = [&] {
        auto result = Individuals({&bag, &chest.store});
        return result;
    };
    ASSERT_EQ(C::Put(Ctx(), kChestId, chest, Near(), 0, 2).refusal, C::Refusal::NotEnoughItems)
        << "asking for more units than one individual item";
    EXPECT_EQ(whole(), all);
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 0, 1).ok());
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 1, 1).ok());
    EXPECT_EQ(whole(), all);
    EXPECT_EQ(chest.store.slots.at(0), (C::ItemStack{"test_cell", 1, cell_a}));
    EXPECT_EQ(chest.store.slots.at(1), (C::ItemStack{"test_cell", 1, cell_b}));

    // The chest can take no more than 5000 g; the spade with its cell weighs 130 g.
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 2, 1).ok());
    EXPECT_EQ(C::StoreMassG(chest.store, items), 30u + 30u + 130u);
    EXPECT_EQ(whole(), all);

    // Taking them back keeps every field, in the order of the free places.
    ASSERT_TRUE(C::Take(Ctx(), kChestId, chest, Near(), 1, 1).ok());
    ASSERT_TRUE(C::Take(Ctx(), kChestId, chest, Near(), 0, 1).ok());
    ASSERT_TRUE(C::Take(Ctx(), kChestId, chest, Near(), 2, 1).ok());
    EXPECT_EQ(whole(), all);
    EXPECT_TRUE(std::ranges::all_of(chest.store.slots, &C::ItemStack::empty));

    // A copy of a serial that is already in the destination is refused and changes nothing.
    const auto holding = whole();
    EXPECT_EQ(C::Insert(Ctx(), bag, "test_cell", 1, cell_a), C::Refusal::FilterRejected);
    const C::ItemState inside{.tool_serial = 30, .cell = cell_a.cell};
    EXPECT_EQ(C::Insert(Ctx(), bag, "test_spade", 1, inside), C::Refusal::FilterRejected)
        << "a tool that holds the cell of a loose one";
    EXPECT_EQ(whole(), holding);
    EXPECT_TRUE(C::HasDuplicateSerial([&] {
        C::ItemStore both = C::MakeStore(2, 5000, 5000);
        both.slots[0] = {"test_cell", 1, cell_a};
        both.slots[1] = {"test_spade", 1, inside};
        return both;
    }()));
    EXPECT_FALSE(C::HasDuplicateSerial(bag)) << "three different serials";
}

TEST_F(ContainerTest, RoomForAnIndividualItemIsOneOrNothingAndSeesItsWeight) {
    std::string error;
    ASSERT_TRUE(items.Add("test_cell", {30, 40, 1, {}, C::ItemStateKind::Cell}, error)) << error;
    ASSERT_TRUE(items.Add(
        "test_spade", {100, 200, 1, {}, C::ItemStateKind::SocketTool, "test_cell"}, error))
        << error;
    const C::ItemState loaded{.tool_serial = 21, .cell = {.serial = 9, .charge = 40}};
    const C::ItemState bare{.tool_serial = 22};
    auto store = C::MakeStore(3, 129, 1000);
    EXPECT_EQ(C::RoomFor(Ctx(), store, "test_spade", 5, bare), 1u);
    EXPECT_EQ(C::RoomFor(Ctx(), store, "test_spade", 5, loaded), 0u)
        << "the installed cell is part of the weight";
    EXPECT_EQ(C::RoomFor(Ctx(), store, "test_spade", 5), 0u) << "a tool without a serial";
    auto roomy = C::MakeStore(3, 130, 1000);
    EXPECT_EQ(C::RoomFor(Ctx(), roomy, "test_spade", 5, loaded), 1u);
    // The answer agrees with the insertion it predicts.
    EXPECT_EQ(C::Insert(Ctx(), store, "test_spade", 1, loaded), C::Refusal::MassLimit);
    EXPECT_EQ(C::Insert(Ctx(), roomy, "test_spade", 1, loaded), C::Refusal::None);
}

TEST_F(ContainerTest, ToolsStaySeparateAndItemStateSurvivesSaveAndReplication) {
    std::string error;
    const auto kind = C::ItemStateKind::Condition;
    ASSERT_FALSE(items.Add("test_axe", {10, 20, 2, {}, kind}, error));
    ASSERT_TRUE(items.Add("test_axe", {10, 20, 1, {}, kind}, error)) << error;
    const C::ItemState worn{.condition = 0};
    const C::ItemState batch{.made_tick = 5'000'000'000};
    ASSERT_EQ(C::Insert(Ctx(), bag, "test_axe", 1, worn), C::Refusal::None);
    ASSERT_EQ(C::Insert(Ctx(), bag, "test_axe", 1), C::Refusal::None);
    EXPECT_EQ(bag.slots.front(), (C::ItemStack{"test_axe", 1, worn}));
    EXPECT_EQ(bag.slots.at(1), (C::ItemStack{"test_axe", 1}));
    EXPECT_NE(C::Insert(Ctx(), bag, "test_axe", 1, batch), C::Refusal::None);
    EXPECT_NE(C::Insert(Ctx(), bag, "test_apple", 1, worn), C::Refusal::None);

    OpenChest();
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 0, 1).ok());
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 1, 1).ok());
    ASSERT_EQ(C::Insert(Ctx(), chest.store, "test_apple", 2, batch), C::Refusal::None);
    EXPECT_EQ(chest.store.slots.front().state, worn);
    EXPECT_EQ(chest.store.slots.at(1).state.condition, 100);

    entt::registry world;
    const auto entity = world.create();
    world.emplace<SimulationIdentityComponent>(entity, kChestId);
    world.emplace<C::ContainerComponent>(entity, chest);
    const auto bytes = C::CanonicalContainerState(world);
    C::ContainerSnapshot loaded;
    ASSERT_TRUE(C::LoadContainerSnapshot(bytes, defs, items, loaded, error)) << error;
    entt::registry restored;
    C::ApplyContainerSnapshot(restored, loaded);
    EXPECT_EQ(C::CanonicalContainerState(restored), bytes);
    const auto delta = C::BuildContainerDelta(restored, batch.made_tick, {});
    C::ContainerDeltaMsg decoded;
    ASSERT_TRUE(C::DecodeContainerDelta(C::EncodeContainerDelta(delta), decoded));
    ASSERT_EQ(decoded.changed.size(), 1u);
    EXPECT_EQ(decoded.changed.front().slots, chest.store.slots);
    ASSERT_TRUE(C::DecodeContainerDelta(C::EncodeContainerDelta(delta), decoded, &items));
    auto malformed = delta;
    malformed.changed.front().slots.at(1).count = 2;
    EXPECT_FALSE(C::DecodeContainerDelta(C::EncodeContainerDelta(malformed), decoded, &items));
    malformed = delta;
    malformed.changed.front().slots.at(2) = {"test_apple", 1, {.condition = 42}};
    EXPECT_FALSE(C::DecodeContainerDelta(C::EncodeContainerDelta(malformed), decoded, &items));
    malformed = delta;
    malformed.changed.front().slots.front().state.condition = 101;
    EXPECT_FALSE(C::DecodeContainerDelta(C::EncodeContainerDelta(malformed), decoded));
    malformed = delta;
    --malformed.server_tick;
    EXPECT_FALSE(C::DecodeContainerDelta(C::EncodeContainerDelta(malformed), decoded));
    EXPECT_EQ(decoded.changed.front().slots, chest.store.slots);
}

TEST_F(ContainerTest,
       CellsAndTheChargeAnchorSurviveSaveAndReplicationWhilePlainWorldsKeepTheirBytes) {
    std::string error;
    ASSERT_TRUE(items.Add("test_cell", {30, 40, 1, {}, C::ItemStateKind::Cell}, error)) << error;
    ASSERT_TRUE(items.Add(
        "test_spade", {100, 200, 1, {}, C::ItemStateKind::SocketTool, "test_cell"}, error))
        << error;
    const auto world_with = [&](const C::ContainerComponent& c) {
        entt::registry world;
        const auto entity = world.create();
        world.emplace<SimulationIdentityComponent>(entity, kChestId);
        world.emplace<C::ContainerComponent>(entity, c);
        return world;
    };
    const auto bytes_of = [&](const C::ContainerComponent& c) {
        return C::CanonicalContainerState(world_with(c));
    };
    const auto loads = [&](const std::string& bytes, C::ContainerSnapshot& out) {
        std::string why;
        return C::LoadContainerSnapshot(bytes, defs, items, out, why);
    };
    // Re-seals the trailing checksum after a deliberate edit, so only the layout is on trial.
    const auto sealed = [](std::string bytes) {
        bytes.resize(bytes.size() - 8);
        const auto sum = Luminumbra::Core::Fnv1a64(
            bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
        for (unsigned i = 0; i < 8; ++i)
            bytes.push_back(static_cast<char>((sum >> (8 * i)) & 0xffu));
        return bytes;
    };
    constexpr std::size_t kVersionAt = 4; // after the four magic bytes

    // A world without cells keeps the layout, and so the bytes and hash, it had before cells.
    ASSERT_TRUE(C::Insert(Ctx(), chest.store, "test_apple", 2, {.made_tick = 50}) ==
                C::Refusal::None);
    const std::string plain = bytes_of(chest);
    ASSERT_FALSE(plain.empty());
    EXPECT_EQ(static_cast<std::uint8_t>(plain[kVersionAt]), C::kContainerFormatVersion);
    C::ContainerSnapshot snapshot;
    ASSERT_TRUE(loads(plain, snapshot));
    EXPECT_EQ(snapshot.containers.front().state.charge_since_tick, 0u);
    EXPECT_TRUE(snapshot.containers.front().state.SameState(chest));

    // With a cell, a loaded tool and an anchor the wider layout carries every field.
    const C::ItemState cell{
        .cell = {.serial = 7, .charge = 5, .progress = 3, .damaged = 1, .last_turn_plus_one = 60}};
    const C::ItemState spade{.tool_serial = 21, .cell = {.serial = 9, .charge = 40}};
    chest.store.slots[1] = {"test_cell", 1, cell};
    chest.store.slots[2] = {"test_spade", 1, spade};
    chest.charge_since_tick = 77;
    chest.revision = 4;
    const std::string wide = bytes_of(chest);
    EXPECT_EQ(static_cast<std::uint8_t>(wide[kVersionAt]), C::kContainerFormatVersionCells);
    ASSERT_TRUE(loads(wide, snapshot));
    const auto& back = snapshot.containers.front().state;
    EXPECT_EQ(back.store.slots, chest.store.slots);
    EXPECT_EQ(back.charge_since_tick, 77u);
    entt::registry restored;
    C::ApplyContainerSnapshot(restored, snapshot);
    EXPECT_EQ(C::CanonicalContainerState(restored), wide);
    // The anchor is part of the persisted state that tests and the hash compare.
    auto moved = chest;
    moved.charge_since_tick = 78;
    EXPECT_FALSE(moved.SameState(chest));
    EXPECT_NE(bytes_of(moved), wide);

    // A layout named wrongly is refused even when its checksum is right.
    auto mislabeled = plain;
    mislabeled[kVersionAt] = static_cast<char>(C::kContainerFormatVersionCells);
    EXPECT_FALSE(loads(sealed(mislabeled), snapshot)) << "narrow records under the wide label";
    mislabeled = wide;
    mislabeled[kVersionAt] = static_cast<char>(C::kContainerFormatVersion);
    EXPECT_FALSE(loads(sealed(mislabeled), snapshot)) << "wide records under the narrow label";
    // Every cut of the wide layout, sealed again, is refused rather than read short.
    for (std::size_t length = 10; length + 8 < wide.size(); ++length) {
        EXPECT_FALSE(loads(sealed(wide.substr(0, length) + std::string(8, '\0')), snapshot))
            << "length " << length;
    }

    // State no honest save holds is refused whole.
    const auto refused = [&](const char* name,
                             const std::function<void(C::ContainerComponent&)>& edit) {
        auto copy = chest;
        edit(copy);
        C::ContainerSnapshot out;
        EXPECT_FALSE(loads(bytes_of(copy), out)) << name;
    };
    refused("anchor while no cell is held", [&](auto& c) {
        c.store.slots[1] = {};
        c.store.slots[2] = {"test_spade", 1, {.tool_serial = 21}};
    });
    refused("anchor past the clock limit",
            [](auto& c) { c.charge_since_tick = Luminumbra::world::WorldClock::kTickLimit + 1; });
    refused("one serial in two places", [](auto& c) { c.store.slots[2].state.cell.serial = 7; });
    refused("a cell without a serial", [](auto& c) { c.store.slots[1].state = {}; });
    refused("charge stamp past the clock limit", [](auto& c) {
        c.store.slots[1].state.cell.last_turn_plus_one =
            Luminumbra::world::WorldClock::kTickLimit + 1;
    });

    // Replication carries the same whole state, and refuses what could not have been sent.
    const auto delta = C::BuildContainerDelta(world_with(chest), 200, {});
    const auto frame = C::EncodeContainerDelta(delta);
    C::ContainerDeltaMsg decoded;
    ASSERT_TRUE(C::DecodeContainerDelta(frame, decoded, &items));
    ASSERT_EQ(decoded.changed.size(), 1u);
    EXPECT_EQ(decoded.changed.front().slots, chest.store.slots);
    EXPECT_EQ(decoded.changed.front().charge_since_tick, 77u);
    EXPECT_EQ(decoded.changed.front().revision, 4u);
    for (std::size_t length = 0; length + 1 < frame.size(); ++length) {
        C::ContainerDeltaMsg out;
        const std::vector<std::uint8_t> cut(frame.begin(), frame.begin() + length);
        EXPECT_FALSE(length != 0 && C::DecodeContainerDelta(cut, out, &items))
            << "length " << length;
    }
    const auto sends = [&](const std::function<void(C::ContainerDeltaMsg&)>& edit) {
        auto copy = delta;
        edit(copy);
        C::ContainerDeltaMsg out;
        return C::DecodeContainerDelta(C::EncodeContainerDelta(copy), out, &items);
    };
    EXPECT_TRUE(sends([](auto&) {}));
    EXPECT_FALSE(sends([](auto& m) { m.changed.front().charge_since_tick = 201; }))
        << "an anchor later than the message";
    EXPECT_FALSE(sends([](auto& m) {
        m.server_tick = 58;
        m.changed.front().charge_since_tick = 0;
    })) << "a charge stamp later than the message";
    EXPECT_FALSE(sends([](auto& m) { m.changed.front().slots[2].state.cell.serial = 7; }))
        << "one serial in two places";
    // The earlier wire layout is refused, never read as the new one.
    auto older = frame;
    older[3] = '2';
    EXPECT_FALSE(C::DecodeContainerDelta(older, decoded, &items));
}

TEST_F(ContainerTest, SerialClaimsRefuseDuplicatesUnallocatedSerialsAndFutureTurns) {
    const C::ItemState cell{.cell = {.serial = 7, .charge = 5, .last_turn_plus_one = 60}};
    const C::ItemState spade{.tool_serial = 21, .cell = {.serial = 9}};
    C::ItemStore store;
    store.slots.resize(3);
    store.slots[0] = {"test_cell", 1, cell};
    store.slots[1] = {"test_spade", 1, spade};
    constexpr std::uint64_t kCursor = 30;
    std::set<std::uint64_t> seen;
    EXPECT_TRUE(C::ClaimSerials(store, kCursor, 100, seen));
    EXPECT_EQ(seen, (std::set<std::uint64_t>{7, 9, 21}));

    // A second owner holding any of the same serials is a copy.
    for (const std::uint64_t taken : {7u, 9u, 21u}) {
        std::set<std::uint64_t> other{taken};
        EXPECT_FALSE(C::ClaimSerials(store, kCursor, 100, other)) << taken;
    }
    // One item holding the same serial twice is a copy as well.
    C::ItemState twice{.tool_serial = 12, .cell = {.serial = 12}};
    std::set<std::uint64_t> alone;
    EXPECT_FALSE(C::ClaimSerials(twice, kCursor, 100, alone));
    // A serial the allocator never handed out cannot be real; the cursor itself is unallocated.
    C::ItemState beyond{.cell = {.serial = kCursor}};
    alone.clear();
    EXPECT_FALSE(C::ClaimSerials(beyond, kCursor, 100, alone));
    beyond.cell.serial = kCursor - 1;
    EXPECT_TRUE(C::ClaimSerials(beyond, kCursor, 100, alone));
    // A last turn after the current tick cannot have happened yet.
    seen.clear();
    EXPECT_TRUE(C::ClaimSerials(store, kCursor, 59, seen));
    seen.clear();
    EXPECT_FALSE(C::ClaimSerials(store, kCursor, 58, seen));
    // Plain items claim nothing.
    C::ItemStore plain;
    plain.slots.resize(2);
    plain.slots[0] = {"test_apple", 2, {.made_tick = 50}};
    seen.clear();
    EXPECT_TRUE(C::ClaimSerials(plain, 0, 0, seen));
    EXPECT_TRUE(seen.empty());
}

TEST_F(ContainerTest, TheClientMirrorNeverShowsOneSerialInTwoContainers) {
    const C::ItemState cell{.cell = {.serial = 7, .charge = 5}};
    const auto record = [&](std::uint64_t id, std::uint32_t revision, const C::ItemStack& first) {
        C::ContainerReplState state;
        state.id = id;
        state.definition_id = chest.definition_id;
        state.revision = revision;
        state.slots = {first, {"test_apple", 2, {.made_tick = 50}}};
        return state;
    };
    std::map<std::uint64_t, C::ContainerReplState> mirror;
    C::ContainerDeltaMsg first;
    first.changed.push_back(record(100, 1, {"test_cell", 1, cell}));
    C::ApplyContainerDelta(mirror, first);
    ASSERT_EQ(mirror.at(100).slots[0].state.cell.serial, 7u);

    // The cell moves to a second container; that message arrives before the first one's change.
    C::ContainerDeltaMsg moved;
    moved.changed.push_back(record(200, 1, {"test_cell", 1, cell}));
    C::ApplyContainerDelta(mirror, moved);
    EXPECT_EQ(mirror.at(200).slots[0].state.cell.serial, 7u);
    EXPECT_TRUE(mirror.at(100).slots[0].empty()) << "the older place must not still show it";
    // Plain items beside it are untouched.
    EXPECT_EQ(mirror.at(100).slots[1].count, 2u);
    // A later message that empties the first container leaves the second one alone.
    C::ContainerDeltaMsg emptied;
    emptied.changed.push_back(record(100, 2, {}));
    C::ApplyContainerDelta(mirror, emptied);
    EXPECT_EQ(mirror.at(200).slots[0].state.cell.serial, 7u);
}

TEST_F(ContainerTest, ExactMassAndVolumeBoundariesAreAdmitted) {
    OpenChest();
    Give(0, "test_brick", 4);
    Give(1, "test_brick", 4);
    // 4 bricks = 8000 g > 5000 g; 2 bricks = 4000 g fits, 2 more brings 8000 g.
    EXPECT_EQ(C::CheckPut(Ctx(), chest, Near(), 0, 4), C::Refusal::MassLimit);
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 0, 2).ok());
    EXPECT_EQ(C::StoreMassG(chest.store, items), 4000u);
    EXPECT_EQ(C::CheckPut(Ctx(), chest, Near(), 0, 1), C::Refusal::MassLimit);
    // Pebbles fill the remaining 1000 g exactly: 100 pebbles across slots (stack 20).
    Give(2, "test_pebble", 20);
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 2, 20).ok());
    EXPECT_EQ(C::StoreMassG(chest.store, items), 4200u);
}

TEST_F(ContainerTest, TransferMovesBetweenContainersAndEmitsPairedCues) {
    OpenChest();
    OpenJar();
    chest.store.slots[0] = {"test_apple", 3};
    const std::uint32_t chest_rev = chest.revision, jar_rev = jar.revision;
    ASSERT_TRUE(C::Transfer(Ctx(), kChestId, chest, kJarId, jar, Near(), 0, 2).ok());
    EXPECT_EQ(chest.store.slots[0].count, 1u);
    EXPECT_EQ(jar.store.slots[0], (C::ItemStack{"test_apple", 2}));
    EXPECT_EQ(chest.revision, chest_rev + 1);
    EXPECT_EQ(jar.revision, jar_rev + 1);
    const auto drained = events.Drain();
    ASSERT_EQ(drained.size(), 2u);
    EXPECT_EQ(drained[0].kind, C::EventKind::ItemTaken);
    EXPECT_EQ(drained[0].container_id, kChestId);
    EXPECT_EQ(drained[1].kind, C::EventKind::ItemPut);
    EXPECT_EQ(drained[1].container_id, kJarId);
    EXPECT_EQ(drained[1].item_id, "test_apple");
    // Both containers must be in reach.
    jar.access_x_mm = 5000;
    EXPECT_EQ(C::CheckTransfer(Ctx(), chest, jar, Near(), 0, 1), C::Refusal::OutOfReach);
}

TEST_F(ContainerTest, EventStreamIsBoundedAndCountsDroppedEvents) {
    for (std::size_t i = 0; i < C::ContainerEventStream::kMaxEvents + 5; ++i)
        (void)C::Open(Ctx(), kChestId, chest, Far()); // each is a Refused event
    EXPECT_EQ(events.pending().size(), C::ContainerEventStream::kMaxEvents);
    EXPECT_EQ(events.dropped(), 5u);
    (void)events.Drain();
    EXPECT_EQ(events.dropped(), 0u);
}

TEST_F(ContainerTest, ContextActionListShowsDisabledRowsWithReasons) {
    Give(0, "test_apple", 2);
    auto actions = C::ListContextActions(Ctx(), chest, Near());
    ASSERT_GE(actions.size(), 3u);
    EXPECT_EQ(actions[0].verb, C::Verb::Open);
    EXPECT_TRUE(actions[0].enabled());
    EXPECT_EQ(actions[1].verb, C::Verb::Lock);
    EXPECT_TRUE(actions[1].enabled());
    const auto put = std::find_if(actions.begin(), actions.end(), [](const C::ContextAction& a) {
        return a.verb == C::Verb::Put;
    });
    ASSERT_NE(put, actions.end());
    EXPECT_EQ(put->why_not, C::Refusal::NotOpen);
    OpenChest();
    chest.store.slots[2] = {"test_pebble", 4};
    actions = C::ListContextActions(Ctx(), chest, Near());
    EXPECT_EQ(actions[0].verb, C::Verb::Close);
    for (const auto& a : actions) {
        if (a.verb == C::Verb::Take || a.verb == C::Verb::Put) {
            EXPECT_TRUE(a.enabled()) << C::VerbName(a.verb);
        }
    }
    // The list is exactly what the verbs would do.
    for (const auto& a : actions) {
        if (a.verb == C::Verb::Take) {
            EXPECT_EQ(C::CheckTake(Ctx(), chest, Near(), a.slot, a.count), a.why_not);
        }
    }
    EXPECT_EQ(C::ListContextActions(Ctx(), chest, Far())[0].why_not, C::Refusal::OutOfReach);
}

TEST_F(ContainerTest, AiActorUsesTheSameVerbsAsAPlayer) {
    // An AI is an Actor with a position and a carried store; there is no AI-specific path.
    C::ItemStore creature_pack = C::MakeStore(2, 1000, 1000);
    C::Actor creature{-700, 100, 0, &creature_pack};
    ASSERT_TRUE(C::Open(Ctx(), kJarId, jar, creature).ok());
    jar.store.slots[0] = {"test_apple", 2};
    ASSERT_TRUE(C::Take(Ctx(), kJarId, jar, creature, 0, 2).ok());
    EXPECT_EQ(creature_pack.slots[0], (C::ItemStack{"test_apple", 2}));
}

// --- Zero-instance behaviour
// -----------------------------------------------------------------------

TEST_F(ContainerTest, RegistryWithoutContainersDoesNoWorkAndEmitsNothing) {
    entt::registry registry;
    (void)registry.create();
    C::TickContainers(registry, Ctx());
    EXPECT_TRUE(events.pending().empty());
    EXPECT_TRUE(C::CanonicalContainerState(registry).empty());
    EXPECT_TRUE(C::SerializeContainerSnapshot(C::BuildContainerSnapshot(registry)).empty());
}

TEST_F(ContainerTest, TickContainersSettlesInAscendingIdentityOrderRegardlessOfCreationOrder) {
    for (const bool reverse : {false, true}) {
        entt::registry registry;
        std::vector<std::uint64_t> ids = {31, 7, 19};
        if (reverse)
            std::reverse(ids.begin(), ids.end());
        for (const auto id : ids) {
            const auto e = registry.create();
            registry.emplace<SimulationIdentityComponent>(e, id);
            auto& c = registry.emplace<C::ContainerComponent>(
                e, C::MakeContainer(*defs.Find("test_chest")));
            ASSERT_TRUE(C::Open(Ctx(), id, c, Near()).ok());
        }
        (void)events.Drain();
        for (int i = 0; i < 6; ++i)
            C::TickContainers(registry, Ctx());
        const auto drained = events.Drain();
        ASSERT_EQ(drained.size(), 3u);
        EXPECT_EQ(drained[0].container_id, 7u);
        EXPECT_EQ(drained[1].container_id, 19u);
        EXPECT_EQ(drained[2].container_id, 31u);
    }
}

// --- Persistence ---------------------------------------------------------------------------------

entt::registry MakeWorld(Harness& t, bool reverse) {
    entt::registry registry;
    std::vector<std::pair<std::uint64_t, const char*>> specs = {{kChestId, "test_chest"},
                                                                {kJarId, "test_jar"}};
    if (reverse)
        std::reverse(specs.begin(), specs.end());
    for (const auto& [id, def] : specs) {
        const auto e = registry.create();
        registry.emplace<SimulationIdentityComponent>(e, id);
        registry.emplace<C::ContainerComponent>(e, C::MakeContainer(*t.defs.Find(def)));
    }
    return registry;
}

void Populate(Harness& t, entt::registry& registry) {
    for (const auto e : registry.view<C::ContainerComponent>()) {
        auto& c = registry.get<C::ContainerComponent>(e);
        const auto id = registry.get<SimulationIdentityComponent>(e).id;
        if (id == kChestId) {
            c.store.slots[0] = {"test_apple", 3};
            c.store.slots[2] = {"test_brick", 1};
            ASSERT_TRUE(C::Lock(t.Ctx(), id, c, t.Near(), 424242).ok());
        } else {
            c.store.slots[1] = {"test_flask", 1};
            ASSERT_TRUE(C::Open(t.Ctx(), id, c, t.Near()).ok());
        }
    }
}

TEST_F(ContainerTest, SaveRoundTripIsByteExactAndIndependentOfCreationOrder) {
    entt::registry a = MakeWorld(*this, false);
    entt::registry b = MakeWorld(*this, true);
    Populate(*this, a);
    Populate(*this, b);
    const std::string bytes = C::CanonicalContainerState(a);
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes, C::CanonicalContainerState(b));

    C::ContainerSnapshot loaded;
    std::string error;
    ASSERT_TRUE(C::LoadContainerSnapshot(bytes, defs, items, loaded, error)) << error;
    entt::registry restored;
    C::ApplyContainerSnapshot(restored, loaded);
    EXPECT_EQ(C::CanonicalContainerState(restored), bytes);
    // Restored limits and filters come from the kit, not the save.
    for (const auto e : restored.view<C::ContainerComponent>()) {
        const auto& c = restored.get<C::ContainerComponent>(e);
        EXPECT_EQ(c.store.max_mass_g, defs.Find(c.definition_id)->max_mass_g);
    }
}

TEST_F(ContainerTest, SaveRoundTripThroughTheMemberFile) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    const std::string bytes = C::CanonicalContainerState(world);
    const auto dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("containers");
    std::string error;
    ASSERT_TRUE(C::WriteContainerStateMember(dir, bytes, error)) << error;
    std::string read;
    ASSERT_TRUE(C::ReadContainerStateMember(dir, read, error)) << error;
    EXPECT_EQ(read, bytes);
    // Emptying the containers removes the member so they do not resurrect on reopen.
    ASSERT_TRUE(C::WriteContainerStateMember(dir, {}, error)) << error;
    ASSERT_TRUE(C::ReadContainerStateMember(dir, read, error)) << error;
    EXPECT_TRUE(read.empty());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_F(ContainerTest, DecodeRefusesEveryTruncationAndLeavesOutputUntouched) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    const std::string bytes = C::CanonicalContainerState(world);
    C::ContainerSnapshot sentinel;
    sentinel.containers.resize(1);
    sentinel.containers[0].id = 99;
    for (std::size_t length = 1; length < bytes.size(); ++length) {
        C::ContainerSnapshot out = sentinel;
        std::string error;
        EXPECT_FALSE(C::LoadContainerSnapshot(
            std::string_view(bytes).substr(0, length), defs, items, out, error))
            << "length " << length;
        EXPECT_EQ(out.containers.size(), 1u);
        EXPECT_EQ(out.containers[0].id, 99u);
    }
    // Any single flipped byte is caught by the checksum or a field check.
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        std::string corrupt = bytes;
        corrupt[index] = static_cast<char>(corrupt[index] ^ 0x5a);
        C::ContainerSnapshot out;
        std::string error;
        EXPECT_FALSE(C::LoadContainerSnapshot(corrupt, defs, items, out, error))
            << "byte " << index;
    }
}

TEST_F(ContainerTest, DecodeRefusesStateThatViolatesTheKitDefinition) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    const auto refuses = [&](const char* name, const std::function<void(entt::registry&)>& mutate) {
        entt::registry copy = MakeWorld(*this, false);
        Populate(*this, copy);
        mutate(copy);
        const std::string bytes = C::CanonicalContainerState(copy);
        C::ContainerSnapshot out;
        std::string error;
        EXPECT_FALSE(C::LoadContainerSnapshot(bytes, defs, items, out, error)) << name;
        EXPECT_FALSE(error.empty()) << name;
    };
    const auto chest_of = [&](entt::registry& r) -> C::ContainerComponent& {
        for (const auto e : r.view<C::ContainerComponent>())
            if (r.get<SimulationIdentityComponent>(e).id == kChestId)
                return r.get<C::ContainerComponent>(e);
        throw std::logic_error("chest missing");
    };
    refuses("unknown definition", [&](auto& r) { chest_of(r).definition_id = "test_ghost"; });
    refuses("slot count differs", [&](auto& r) { chest_of(r).store.slots.pop_back(); });
    refuses("unknown item", [&](auto& r) { chest_of(r).store.slots[1] = {"test_ghost", 1}; });
    refuses("stack over item limit",
            [&](auto& r) { chest_of(r).store.slots[1] = {"test_pebble", 21}; });
    refuses("worn food", [&](auto& r) { chest_of(r).store.slots.front().state.condition = 42; });
    refuses("dated brick", [&](auto& r) { chest_of(r).store.slots.at(2).state.made_tick = 1; });
    refuses("dated empty slot",
            [&](auto& r) { chest_of(r).store.slots.at(1).state.made_tick = 1; });
    refuses("filtered item", [&](auto& r) { chest_of(r).store.slots[1] = {"test_flask", 1}; });
    refuses("over the mass limit",
            [&](auto& r) { chest_of(r).store.slots[1] = {"test_brick", 4}; });
    refuses("settle without movement", [&](auto& r) { chest_of(r).settle_remaining = 3; });
    refuses("locked while open", [&](auto& r) { chest_of(r).lid = C::LidState::Open; });
    refuses("lock code while unlocked", [&](auto& r) { chest_of(r).locked = false; });
}

TEST_F(ContainerTest, ZeroContainersContributeNothingToAnyHash) {
    entt::registry empty;
    C::ContainerAuthorityContributor contributor;
    contributor.Refresh(empty);
    EXPECT_TRUE(contributor.canonical_state().empty());
    EXPECT_TRUE(contributor.ComputeHash().empty());
    Luminumbra::Persistence::AuthorityContributorRegistry registry;
    ASSERT_TRUE(registry.Register(contributor));
    EXPECT_TRUE(registry.SerializeCanonicalState().empty());
    // The registered-but-empty contributor leaves the legacy golden hashes byte-identical.
    EXPECT_EQ(Luminumbra::Persistence::ComposeWorldHash(
                  "chunk", "wind", "weather", "aether", "scent", "ecology", "plant", registry),
              "76950c71eb8bf95e");
    EXPECT_EQ(Luminumbra::Persistence::ComposeWorldHash("", "", "", "", "", "", "", registry),
              "9deb9f80f9012248");
}

TEST_F(ContainerTest, ContainersChangeTheHashAndContentChangesItAgain) {
    entt::registry world = MakeWorld(*this, false);
    C::ContainerAuthorityContributor contributor;
    Luminumbra::Persistence::AuthorityContributorRegistry registry;
    ASSERT_TRUE(registry.Register(contributor));
    const auto hash = [&] {
        contributor.Refresh(world);
        return Luminumbra::Persistence::ComposeWorldHash(
            "chunk", "wind", "weather", "aether", "scent", "ecology", "plant", registry);
    };
    const std::string with_empty_containers = hash();
    EXPECT_NE(with_empty_containers, "76950c71eb8bf95e");
    Populate(*this, world);
    const std::string with_content = hash();
    EXPECT_NE(with_content, with_empty_containers);
    EXPECT_EQ(hash(), with_content); // stable across repeated reads
    world.clear();
    EXPECT_EQ(hash(), "76950c71eb8bf95e"); // removing every container restores the legacy hash
}

// --- Replication ---------------------------------------------------------------------------------

TEST_F(ContainerTest, ReplicationDeltaMirrorsServerStateAndNeverSendsTheLockCode) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    std::map<std::uint64_t, C::ContainerReplState> mirror;
    C::AckedRevisions acked;
    auto msg = C::BuildContainerDelta(world, 200, acked);
    ASSERT_EQ(msg.changed.size(), 2u);
    EXPECT_LT(msg.changed[0].id, msg.changed[1].id);
    const auto frame = C::EncodeContainerDelta(msg);
    // The secret lock code (424242 = 0x67932) must not appear on the wire.
    const std::vector<std::uint8_t> secret = {0x32, 0x79, 0x06, 0x00};
    EXPECT_EQ(std::search(frame.begin(), frame.end(), secret.begin(), secret.end()), frame.end());
    C::ContainerDeltaMsg decoded;
    ASSERT_TRUE(C::DecodeContainerDelta(frame, decoded));
    EXPECT_EQ(decoded.changed, msg.changed);
    C::ApplyContainerDelta(mirror, decoded);
    C::AckContainerDelta(acked, decoded);
    EXPECT_EQ(mirror.size(), 2u);
    EXPECT_TRUE(mirror.at(kChestId).locked);
    EXPECT_EQ(mirror.at(kChestId).slots[0], (C::ItemStack{"test_apple", 3}));

    // Acked and unchanged: nothing is sent.
    const auto quiet = C::BuildContainerDelta(world, 201, acked);
    EXPECT_TRUE(quiet.empty());
    EXPECT_TRUE(C::EncodeContainerDelta(quiet).empty());

    // One change goes out alone.
    for (const auto e : world.view<C::ContainerComponent>()) {
        if (world.get<SimulationIdentityComponent>(e).id == kJarId) {
            auto& jar_c = world.get<C::ContainerComponent>(e);
            jar_c.store.slots[0] = {"test_apple", 1};
            ++jar_c.revision;
        }
    }
    const auto one = C::BuildContainerDelta(world, 202, acked);
    ASSERT_EQ(one.changed.size(), 1u);
    EXPECT_EQ(one.changed[0].id, kJarId);
    // A dropped message strands nothing: without an ack the same change is sent again.
    EXPECT_EQ(C::BuildContainerDelta(world, 203, acked).changed, one.changed);
}

TEST_F(ContainerTest, ReplicationBudgetsDeferExcessAndDeliveryCompletesAfterAcks) {
    entt::registry world;
    for (std::uint64_t id = 1; id <= 10; ++id) {
        const auto e = world.create();
        world.emplace<SimulationIdentityComponent>(e, id);
        world.emplace<C::ContainerComponent>(e, C::MakeContainer(*defs.Find("test_jar")));
    }
    C::ContainerReplBudgets budgets;
    budgets.max_records = 4;
    std::map<std::uint64_t, C::ContainerReplState> mirror;
    C::AckedRevisions acked;
    std::size_t messages = 0;
    while (true) {
        const auto msg = C::BuildContainerDelta(world, messages, acked, budgets);
        if (msg.empty())
            break;
        EXPECT_LE(msg.changed.size(), 4u);
        C::ApplyContainerDelta(mirror, msg);
        C::AckContainerDelta(acked, msg);
        ASSERT_LT(++messages, 10u);
    }
    EXPECT_EQ(messages, 3u);
    EXPECT_EQ(mirror.size(), 10u);

    // The byte budget always admits at least one record so progress is guaranteed.
    C::ContainerReplBudgets tiny;
    tiny.max_bytes = 1;
    const auto first = C::BuildContainerDelta(world, 0, {}, tiny);
    EXPECT_EQ(first.changed.size(), 1u);
}

TEST_F(ContainerTest, ReplicationReportsRemovedAndHonoursInterest) {
    entt::registry world = MakeWorld(*this, false);
    C::AckedRevisions acked;
    auto msg = C::BuildContainerDelta(world, 1, acked);
    C::AckContainerDelta(acked, msg);
    const auto only_jar = [](std::uint64_t id) {
        return id == kJarId;
    };
    const auto narrowed = C::BuildContainerDelta(world, 2, acked, {}, only_jar);
    EXPECT_TRUE(narrowed.changed.empty());
    ASSERT_EQ(narrowed.removed.size(), 1u);
    EXPECT_EQ(narrowed.removed[0], kChestId);
    world.clear();
    const auto gone = C::BuildContainerDelta(world, 3, acked);
    EXPECT_EQ(gone.removed.size(), 2u);
    std::map<std::uint64_t, C::ContainerReplState> mirror;
    C::ApplyContainerDelta(mirror, msg);
    C::ApplyContainerDelta(mirror, gone);
    EXPECT_TRUE(mirror.empty());
}

TEST_F(ContainerTest, ReplicationDecodeRefusesEveryTruncation) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    const auto frame = C::EncodeContainerDelta(C::BuildContainerDelta(world, 5, {}));
    for (std::size_t length = 1; length < frame.size(); ++length) {
        const std::vector<std::uint8_t> cut(frame.begin(), frame.begin() + length);
        C::ContainerDeltaMsg out;
        EXPECT_FALSE(C::DecodeContainerDelta(cut, out)) << "length " << length;
    }
    C::ContainerDeltaMsg out;
    EXPECT_TRUE(C::DecodeContainerDelta({}, out));
    EXPECT_TRUE(out.empty());
}

// --- Replication endpoint wiring -----------------------------------------------------------------

namespace N = Luminumbra::Net;

// Forwards to a transport and records every frame sent through it.
struct RecordingTransport final : N::ILockstepTransport {
    explicit RecordingTransport(N::ILockstepTransport& inner_transport)
        : inner(inner_transport) {}
    bool SendFrame(const std::vector<std::uint8_t>& frame, N::FrameDelivery delivery) override {
        sent.push_back(frame);
        return drop_sends ? true : inner.SendFrame(frame, delivery);
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override {
        return inner.TryReceiveFrame(out);
    }
    [[nodiscard]] bool IsPeerConnected() const override {
        return inner.IsPeerConnected();
    }
    void Close() override {
        inner.Close();
    }
    N::ILockstepTransport& inner;
    std::vector<std::vector<std::uint8_t>> sent;
    bool drop_sends = false;
};

entt::registry MakeJars(Harness& t, std::uint64_t count) {
    entt::registry world;
    for (std::uint64_t id = 1; id <= count; ++id) {
        const auto e = world.create();
        world.emplace<SimulationIdentityComponent>(e, id);
        auto jar = C::MakeContainer(*t.defs.Find("test_jar"));
        jar.store.slots[0] = {"test_apple", static_cast<std::uint32_t>(id)};
        world.emplace<C::ContainerComponent>(e, std::move(jar));
    }
    return world;
}

TEST_F(ContainerTest, CustodyEndpointChecksCatalogueBeforeUpdatingMirror) {
    std::string error;
    ASSERT_TRUE(items.Add("test_axe", {10, 20, 1, {}, C::ItemStateKind::Condition}, error));
    auto pair = N::MakeLoopbackPair();
    N::ReplicationClient client(7, pair.second.get(), &items);
    auto world = MakeJars(*this, 1);
    auto delta = C::BuildContainerDelta(world, 10, {});
    ASSERT_EQ(delta.changed.size(), 1u);
    ASSERT_FALSE(delta.changed.front().slots.empty());
    const auto receive = [&](const C::ItemStack& stack) {
        delta.changed.front().slots.front() = stack;
        const auto bytes = C::EncodeContainerDelta(delta);
        C::ContainerDeltaMsg generic;
        ASSERT_TRUE(C::DecodeContainerDelta(bytes, generic));
        const auto frame = N::EncodeContainerFrame(N::ReplMessageType::ContainerDelta, bytes);
        ASSERT_FALSE(frame.empty());
        ASSERT_TRUE(pair.first->SendFrame(frame));
        client.PumpInbound();
    };
    receive({"test_axe", 2});
    EXPECT_TRUE(client.container_mirror().empty());
    receive({"test_apple", 1, {.condition = 42}});
    EXPECT_TRUE(client.container_mirror().empty());
    receive({"test_axe", 1, {.condition = 42}});
    ASSERT_EQ(client.container_mirror().size(), 1u);
    EXPECT_EQ(client.container_mirror().at(1).slots.front().state.condition, 42);
}

TEST_F(ContainerTest, EndpointDeliversBudgetedDeltasAndFoldsClientAcks) {
    entt::registry world = MakeJars(*this, 10);
    auto pair = N::MakeLoopbackPair();
    RecordingTransport server_end(*pair.first);
    N::ReplicationServer server;
    server.AddClient(7, &server_end);
    N::ReplicationClient client(7, pair.second.get());
    C::ContainerReplBudgets budgets;
    budgets.max_records = 4;

    std::size_t rounds = 0;
    while (client.container_mirror().size() < 10) {
        ASSERT_LT(++rounds, 8u);
        EXPECT_EQ(server.BroadcastContainerDeltas(rounds, world, budgets), 1u);
        client.PumpInbound();
        server.PumpInbound();
    }
    // 10 records at 4 per message: three messages, never more than the budget each.
    EXPECT_EQ(rounds, 3u);
    ASSERT_EQ(server_end.sent.size(), 3u);
    for (const auto& frame : server_end.sent) {
        std::vector<std::uint8_t> payload;
        C::ContainerDeltaMsg msg;
        ASSERT_TRUE(N::DecodeContainerFrame(frame, N::ReplMessageType::ContainerDelta, payload));
        ASSERT_TRUE(C::DecodeContainerDelta(payload, msg));
        EXPECT_LE(msg.changed.size(), 4u);
    }
    ASSERT_NE(server.ContainerAcked(7), nullptr);
    EXPECT_EQ(server.ContainerAcked(7)->size(), 10u);
    // Everything is acked: nothing more is sent.
    EXPECT_EQ(server.BroadcastContainerDeltas(99, world, budgets), 0u);
    EXPECT_EQ(client.container_mirror().at(3).slots[0], (C::ItemStack{"test_apple", 3}));

    // One change goes out alone, then the removal of a destroyed container.
    for (const auto e : world.view<C::ContainerComponent>()) {
        if (world.get<SimulationIdentityComponent>(e).id == 5) {
            auto& container = world.get<C::ContainerComponent>(e);
            container.store.slots[0] = {"test_apple", 1};
            ++container.revision;
        }
    }
    EXPECT_EQ(server.BroadcastContainerDeltas(100, world, budgets), 1u);
    client.PumpInbound();
    server.PumpInbound();
    EXPECT_EQ(client.container_mirror().at(5).slots[0], (C::ItemStack{"test_apple", 1}));
    for (const auto e : world.view<SimulationIdentityComponent>()) {
        if (world.get<SimulationIdentityComponent>(e).id == 9) {
            world.destroy(e);
            break;
        }
    }
    EXPECT_EQ(server.BroadcastContainerDeltas(101, world, budgets), 1u);
    client.PumpInbound();
    server.PumpInbound();
    EXPECT_FALSE(client.container_mirror().contains(9));
    EXPECT_FALSE(server.ContainerAcked(7)->contains(9));
    EXPECT_EQ(server.BroadcastContainerDeltas(102, world, budgets), 0u);
}

TEST_F(ContainerTest, EndpointResendsUntilAckedAndNeverPutsTheLockCodeOnTheWire) {
    entt::registry world = MakeWorld(*this, false);
    Populate(*this, world);
    auto pair = N::MakeLoopbackPair();
    RecordingTransport server_end(*pair.first);
    N::ReplicationServer server;
    server.AddClient(1, &server_end);
    N::ReplicationClient client(1, pair.second.get());

    // The client's ack is lost: the server cannot assume delivery and resends the same state.
    EXPECT_EQ(server.BroadcastContainerDeltas(10, world), 1u);
    client.PumpInbound();
    std::vector<std::uint8_t> lost_ack;
    while (pair.first->TryReceiveFrame(lost_ack)) {}
    EXPECT_TRUE(server.ContainerAcked(1)->empty());
    EXPECT_EQ(server.BroadcastContainerDeltas(11, world), 1u);
    client.PumpInbound(); // Re-applies the same state and acks again, this time delivered.
    server.PumpInbound();
    EXPECT_EQ(server.ContainerAcked(1)->size(), 2u);
    EXPECT_EQ(server.BroadcastContainerDeltas(12, world), 0u);
    ASSERT_EQ(client.container_mirror().size(), 2u);
    EXPECT_TRUE(client.container_mirror().at(kChestId).locked);

    // The secret lock code (424242 = 0x67932) appears in no frame the server sent.
    const std::vector<std::uint8_t> secret = {0x32, 0x79, 0x06, 0x00};
    for (const auto& frame : server_end.sent)
        EXPECT_EQ(std::search(frame.begin(), frame.end(), secret.begin(), secret.end()),
                  frame.end());
}

TEST_F(ContainerTest, EndpointHonoursPerClientInterestAndRetriesRefusedSends) {
    entt::registry world = MakeJars(*this, 6);
    auto near_pair = N::MakeLoopbackPair();
    auto far_pair = N::MakeLoopbackPair();
    RecordingTransport near_end(*near_pair.first);
    RecordingTransport far_end(*far_pair.first);
    N::ReplicationServer server;
    server.AddClient(1, &near_end);
    server.AddClient(2, &far_end);
    N::ReplicationClient near_client(1, near_pair.second.get());
    N::ReplicationClient far_client(2, far_pair.second.get());
    const auto interest_for = [](std::uint32_t client) {
        return C::InterestFilter(
            [client](std::uint64_t id) { return client == 1 ? id <= 3 : id > 3; });
    };
    EXPECT_EQ(server.BroadcastContainerDeltas(1, world, {}, interest_for), 2u);
    near_client.PumpInbound();
    far_client.PumpInbound();
    server.PumpInbound();
    EXPECT_EQ(near_client.container_mirror().size(), 3u);
    EXPECT_EQ(far_client.container_mirror().size(), 3u);
    EXPECT_TRUE(near_client.container_mirror().contains(1));
    EXPECT_FALSE(near_client.container_mirror().contains(4));
    EXPECT_TRUE(far_client.container_mirror().contains(6));

    // A client whose interest narrows is told to drop what fell outside it.
    const auto narrowed = [](std::uint32_t) {
        return C::InterestFilter([](std::uint64_t id) { return id == 1; });
    };
    EXPECT_EQ(server.BroadcastContainerDeltas(2, world, {}, narrowed), 2u);
    near_client.PumpInbound();
    far_client.PumpInbound();
    server.PumpInbound();
    EXPECT_EQ(near_client.container_mirror().size(), 1u);
    EXPECT_EQ(far_client.container_mirror().size(), 1u);
}

TEST_F(ContainerTest, ClientIgnoresStaleReorderedAndMalformedContainerFrames) {
    entt::registry world = MakeJars(*this, 2);
    auto pair = N::MakeLoopbackPair();
    N::ReplicationClient client(1, pair.second.get());
    const auto deliver = [&](std::uint64_t frame_tick, std::uint32_t apples) {
        entt::registry local = MakeJars(*this, 2);
        for (const auto e : local.view<C::ContainerComponent>())
            local.get<C::ContainerComponent>(e).store.slots[0] = {"test_apple", apples};
        const auto delta = C::BuildContainerDelta(local, frame_tick, {});
        const auto frame = N::EncodeContainerFrame(N::ReplMessageType::ContainerDelta,
                                                   C::EncodeContainerDelta(delta));
        ASSERT_FALSE(frame.empty());
        ASSERT_TRUE(pair.first->SendFrame(frame));
        client.PumpInbound();
    };
    deliver(20, 9);
    ASSERT_EQ(client.container_mirror().size(), 2u);
    EXPECT_EQ(client.container_mirror().at(1).slots[0].count, 9u);
    // An older tick arriving later must not regress the mirror.
    deliver(10, 1);
    EXPECT_EQ(client.container_mirror().at(1).slots[0].count, 9u);
    deliver(21, 4);
    EXPECT_EQ(client.container_mirror().at(1).slots[0].count, 4u);

    // Garbage never reaches the mirror or crashes the pump.
    const auto valid =
        N::EncodeContainerFrame(N::ReplMessageType::ContainerDelta,
                                C::EncodeContainerDelta(C::BuildContainerDelta(world, 30, {})));
    for (std::size_t length = 1; length < valid.size(); ++length) {
        ASSERT_TRUE(pair.first->SendFrame(
            std::vector<std::uint8_t>(valid.begin(), valid.begin() + length)));
        client.PumpInbound();
    }
    EXPECT_EQ(client.container_mirror().at(1).slots[0].count, 4u);
    EXPECT_TRUE(N::EncodeContainerFrame(N::ReplMessageType::Snapshot, {1}).empty());
    EXPECT_TRUE(N::EncodeContainerFrame(N::ReplMessageType::ContainerDelta, {}).empty());
}

TEST_F(ContainerTest, ServerBoundsAndRefusesMalformedContainerAcks) {
    auto pair = N::MakeLoopbackPair();
    N::ReplicationServer server;
    server.AddClient(1, pair.first.get());
    const auto send_ack = [&](const std::vector<std::uint8_t>& payload) {
        ASSERT_TRUE(pair.second->SendFrame(
            N::EncodeContainerFrame(N::ReplMessageType::ContainerAck, payload)));
        server.PumpInbound();
    };
    C::ContainerAckMsg ack;
    ack.changed = {{4, 2}, {5, 1}};
    send_ack(C::EncodeContainerAck(ack));
    ASSERT_EQ(server.ContainerAcked(1)->size(), 2u);
    EXPECT_EQ(server.ContainerAcked(1)->at(4), 2u);
    ack = {};
    ack.removed = {4};
    send_ack(C::EncodeContainerAck(ack));
    EXPECT_FALSE(server.ContainerAcked(1)->contains(4));

    // Truncated and trailing-byte payloads change nothing.
    ack = {};
    ack.changed = {{8, 8}};
    const auto good = C::EncodeContainerAck(ack);
    for (std::size_t length = 1; length < good.size(); ++length)
        send_ack(std::vector<std::uint8_t>(good.begin(), good.begin() + length));
    auto padded = good;
    padded.push_back(0);
    send_ack(padded);
    EXPECT_EQ(server.ContainerAcked(1)->size(), 1u);

    // The per-client table is bounded: acks for new ids beyond the cap are ignored.
    C::AckedRevisions full;
    for (std::uint64_t id = 0; id < C::kMaxAckedContainers; ++id)
        full[id + 100] = 1;
    C::ContainerAckMsg overflow;
    overflow.changed = {{1, 1}};
    C::ApplyContainerAck(full, overflow);
    EXPECT_EQ(full.size(), C::kMaxAckedContainers);
    EXPECT_FALSE(full.contains(1));
}

} // namespace

// --- Chargers -----------------------------------------------------------------------------------

namespace {
// One whole unit for every ten ticks in the container, whole up to a hundred. The game derives
// this from its catalogue and its saved calendar; the verbs only pass the numbers along.
class TenTicksAUnit final : public C::StoreCharging {
public:
    [[nodiscard]] bool Charges(const std::string& definition_id) const override {
        return definition_id == "test_chest";
    }
    [[nodiscard]] std::optional<C::CellState> At(const std::string&,
                                                 const std::string&,
                                                 const C::CellState& base,
                                                 std::uint64_t anchor,
                                                 std::uint64_t now) const override {
        ++asked;
        if (anchor > now)
            return std::nullopt;
        auto cell = base;
        cell.charge = static_cast<std::uint16_t>(
            std::min<std::uint64_t>(100, base.charge + (now - anchor) / 10));
        return cell;
    }
    mutable int asked = 0;
};
} // namespace

TEST_F(ContainerTest, ACellCountsFromThePutAndIsSettledOnceOnTheWayOut) {
    std::string error;
    ASSERT_TRUE(items.Add("test_cell", {30, 40, 1, {"food"}, C::ItemStateKind::Cell}, error))
        << error;
    OpenChest();
    OpenJar();
    TenTicksAUnit rules;
    // The action happens at tick 500 although the container step counted only to 100.
    const auto at = [&](std::uint64_t charge_tick, const C::StoreCharging* charging = nullptr) {
        auto ctx = Ctx();
        ctx.chargers = charging ? charging : &rules;
        ctx.charge_tick = charge_tick;
        return ctx;
    };
    const C::CellState cell{.serial = 7, .charge = 5, .progress = 3};
    bag.slots[0] = {"test_cell", 1, {.cell = cell}};

    // Into a container that does not charge: nothing is counted, ever.
    ASSERT_TRUE(C::Put(at(500), kJarId, jar, Near(), 0, 1).ok());
    EXPECT_EQ(jar.charge_since_tick, 0u);
    ASSERT_TRUE(C::Take(at(900), kJarId, jar, Near(), 0, 1).ok());
    EXPECT_EQ(bag.slots[0].state.cell, cell) << "an ordinary container keeps, and does not charge";
    EXPECT_EQ(rules.asked, 0);

    // Without rules nothing charges either, whatever the container.
    ASSERT_TRUE(C::Put(Ctx(), kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(chest.charge_since_tick, 0u);
    ASSERT_TRUE(C::Take(Ctx(), kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(bag.slots[0].state.cell, cell);

    // In a charger: the anchor is the tick of the action, and the stored cell stays as it was.
    ASSERT_TRUE(C::Put(at(500), kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(chest.charge_since_tick, 500u);
    EXPECT_EQ(chest.store.slots[0].state.cell, cell);
    const auto kept = chest;
    EXPECT_EQ(rules.asked, 0) << "putting in settles nothing";

    // A refused withdrawal changes neither the cell, nor the anchor, nor the revision.
    for (auto& slot : bag.slots)
        slot = {"test_pebble", 1};
    EXPECT_EQ(C::Take(at(740), kChestId, chest, Near(), 0, 1).refusal, C::Refusal::NoRoom);
    EXPECT_TRUE(chest.SameState(kept));
    EXPECT_EQ(chest.revision, kept.revision);
    for (auto& slot : bag.slots)
        slot = {};
    EXPECT_EQ(C::Take(at(499), kChestId, chest, Near(), 0, 1).refusal, C::Refusal::NotSettled)
        << "a moment before the cell went in";
    EXPECT_TRUE(chest.SameState(kept));
    EXPECT_EQ(chest.revision, kept.revision);
    EXPECT_TRUE(bag.slots[0].empty());

    // Looking is not an operation: only the verbs ask, and only a successful one changes it.
    EXPECT_EQ(C::CheckTake(at(740), chest, Near(), 0, 1), C::Refusal::None);
    EXPECT_TRUE(chest.SameState(kept));

    // Out at tick 740: 240 ticks, 24 units, once, and the charger counts nothing more.
    rules.asked = 0;
    ASSERT_TRUE(C::Take(at(740), kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(rules.asked, 1);
    EXPECT_EQ(bag.slots[0].state.cell.serial, 7u);
    EXPECT_EQ(bag.slots[0].state.cell.charge, 29u);
    EXPECT_EQ(bag.slots[0].state.cell.progress, 3u);
    EXPECT_EQ(chest.charge_since_tick, 0u);
    EXPECT_TRUE(chest.store.slots[0].empty());

    // Passing from one charger to another carries what was earned and starts a new count; a
    // plain container in between keeps the new charge and counts nothing.
    ASSERT_TRUE(C::Put(at(1000), kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(chest.charge_since_tick, 1000u);
    ASSERT_TRUE(C::Transfer(at(1100), kChestId, chest, kJarId, jar, Near(), 0, 1).ok());
    EXPECT_EQ(jar.store.slots[0].state.cell.charge, 39u);
    EXPECT_EQ(jar.charge_since_tick, 0u);
    EXPECT_EQ(chest.charge_since_tick, 0u);
    ASSERT_TRUE(C::Transfer(at(1200), kJarId, jar, kChestId, chest, Near(), 0, 1).ok());
    EXPECT_EQ(chest.charge_since_tick, 1200u);
    EXPECT_EQ(chest.store.slots[0].state.cell.charge, 39u) << "nothing was earned in the jar";
    EXPECT_EQ(jar.charge_since_tick, 0u);
    // The one cell is in exactly one place all along.
    EXPECT_EQ(Individuals({&bag, &chest.store, &jar.store}).size(), 1u);
}
