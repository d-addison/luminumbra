// Container state through a real world save and load: transactional publication, strict refusal
// of corrupt members, and zero-container saves that stay byte-identical to the legacy format.

#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/containers/ContainerPersistence.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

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
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::world::GameSession;

constexpr std::uint64_t kChestId = 701;
constexpr std::uint64_t kJarId = 702;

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

// A locked chest holding pebbles and a jar holding apples, each with a durable identity.
void AddContainers(GameSession& session, const C::ContainerTables& tables) {
    auto& registry = session.GetRegistry();
    const auto chest = registry.create();
    registry.emplace<SimulationIdentityComponent>(chest, kChestId);
    auto chest_state = C::MakeContainer(*tables.definitions.Find("test_chest"));
    chest_state.store.slots[0] = C::ItemStack{"test_pebble", 7};
    chest_state.locked = true;
    chest_state.lock_code = 424242;
    registry.emplace<C::ContainerComponent>(chest, std::move(chest_state));

    const auto jar = registry.create();
    registry.emplace<SimulationIdentityComponent>(jar, kJarId);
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

    const auto rewrite = [&](const std::string& bytes) {
        std::ofstream out(MemberPath(save), std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    std::string flipped = good;
    flipped[good.size() / 2] = static_cast<char>(flipped[good.size() / 2] ^ 0x5a);
    for (const std::string& bad : {flipped,
                                   good.substr(0, good.size() - 3),
                                   good + "x",
                                   std::string{},
                                   std::string("CTN1")}) {
        rewrite(bad);
        EXPECT_FALSE(target.LoadWorldStateFrom(save)) << "bytes=" << bad.size();
        EXPECT_EQ(C::CanonicalContainerState(target.GetRegistry()), before);
    }
    // The untouched member still loads once restored.
    rewrite(good);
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

    AddContainers(session, *tables);
    const auto filled = capture();
    EXPECT_NE(filled.composite, empty.composite);
    EXPECT_EQ(filled.chunk, empty.chunk);
    EXPECT_EQ(filled.streamed, empty.streamed);

    auto& registry = session.GetRegistry();
    for (const auto entity : registry.view<C::ContainerComponent>()) {
        registry.get<C::ContainerComponent>(entity).store.slots[0] = C::ItemStack{"test_pebble", 9};
        break;
    }
    const auto changed = capture();
    EXPECT_NE(changed.composite, filled.composite);

    for (const auto entity : registry.view<C::ContainerComponent>()) {
        registry.destroy(entity);
    }
    EXPECT_EQ(capture().composite, empty.composite);
}

} // namespace
