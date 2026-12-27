// Container state through a real world save and load: transactional publication, strict refusal
// of corrupt members, zero-container saves that stay byte-identical to the legacy format, and
// regional identity admission against the active-region ledger.

#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"

#include "luminumbra_common/ai/CreaturePersistence.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/containers/ContainerPersistence.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/ecs/EntitySnapshot.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/GroundObjectStore.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifndef CONTAINER_KIT_FIXTURE
#error "CONTAINER_KIT_FIXTURE must point at the container kit fixture"
#endif

namespace fs = std::filesystem;

namespace {

namespace C = Luminumbra::Containers;
using Luminumbra::JobSystem;
using Luminumbra::Components::SimulationIdentityComponent;
using Luminumbra::Persistence::WorldSaveService;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::world::GameSession;
using Luminumbra::world::RegionKey;
using Luminumbra::world::WorldClock;

constexpr std::uint64_t kChestId = 701;
constexpr std::uint64_t kJarId = 702;
// The regional fixtures own one region and have handed out shared ids 1 and 2.
constexpr RegionKey kOwner{10, -3};
constexpr std::uint64_t kRegionalNextId = 3;

std::shared_ptr<const C::ContainerTables> MakeTables() {
    auto tables = std::make_shared<C::ContainerTables>();
    std::string error;
    EXPECT_TRUE(tables->items.Add("test_pebble", {10, 5, 20, {"mineral"}}, error)) << error;
    EXPECT_TRUE(tables->items.Add("test_apple", {150, 200, 10, {"food"}}, error)) << error;
    std::ifstream in(CONTAINER_KIT_FIXTURE, std::ios::binary);
    EXPECT_TRUE(in.good());
    EXPECT_TRUE(tables->definitions.AddFromKitJson(nlohmann::json::parse(in), error)) << error;
    return tables;
}

void ConfigureLegacy(GameSession& session, const HeadlessRoot& root, JobSystem& jobs) {
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    session.SetAetherStateEnabled(false);
}

void ConfigureRegional(GameSession& session, const HeadlessRoot& root, JobSystem& jobs) {
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetRegionSchedulerConfig({.work_limit = 0, .hold_ticks = 8, .reduced_shift = 4});
    session.SetAetherStateEnabled(false);
    session.SetWeatherRainEnabled(false);
    session.SetReplicatedSimulationAnchors({});
}

// Creates a regional world whose ledger owns kOwner and has allocated ids [1, kRegionalNextId).
void CreateRegionalWorld(GameSession& session) {
    ASSERT_TRUE(session.CreateWorld("Regional containers", "1337", "default"));
    const auto save = session.GetWorldSaveDir();
    auto ledger = session.GetActiveRegionLedger();
    ASSERT_TRUE(ledger.reserve_persistent_ids(kRegionalNextId));
    ledger.activate_owned(kOwner, WorldClock{});
    auto metadata = nlohmann::json::parse(ReadClockTestFile(save / "world_info.json"));
    WorldClock{}.write_metadata(metadata);
    // The plant roster carries the allocator cursor and must agree with the ledger.
    const auto plants =
        luminumbra::foliage::BuildPlantEntitySnapshot(session.GetRegistry(), kRegionalNextId);
    std::vector<std::string> errors;
    ASSERT_TRUE(Luminumbra::Test::PublishIndexedSave(
        save,
        [&] {
            return WorldSaveService::save_plant_entities(plants, save, &errors) &&
                   WorldSaveService::save_metadata_and_active_regions(
                       metadata.dump(), ledger, save, &errors);
        },
        &errors))
        << ::testing::PrintToString(errors);
    ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
    ASSERT_EQ(session.GetActiveRegionLedger().next_persistent_id(), kRegionalNextId);
}

std::string CompositeHash(GameSession& session) {
    auto result = session.CaptureAuthorityHashes();
    EXPECT_TRUE(result.capture.has_value());
    return result.capture ? result.capture->composite : std::string();
}

void TickOnce(GameSession& session) {
    session.SetReplicatedSimulationAnchors({});
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    if (const auto& fault = session.GetRegionSchedulerFault())
        FAIL() << fault->message;
}

// A locked chest holding pebbles and a jar holding apples, each with a durable identity.
void AddContainers(GameSession& session,
                   const C::ContainerTables& tables,
                   std::uint64_t chest_id = kChestId,
                   std::uint64_t jar_id = kJarId) {
    auto& registry = session.GetRegistry();
    const auto chest = registry.create();
    registry.emplace<SimulationIdentityComponent>(chest, chest_id);
    auto chest_state = C::MakeContainer(*tables.definitions.Find("test_chest"));
    chest_state.store.slots[0] = C::ItemStack{"test_pebble", 7};
    chest_state.locked = true;
    chest_state.lock_code = 424242;
    registry.emplace<C::ContainerComponent>(chest, std::move(chest_state));

    const auto jar = registry.create();
    registry.emplace<SimulationIdentityComponent>(jar, jar_id);
    auto jar_state = C::MakeContainer(*tables.definitions.Find("test_jar"));
    jar_state.store.slots[1] = C::ItemStack{"test_apple", 3};
    registry.emplace<C::ContainerComponent>(jar, std::move(jar_state));
}

fs::path MemberPath(const fs::path& save) {
    return save / C::kContainerStatePath;
}

TEST(GameSessionContainerPersistenceTest, ContainersRoundTripThroughWorldSaveAndLoad) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Container round trip", "1337", "default"));
    AddContainers(session, *tables);
    const std::string expected = C::CanonicalContainerState(session.GetRegistry());
    ASSERT_FALSE(expected.empty());

    const auto save = root.path() / "container-save";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(fs::exists(MemberPath(save)));
    EXPECT_EQ(ReadClockTestFile(MemberPath(save)), expected);

    GameSession loaded;
    ConfigureLegacy(loaded, root, jobs);
    loaded.SetContainerTables(tables);
    ASSERT_TRUE(loaded.CreateWorld("Container load target", "1337", "default"));
    ASSERT_TRUE(loaded.GetRegistry().view<C::ContainerComponent>().empty());
    ASSERT_TRUE(loaded.LoadWorldStateFrom(save)) << loaded.GetWorldOpenError();
    EXPECT_EQ(C::CanonicalContainerState(loaded.GetRegistry()), expected);
    EXPECT_EQ(loaded.GetRegistry().view<C::ContainerComponent>().size(), 2u);
}

TEST(GameSessionContainerPersistenceTest, LoadReplacesLiveContainersAbsentFromTheSave) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Replace source", "1337", "default"));
    const auto empty_save = root.path() / "empty-save";
    ASSERT_TRUE(session.SaveWorldStateTo(empty_save, nullptr, true));
    EXPECT_FALSE(fs::exists(MemberPath(empty_save)));

    AddContainers(session, *tables);
    ASSERT_EQ(session.GetRegistry().view<C::ContainerComponent>().size(), 2u);
    ASSERT_TRUE(session.LoadWorldStateFrom(empty_save)) << session.GetWorldOpenError();
    EXPECT_TRUE(session.GetRegistry().view<C::ContainerComponent>().empty());
}

TEST(GameSessionContainerPersistenceTest, ZeroContainersWriteNothingAndEmptyingRemovesTheMember) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Zero containers", "1337", "default"));

    const auto save = root.path() / "zero-save";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(MemberPath(save)));
    EXPECT_FALSE(fs::exists(MemberPath(save).parent_path() / "container-state.ctn"));
    const std::string before_hash = Luminumbra::TestSupport::SessionWorldHash(session);

    AddContainers(session, *tables);
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(fs::exists(MemberPath(save)));

    // Emptying the world must not leave a stale member behind to resurrect old state.
    auto& registry = session.GetRegistry();
    const auto owners = registry.view<C::ContainerComponent>();
    const std::vector<entt::entity> doomed(owners.begin(), owners.end());
    registry.destroy(doomed.begin(), doomed.end());
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(MemberPath(save)));
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(session), before_hash);
}

TEST(GameSessionContainerPersistenceTest, CorruptMemberIsRefusedWithoutChangingTheLiveWorld) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Corrupt member", "1337", "default"));
    AddContainers(session, *tables);
    const auto save = root.path() / "corrupt-save";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    const std::string good = ReadClockTestFile(MemberPath(save));
    ASSERT_GT(good.size(), 16u);

    GameSession target;
    ConfigureLegacy(target, root, jobs);
    target.SetContainerTables(tables);
    ASSERT_TRUE(target.CreateWorld("Corrupt target", "1337", "default"));
    const std::string before = C::CanonicalContainerState(target.GetRegistry());

    // Refresh the index digest for the injected bytes so the refusal comes from the container
    // decoder, not from an index digest mismatch.
    const auto rewrite = [&](const std::string& bytes) {
        ASSERT_TRUE(Luminumbra::Test::WriteIndexedSingleton(
            save, std::string(C::kContainerStatePath), bytes));
    };
    std::string flipped = good;
    flipped[good.size() / 2] = static_cast<char>(flipped[good.size() / 2] ^ 0x5a);
    for (const std::string& bad : {flipped,
                                   good.substr(0, good.size() - 3),
                                   good + "x",
                                   std::string{},
                                   std::string("CTN1")}) {
        ASSERT_NO_FATAL_FAILURE(rewrite(bad));
        EXPECT_FALSE(target.LoadWorldStateFrom(save)) << "bytes=" << bad.size();
        EXPECT_EQ(C::CanonicalContainerState(target.GetRegistry()), before);
    }
    // The untouched member still loads once restored.
    ASSERT_NO_FATAL_FAILURE(rewrite(good));
    EXPECT_TRUE(target.LoadWorldStateFrom(save)) << target.GetWorldOpenError();
}

TEST(GameSessionContainerPersistenceTest, MemberWithoutContainerTablesIsRefused) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("No tables", "1337", "default"));
    AddContainers(session, *tables);
    const auto save = root.path() / "tables-save";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));

    GameSession bare;
    ConfigureLegacy(bare, root, jobs);
    ASSERT_TRUE(bare.CreateWorld("Bare target", "1337", "default"));
    EXPECT_FALSE(bare.LoadWorldStateFrom(save));
    EXPECT_TRUE(bare.GetRegistry().view<C::ContainerComponent>().empty());
}

TEST(GameSessionContainerPersistenceTest, SaveRefusesContainerStateThatViolatesItsDefinition) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Invalid state", "1337", "default"));
    AddContainers(session, *tables);
    // A stack of an unknown item can never be loaded again; the save must not publish it.
    auto& registry = session.GetRegistry();
    for (const auto entity : registry.view<C::ContainerComponent>()) {
        registry.get<C::ContainerComponent>(entity).store.slots[0] =
            C::ItemStack{"test_unknown_item", 1};
        break;
    }
    const auto save = root.path() / "invalid-save";
    EXPECT_FALSE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(MemberPath(save)));
}

TEST(GameSessionContainerPersistenceTest, ContainerStateFeedsTheCompositeWorldHashOnly) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureLegacy(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_TRUE(session.CreateWorld("Container hash", "1337", "default"));

    const auto capture = [&session]() {
        auto result = session.CaptureAuthorityHashes();
        EXPECT_TRUE(result.capture.has_value());
        return result.capture.value_or(Luminumbra::Persistence::AuthorityHashCapture{});
    };
    const auto empty = capture();
    ASSERT_FALSE(empty.composite.empty());
    ASSERT_TRUE(empty.sub.contributors.contains("containers"));
    EXPECT_TRUE(empty.sub.contributors.at("containers").empty());

    AddContainers(session, *tables);
    const auto filled = capture();
    EXPECT_NE(filled.composite, empty.composite);
    EXPECT_EQ(filled.chunk, empty.chunk);
    EXPECT_EQ(filled.streamed, empty.streamed);
    auto& registry = session.GetRegistry();
    ASSERT_TRUE(filled.sub.contributors.contains("containers"));
    EXPECT_EQ(filled.sub.contributors.at("containers"),
              Luminumbra::Persistence::StableChecksum(C::CanonicalContainerState(registry)));

    for (const auto entity : registry.view<C::ContainerComponent>()) {
        registry.get<C::ContainerComponent>(entity).store.slots[0] = C::ItemStack{"test_pebble", 9};
        break;
    }
    const auto changed = capture();
    EXPECT_NE(changed.composite, filled.composite);
    ASSERT_TRUE(changed.sub.contributors.contains("containers"));
    EXPECT_NE(changed.sub.contributors.at("containers"), filled.sub.contributors.at("containers"));
    EXPECT_EQ(changed.sub.contributors.at("containers"),
              Luminumbra::Persistence::StableChecksum(C::CanonicalContainerState(registry)));

    for (const auto entity : registry.view<C::ContainerComponent>()) {
        registry.destroy(entity);
    }
    const auto cleared = capture();
    EXPECT_EQ(cleared.composite, empty.composite);
    EXPECT_EQ(cleared.sub.contributors, empty.sub.contributors);
}

TEST(GameSessionContainerPersistenceTest,
     ActiveRegionContainersKeepStateAndHashAcrossReactivation) {
    for (const bool regions : {false, true}) {
        SCOPED_TRACE(regions);
        const HeadlessRoot root;
        JobSystem jobs;
        jobs.startup(1);
        const auto tables = MakeTables();
        const auto configure = [&](GameSession& game) {
            if (regions)
                ConfigureRegional(game, root, jobs);
            else
                ConfigureLegacy(game, root, jobs);
            game.SetContainerTables(tables);
        };
        GameSession session;
        configure(session);
        if (regions)
            ASSERT_NO_FATAL_FAILURE(CreateRegionalWorld(session));
        else
            ASSERT_TRUE(session.CreateWorld("Legacy containers", "1337", "default"));
        AddContainers(session, *tables, 1, 2);
        // A legacy save does not carry the wind, weather and Aether field state, so the
        // legacy pass saves before its first tick; a regional world ticks its owner first.
        if (regions) {
            ASSERT_NO_FATAL_FAILURE(TickOnce(session));
            ASSERT_TRUE(session.GetActiveRegionLedger().records().contains(kOwner));
        }
        const std::string state = C::CanonicalContainerState(session.GetRegistry());
        const std::string hash = CompositeHash(session);
        ASSERT_FALSE(state.empty());
        ASSERT_FALSE(hash.empty());

        const auto save = root.path() / "reactivation-save";
        ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
        ASSERT_TRUE(fs::exists(MemberPath(save)));
        EXPECT_EQ(fs::exists(WorldSaveService::active_regions_path(save)), regions);
        EXPECT_TRUE(WorldSaveService::validate_save(save));

        GameSession reopened;
        configure(reopened);
        ASSERT_TRUE(reopened.CreateWorld("Reactivation target", "1337", "default"));
        ASSERT_TRUE(reopened.LoadWorldStateFrom(save)) << reopened.GetWorldOpenError();
        EXPECT_EQ(C::CanonicalContainerState(reopened.GetRegistry()), state);
        EXPECT_EQ(CompositeHash(reopened), hash);
        if (regions) {
            EXPECT_EQ(reopened.GetActiveRegionLedger().next_persistent_id(), kRegionalNextId);
            EXPECT_TRUE(reopened.GetActiveRegionLedger().records().contains(kOwner));
        }

        // Re-activation: the next scheduled tick runs on both sides and must not diverge.
        ASSERT_NO_FATAL_FAILURE(TickOnce(session));
        ASSERT_NO_FATAL_FAILURE(TickOnce(reopened));
        if (regions) {
            EXPECT_TRUE(reopened.GetActiveRegionLedger().records().contains(kOwner));
        }
        EXPECT_EQ(C::CanonicalContainerState(reopened.GetRegistry()), state);
        EXPECT_EQ(C::CanonicalContainerState(session.GetRegistry()), state);
        EXPECT_EQ(CompositeHash(reopened), CompositeHash(session));
    }
}

TEST(GameSessionContainerPersistenceTest, RegionalLoadRefusesUnallocatedContainerIds) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureRegional(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_NO_FATAL_FAILURE(CreateRegionalWorld(session));
    AddContainers(session, *tables, 1, 2);
    const auto save = session.GetWorldSaveDir();
    ASSERT_TRUE(session.SaveWorldState());
    ASSERT_TRUE(fs::exists(MemberPath(save)));

    // Republish the indexed save with the jar at next_persistent_id, an id the ledger never
    // handed out; everything else (and the index digest) stays consistent.
    auto snapshot = C::BuildContainerSnapshot(session.GetRegistry());
    ASSERT_EQ(snapshot.containers.size(), 2u);
    snapshot.containers[1].id = kRegionalNextId;
    const std::string unallocated = C::SerializeContainerSnapshot(snapshot);
    const auto input = root.path() / "unallocated-input";
    fs::copy(save, input, fs::copy_options::recursive);
    (void)Luminumbra::Test::PublishIndexedSave(input, [&] {
        auto* transaction = Luminumbra::Persistence::SaveTransaction::active_for(input);
        return transaction && transaction->protect({C::kContainerStatePath}, nullptr) &&
               WorldSaveService::write_member_bytes(
                   input, C::kContainerStatePath, unallocated, nullptr);
    });
    ASSERT_EQ(ReadClockTestFile(MemberPath(input)), unallocated);

    const std::string before = C::CanonicalContainerState(session.GetRegistry());
    std::vector<std::string> errors;
    EXPECT_FALSE(WorldSaveService::validate_save(input, &errors));
    EXPECT_FALSE(session.LoadWorldStateFrom(input));
    EXPECT_EQ(session.GetWorldOpenError(),
              "Corrupt container authority: duplicate or unallocated container ID.");
    // The refusal leaves the live world, its containers and its ledger untouched.
    EXPECT_EQ(C::CanonicalContainerState(session.GetRegistry()), before);
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), kRegionalNextId);
    ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
}

TEST(GameSessionContainerPersistenceTest, RegionalSaveRefusesUnallocatedContainerIds) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    const auto tables = MakeTables();
    GameSession session;
    ConfigureRegional(session, root, jobs);
    session.SetContainerTables(tables);
    ASSERT_NO_FATAL_FAILURE(CreateRegionalWorld(session));
    AddContainers(session, *tables, 1, kRegionalNextId);
    const auto save = root.path() / "unallocated-save";
    EXPECT_FALSE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(MemberPath(save)));
}

TEST(GameSessionContainerPersistenceTest, ContainerIdentitiesMustBeAllocatedAndUnshared) {
    Luminumbra::world::ActiveRegionLedger ledger;
    ASSERT_TRUE(ledger.reserve_persistent_ids(kRegionalNextId + 2));
    const Luminumbra::world::GroundObjectStore ground;
    C::ContainerSnapshot containers;
    containers.containers.push_back({1, {}});
    containers.containers.push_back({3, {}});
    Luminumbra::Ecs::EntityRegistrySnapshot plants;
    luminumbra::ai::CreatureSnapshot creatures;
    const auto check = [&] {
        return Luminumbra::Persistence::ValidateContainerIdentities(
            containers, ledger, ground, plants, creatures);
    };
    EXPECT_EQ(check(), "");
    const std::string refusal =
        "Corrupt container authority: duplicate or unallocated container ID.";

    // A persistent plant or a creature already holding the id is a duplicate.
    plants.entities.push_back({});
    plants.entities.back().entity_id = 3;
    EXPECT_EQ(check(), "") << "legacy plant ids are not shared identities";
    plants.persistent_identity = true;
    EXPECT_EQ(check(), refusal);
    plants.entities.back().entity_id = 2;
    EXPECT_EQ(check(), "");
    creatures.entities.push_back({});
    creatures.entities.back().id = 1;
    EXPECT_EQ(check(), refusal);
    creatures.entities.back().id = 4;
    EXPECT_EQ(check(), "");

    // At or beyond next_persistent_id is unallocated.
    containers.containers.push_back({kRegionalNextId + 2, {}});
    EXPECT_EQ(check(), refusal);
    containers.containers.back().id = kRegionalNextId + 3;
    EXPECT_EQ(check(), refusal);
}

} // namespace
