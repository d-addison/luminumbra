// The join classes as the server uses them: ServerWorldRunner hosts and SessionGuest joins,
// both with streamed terrain. The app itself is covered by server_session_process.py.

#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"
#include "../support/OptionalValue.h"
#include "../support/SessionJoinLink.h"

#include "luminumbra_common/ai/DistantPolicy.h"
#include "luminumbra_common/components/CropLifecycleComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/LogDispatcherSink.h"
#include "luminumbra_common/foliage/SpeciesId.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionWorld.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/GnsTransport.h"
#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/SessionAction.h"
#include "luminumbra_common/world/WorldContainers.h"
#include "luminumbra_server/BalancedBodies.h"
#include "luminumbra_server/HostSecret.h"
#include "luminumbra_server/SessionGuest.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/ostream_sink.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace Luminumbra::Net {
// Reaches the sealed link of a client, to send frames that a client never would.
struct SessionJoinTestPeer {
    static SessionLink& Link(SessionJoinClient& join) {
        return *join.m_link;
    }
};
} // namespace Luminumbra::Net

namespace Luminumbra::Server {
struct SessionGuestTestPeer {
    // Null before Connect.
    static Net::SessionLink* Link(SessionGuest& guest) {
        return guest.m_join ? &Net::SessionJoinTestPeer::Link(*guest.m_join) : nullptr;
    }
};
} // namespace Luminumbra::Server

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Commands = Luminumbra::Commands;
using namespace Luminumbra::Net;
using Luminumbra::Server::GuestForecast;
using Luminumbra::Server::ServerWorldRunner;
using Luminumbra::Server::ServerWorldRunnerConfig;
using Luminumbra::Server::SessionGuest;
using Luminumbra::world::GameSession;
using Luminumbra::World::SessionBodyKey;
using Trace = std::map<std::uint64_t, std::uint64_t>;

// The direction byte of an avatar at a tick: 0 is left, 1 stands still, 2 is right.
std::uint8_t WalkCode(std::uint64_t tick, std::uint8_t id) {
    constexpr std::array<std::uint64_t, 3> kStretch{26, 31, 5};
    auto at = (tick == 0 ? 0 : tick - 1) % (kStretch[0] + kStretch[1] + kStretch[2]);
    std::size_t stretch = 0;
    while (at >= kStretch[stretch])
        at -= kStretch[stretch++];
    return static_cast<std::uint8_t>((stretch + id) % 3);
}

// Commands of the game that dig, and that leave an object, next to the world spawn.
bool RegisterCommands(GameSession& session) {
    const Commands::Argument offset{"offset", Commands::ArgumentType::Float, false, {}, -64, 64};
    Commands::Definition dig;
    dig.name = "test.dig";
    dig.description = "Dig near the spawn";
    dig.arguments = {offset};
    dig.authority = Commands::Authority::Authoritative;
    dig.state = &session;
    dig.execute = [](void* opaque, const Commands::Invocation& invocation) {
        auto& game = *static_cast<GameSession*>(opaque);
        auto& world = *game.GetWorldSystem();
        auto at = game.GetMetadata().spawnPoint;
        at.x += std::get<float>(invocation.arguments[0]);
        at.y = world.GetTerrainHeightAt(at.x, at.z);
        const int changed = world.EditTerrainVoxel(at, 2.0f, false, game.GetPhysicsSystem());
        return Commands::Result{changed > 0 ? Commands::Status::Ok : Commands::Status::Failed,
                                std::to_string(changed)};
    };
    auto drop = dig;
    drop.name = "test.drop";
    drop.description = "Leave an object near the spawn";
    drop.arguments = {offset, offset};
    drop.arguments[1].name = "across";
    drop.execute = [](void* opaque, const Commands::Invocation& invocation) {
        auto& game = *static_cast<GameSession*>(opaque);
        auto at = game.GetMetadata().spawnPoint;
        at.x += std::get<float>(invocation.arguments[0]);
        at.z += std::get<float>(invocation.arguments[1]);
        at.y = game.GetWorldSystem()->GetTerrainHeightAt(at.x, at.z);
        const auto mm = Luminumbra::world::SessionActionAim(at);
        const bool left = mm && game.SpawnGroundObject(7, (*mm)[0], (*mm)[1], (*mm)[2], 0, 0) != 0;
        return Commands::Result{left ? Commands::Status::Ok : Commands::Status::Failed, {}};
    };
    Luminumbra::world::SessionModule module;
    module.commands = {dig, drop};
    return session.RegisterModule("test", module) == Luminumbra::world::SessionModuleResult::Ok;
}

class SessionWorldRunnerTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    std::unique_ptr<ServerWorldRunner> host;
    std::unique_ptr<SessionGuest> guest;
    std::shared_ptr<Support::LinkState> link;
    Trace host_trace;
    Trace guest_trace;

    // The fixture's root holds only world generation data. Add the rest of what ships,
    // with its founder list.
    void ShipFounders() const {
        namespace fs = std::filesystem;
        fs::copy(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common",
                 root.path() / "data/common",
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    }
    ServerWorldRunnerConfig Config() const {
        ServerWorldRunnerConfig config;
        config.root_path = root.root_string();
        config.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
            R"({"sim":{"active_regions":{"enabled":true}}})");
        config.seed = "1337";
        config.surface_radius = 1;
        config.collision_radius = 1;
        config.test_streaming_radius_cap = 2;
        config.autosave_interval_ticks = 0;
        config.register_modules = RegisterCommands;
        return config;
    }
    void Host(ServerWorldRunnerConfig config,
              std::size_t places = 4,
              std::uint64_t reserve_ticks = 100000) {
        SessionJoinLimits limits;
        limits.players = places;
        limits.reserve_ticks = reserve_ticks;
        config.session_host = limits;
        host = std::make_unique<ServerWorldRunner>(std::move(config));
        ASSERT_TRUE(host->Boot()) << host->GetBootError();
        host->on_session_hash = [this](std::uint64_t tick, std::uint64_t hash) {
            host_trace[tick] = hash;
        };
    }
    void CarryGroundItem() {
        using Kind = Luminumbra::world::SessionActionKind;
        ASSERT_NO_FATAL_FAILURE(Connect());
        ASSERT_NO_FATAL_FAILURE(UntilActive());
        ASSERT_NO_FATAL_FAILURE(Steps(60));
        ASSERT_EQ(host->Avatars().size(), 2u);
        auto item = host->Avatars()[1].position + Luminumbra::Vec3(1.0f, 0.0f, 0.5f);
        item.y = host->Session()->GetWorldSystem()->GetTerrainHeightAt(item.x, item.z);
        const auto from = item - host->Session()->GetMetadata().spawnPoint;
        ASSERT_EQ(host->SubmitCommand("test.drop " + std::to_string(from.x) + " " +
                                          std::to_string(from.z),
                                      Commands::Permission::Modify)
                      .status,
                  Commands::Status::Queued);
        ASSERT_NO_FATAL_FAILURE(Steps(4));
        ASSERT_TRUE(guest->Do(Kind::PickUp, item));
        const auto player = guest->player();
        ASSERT_NO_FATAL_FAILURE(Steps(200, [&] {
            const auto* hands = host->SessionActionState(player);
            return hands && hands->items.front().has_value();
        }));
        ASSERT_NE(host->SessionActionState(player), nullptr);
        ASSERT_TRUE(host->SessionActionState(player)->items.front());
    }
    void Connect() {
        if (!guest) {
            guest = std::make_unique<SessionGuest>(Config(), root.path());
            guest->on_hash = [this](std::uint64_t tick, std::uint64_t hash) {
                guest_trace[tick] = hash;
            };
            ASSERT_TRUE(guest->Prepare()) << guest->error();
        }
        link = std::make_shared<Support::LinkState>();
        ASSERT_TRUE(guest->Connect(std::make_shared<Support::LinkEnd>(link, 1))) << guest->error();
        ASSERT_TRUE(host->AddPlayer(std::make_shared<Support::LinkEnd>(link, 0)));
    }
    void Steps(int count, const std::function<bool()>& done = {}) {
        for (int i = 0; i < count && !(done && done()); ++i) {
            const auto before = host->TickCount();
            const auto report = host->RunFixedTicks(1);
            ASSERT_FALSE(report.region_fault) << report.region_fault_message;
            ASSERT_LE(host->TickCount(), before + 1);
            if (link)
                link->Advance();
            if (guest) {
                guest->Poll();
                if (guest->phase() == SessionJoinPhase::Active)
                    (void)guest->Move(1.0f, 0.5f);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    }
    const luminumbra::body::BodyState& HostBody(std::uint64_t player) const {
        const auto* entry = host->Session()->BodyRoster().Find(SessionBodyKey(player));
        if (!entry)
            throw std::runtime_error("The player has no body");
        return entry->ledger.state();
    }
    std::size_t SavedWorlds() const {
        std::size_t count = 0;
        for (const auto& file : std::filesystem::recursive_directory_iterator(root.path()))
            count += file.path().filename() == "world_info.json" ? 1u : 0u;
        return count;
    }
    std::filesystem::path MetadataFile() const {
        for (const auto& file : std::filesystem::recursive_directory_iterator(root.path()))
            if (file.path().filename() == "world_info.json")
                return file.path();
        throw std::runtime_error("No world was saved");
    }
    nlohmann::json SavedMetadata() const {
        std::ifstream in(MetadataFile());
        return nlohmann::json::parse(in);
    }
    // The save lists the digest of each of its files, so that must change as well.
    void WriteMetadata(const nlohmann::json& metadata) const {
        const auto file = MetadataFile();
        ASSERT_TRUE(Luminumbra::Test::WriteIndexedSingleton(
            file.parent_path(), file.filename().string(), metadata.dump()));
    }
    // Simulate a crash after replacing the metadata but before publishing the new index.
    void InterruptSave() const {
        namespace P = Luminumbra::Persistence;
        const auto file = MetadataFile();
        const auto directory = file.parent_path();
        P::SnapshotIndex index;
        ASSERT_TRUE(P::read_snapshot_index(directory, index, nullptr));
        P::SaveTransaction transaction(
            directory, index.tick, index.anchors, &P::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(nullptr));
        ASSERT_TRUE(transaction.protect({"world_info.json"}, nullptr));
        ASSERT_TRUE(P::WorldSaveService::write_member_bytes(directory, "world_info.json", "{}"));
        P::set_snapshot_step_hook_for_testing([](const char* step, const std::filesystem::path&) {
            if (std::string_view(step) == "before-rollback")
                throw std::runtime_error("interrupted save");
        });
        transaction.abort(nullptr);
        P::set_snapshot_step_hook_for_testing(nullptr);
        ASSERT_TRUE(P::journal_pending(directory));
        std::ifstream input(file);
        ASSERT_EQ(nlohmann::json::parse(input), nlohmann::json::object());
    }
    void RestartWithInlineInventory(bool returning) {
        namespace world = Luminumbra::world;
        auto config = Config();
        config.avatar_count = 1;
        ASSERT_NO_FATAL_FAILURE(Host(config));
        ASSERT_NO_FATAL_FAILURE(CarryGroundItem());
        const auto player = guest->player();
        const auto carried = Support::Value(host->SessionActionState(player)->items.front());
        auto& game = *host->Session();
        config.world_id = game.GetMetadata().worldId;
        const auto id = game.SpawnGroundObject(7, host->Avatars().front().position, 0, 37);
        const auto waiting = game.TakeGroundObject(id);
        if (!waiting)
            FAIL() << "Expected a waiting item";
        SessionCredential key{};
        const SecretWiper wipe(key);
        std::string error;
        ASSERT_TRUE(Luminumbra::Server::OpenHostSecret(
            game.GetSaveRootPath() / "session_host.key", key, error))
            << error;
        ASSERT_FALSE(host->Shutdown().save_failed);
        host.reset();
        guest.reset();

        // Recreate an older host's single record with both kinds of visitor custody.
        auto metadata = SavedMetadata();
        world::SessionRecord record, inventory;
        ASSERT_EQ(world::DecodeSessionRecord(
                      metadata.at("session_players").get<std::string>(), key, record),
                  world::SessionRecordStatus::Ok);
        ASSERT_TRUE(world::DecodeSessionInventory(
            metadata.at(world::kSessionInventoryKey).get<std::string>(), inventory));
        ASSERT_EQ(inventory.roster, record.roster);
        ASSERT_TRUE(record.actions.empty());
        record.actions = std::move(inventory.actions);
        world::SessionBytes::PutItem(record.actions, *waiting);
        if (!returning)
            key.front() ^= 1;
        metadata["session_players"] = world::EncodeSessionRecord(record, key);
        metadata.erase(world::kSessionInventoryKey);
        ASSERT_NO_FATAL_FAILURE(WriteMetadata(metadata));
        ASSERT_NO_FATAL_FAILURE(InterruptSave());
        ASSERT_NO_FATAL_FAILURE(Host(config));
        auto& reopened = *host->Session();
        EXPECT_FALSE(Luminumbra::Persistence::journal_pending(reopened.GetWorldSaveDir()));
        ASSERT_EQ(reopened.WaitingDrops().size(), 1u);
        EXPECT_EQ(reopened.WaitingDrops().front(), *waiting);
        const auto& ground = reopened.GetGroundObjects();
        EXPECT_EQ(ground.find(id), nullptr);
        EXPECT_TRUE(reopened.BodyCustody().empty());
        if (returning) {
            ASSERT_NE(host->SessionActionState(player), nullptr);
            EXPECT_EQ(Support::Value(host->SessionActionState(player)->items.front()), carried);
            EXPECT_EQ(ground.find(carried.id), nullptr);
        } else {
            EXPECT_EQ(host->SessionActionState(player), nullptr);
            ASSERT_NE(ground.find(carried.id), nullptr);
            EXPECT_EQ(ground.find(carried.id)->state, carried.state);
        }

        // The first new save must move all remaining custody out of the inline record.
        ASSERT_TRUE(reopened.StartAutosave());
        world::WorldStateSaveReport report;
        ASSERT_EQ(reopened.CollectAutosave(report, true), true);
        metadata = SavedMetadata();
        if (!returning)
            key.front() ^= 1;
        ASSERT_EQ(world::DecodeSessionRecord(
                      metadata.at("session_players").get<std::string>(), key, record),
                  world::SessionRecordStatus::Ok);
        EXPECT_TRUE(record.actions.empty());
        ASSERT_TRUE(world::DecodeSessionInventory(
            metadata.at(world::kSessionInventoryKey).get<std::string>(), inventory));
        world::SessionActions saved;
        ASSERT_TRUE(saved.RestoreSaved(inventory.actions));
        ASSERT_TRUE(saved.ItemsFit(reopened));
        EXPECT_EQ(saved.WaitingDrops(), reopened.WaitingDrops());
        if (returning) {
            ASSERT_NE(saved.Find(player), nullptr);
            EXPECT_EQ(Support::Value(saved.Find(player)->items.front()), carried);
        } else {
            EXPECT_EQ(saved.Find(player), nullptr);
        }
        ASSERT_NO_FATAL_FAILURE(Steps(3));
        EXPECT_TRUE(reopened.WaitingDrops().empty());
        const auto drop = reopened.TakeGroundObject(id);
        if (!drop)
            FAIL() << "Expected the waiting drop after reopening";
        EXPECT_EQ(drop->payload, waiting->payload);
        if (!returning) {
            ASSERT_TRUE(reopened.TakeGroundObject(carried.id));
        }
        ASSERT_NO_FATAL_FAILURE(Steps(3));
        EXPECT_EQ(ground.find(id), nullptr);
        EXPECT_EQ(ground.find(carried.id), nullptr);
        if (returning) {
            ASSERT_NE(host->SessionActionState(player), nullptr);
            EXPECT_EQ(Support::Value(host->SessionActionState(player)->items.front()), carried);
        }
    }
    void UntilActive() {
        const auto active = [this] {
            return guest->phase() == SessionJoinPhase::Active;
        };
        ASSERT_NO_FATAL_FAILURE(Steps(6000, active));
        ASSERT_TRUE(active()) << guest->error() << " "
                              << DescribeSessionJoinRefusal(guest->refusal()) << " "
                              << host->SessionCheckpointReport().error;
    }
    void GuestPicksUpItem() {
        ASSERT_EQ(host->Avatars().size(), 2u);
        auto item = host->Avatars()[1].position + Luminumbra::Vec3(1.0f, 0.0f, 0.5f);
        item.y = host->Session()->GetWorldSystem()->GetTerrainHeightAt(item.x, item.z);
        const auto from = item - host->Session()->GetMetadata().spawnPoint;
        const auto drop = "test.drop " + std::to_string(from.x) + " " + std::to_string(from.z);
        ASSERT_EQ(host->SubmitCommand(drop, Commands::Permission::Modify).status,
                  Commands::Status::Queued);
        ASSERT_NO_FATAL_FAILURE(Steps(4));
        using Kind = Luminumbra::world::SessionActionKind;
        ASSERT_TRUE(guest->Do(Kind::PickUp, item));
        const auto player = guest->player();
        ASSERT_NO_FATAL_FAILURE(Steps(200, [&] {
            const auto* hands = host->SessionActionState(player);
            return hands && hands->items[0].has_value();
        }));
        const auto* hands = host->SessionActionState(player);
        ASSERT_NE(hands, nullptr);
        ASSERT_EQ(hands->last_kind, Kind::PickUp);
        ASSERT_TRUE(hands->items[0]);
    }
    void ExpectSameTraces(std::size_t least) {
        std::size_t compared = 0;
        for (const auto& [tick, hash] : guest_trace)
            if (const auto found = host_trace.find(tick); found != host_trace.end()) {
                EXPECT_EQ(hash, found->second) << "tick " << tick;
                ++compared;
            }
        EXPECT_GE(compared, least);
    }
};

TEST_F(SessionWorldRunnerTest, GameBootRequiresItemsAndEngineBootDoesNot) {
    namespace fs = std::filesystem;
    {
        ServerWorldRunner engine(Config());
        ASSERT_TRUE(engine.Boot()) << engine.GetBootError();
        EXPECT_EQ(engine.Session()->Items(), nullptr);
        EXPECT_FALSE(engine.Shutdown().save_failed);
    }
    const fs::path package = "data/common/game/systems.json";
    fs::create_directories((root.path() / package).parent_path());
    fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / package, root.path() / package);
    {
        ServerWorldRunner missing(Config());
        EXPECT_FALSE(missing.Boot());
        EXPECT_NE(missing.GetBootError().find("items.json"), std::string::npos);
    }
    const auto items = root.path() / luminumbra::game::ItemCatalogue::kRelativePath;
    fs::create_directories(items.parent_path());
    std::ofstream(items, std::ios::binary)
        << R"({"schema":"luminumbra.game.items.v1","items":[]})" << '\n';
    ServerWorldRunner unusable(Config());
    EXPECT_FALSE(unusable.Boot());
    EXPECT_NE(unusable.GetBootError().find("farming-seed"), std::string::npos);
}

// The pack of a player who comes and goes. It exists once, whatever happens to the link.
class SessionPackTest : public SessionWorldRunnerTest {
protected:
    // The first player after the host's own.
    static constexpr std::uint64_t kGuest = Luminumbra::world::kSessionCommandPlayer + 1;

    ServerWorldRunnerConfig PackConfig() const {
        namespace fs = std::filesystem;
        const fs::path items = "data/common/items";
        fs::create_directories(root.path() / items);
        fs::copy(fs::path(LUMINUMBRA_SOURCE_ROOT) / items,
                 root.path() / items,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        auto config = Config();
        config.avatar_count = 1;
        return config;
    }
    void Give(std::uint64_t player, std::uint32_t logs) const {
        ASSERT_NE(host->Session()->Packs(), nullptr);
        ASSERT_NE(host->Session()->Items(), nullptr);
        auto pack = host->Session()->Packs()->Of(SessionBodyKey(player).id);
        constexpr std::uint32_t kStack = 4; // of logs, in data/common/items/items.json
        for (std::size_t slot = 3; logs > 0; ++slot) {
            pack.slots.at(slot) = {"log", std::min(logs, kStack)};
            logs -= std::min(logs, kStack);
        }
        ASSERT_TRUE(host->Session()->Packs()->Set(SessionBodyKey(player).id, pack));
    }
    static std::uint32_t Logs(const Luminumbra::Containers::ItemStore& store) {
        std::uint32_t logs = 0;
        for (const auto& stack : store.slots)
            logs += stack.item_id == "log" ? stack.count : 0;
        return logs;
    }
    static std::uint32_t Carried(const GameSession& game, std::uint64_t player) {
        return Logs(game.Packs()->Of(SessionBodyKey(player).id));
    }
    // In the packs that somebody left behind.
    static std::uint32_t Left(const GameSession& game) {
        std::uint32_t logs = 0;
        const auto& all = *game.PlacedContainers();
        for (const auto& placed : all.All())
            if (const auto* state = all.StateOf(placed);
                state && state->definition_id == Luminumbra::world::WorldContainers::kLeftPack)
                logs += Logs(state->store);
        return logs;
    }
    void Enter() {
        ASSERT_NO_FATAL_FAILURE(Give(kGuest, 7)); // before it gets the world
        ASSERT_NO_FATAL_FAILURE(Connect());
        ASSERT_NO_FATAL_FAILURE(UntilActive());
        ASSERT_EQ(guest->player(), kGuest);
        ASSERT_EQ(Carried(*guest->world()->Session(), kGuest), 7u);
    }
};

TEST_F(SessionPackTest, SavedItemsSurviveRecoveryAndHostReplacement) {
    auto config = PackConfig();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Give(1, 7));
    auto& game = *host->Session();
    config.world_id = game.GetMetadata().worldId;
    const auto feet = host->Avatars().front().position;
    const auto stone = game.Items()->FindByName("stone")->type;
    const auto grip = game.SpawnGroundObject(stone, feet, 0, 11);
    ASSERT_TRUE(game.GiveGroundItem(SessionBodyKey(1), grip));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    ASSERT_NE(game.HeldItemOf(SessionBodyKey(1)), nullptr);
    const auto ground = game.SpawnGroundObject(stone, feet, 0, 22);
    ASSERT_NE(ground, 0u);
    const auto flight = game.SpawnGroundObject(stone, feet, 0, 33);
    const auto item = game.TakeGroundObject(flight);
    if (!item)
        FAIL() << "Expected a ground item";
    ASSERT_TRUE(game.Thrown()->Launch(1, *item, {0, 4000, 1000}));

    const auto stop_without_saving = [&] {
        host->Session()->SetSessionRecord([] { return std::string{}; });
        ASSERT_TRUE(host->Shutdown().save_failed);
        host.reset();
    };
    const auto check = [&](std::uint32_t logs, bool returning) {
        const auto& restored = *host->Session();
        const auto& objects = restored.GetGroundObjects();
        ASSERT_NE(objects.find(ground), nullptr);
        EXPECT_EQ(objects.find(ground)->payload, 22u);
        EXPECT_EQ(objects.find(flight), nullptr);
        ASSERT_EQ(restored.Thrown()->items().size(), 1u);
        EXPECT_EQ(restored.Thrown()->items().front().item.id, flight);
        EXPECT_EQ(restored.Thrown()->items().front().item.payload, 33u);
        EXPECT_TRUE(restored.WaitingDrops().empty());
        const auto* held = restored.HeldItemOf(SessionBodyKey(1));
        if (returning) {
            ASSERT_NE(held, nullptr);
            EXPECT_EQ(held->id, grip);
            EXPECT_EQ(held->payload, 11u);
            EXPECT_EQ(objects.find(grip), nullptr);
            EXPECT_EQ(Carried(restored, 1), logs);
            EXPECT_EQ(Left(restored), 0u);
        } else {
            EXPECT_EQ(held, nullptr);
            ASSERT_NE(objects.find(grip), nullptr);
            EXPECT_EQ(objects.find(grip)->payload, 11u);
            EXPECT_EQ(Carried(restored, 1), 0u);
            EXPECT_EQ(Left(restored), logs);
        }
    };
    ASSERT_TRUE(game.SaveWorldState());
    ASSERT_NO_FATAL_FAILURE(stop_without_saving());
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(check(7, true));

    // Only the autosave has eight logs. Leave it as the recovery baseline.
    ASSERT_NO_FATAL_FAILURE(Give(1, 8));
    ASSERT_TRUE(host->Session()->StartAutosave());
    Luminumbra::world::WorldStateSaveReport report;
    ASSERT_EQ(host->Session()->CollectAutosave(report, true), true);
    ASSERT_NO_FATAL_FAILURE(Give(1, 9));
    ASSERT_NO_FATAL_FAILURE(stop_without_saving());
    ASSERT_NO_FATAL_FAILURE(InterruptSave());
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(check(8, true));

    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    config.avatar_count = 0;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(check(8, false));
    ASSERT_FALSE(host->Shutdown().save_failed);
}

#ifdef LUMINUMBRA_ENABLE_GNS
// Each invocation has its own working directory. The driver owns the case deadline and
// relays the datagrams. Files coordinate process lifetime only, never simulation progress.
class GnsProcessTest : public SessionPackTest {
protected:
    using Json = nlohmann::json;
    using Clock = std::chrono::steady_clock;
    using Socket = std::shared_ptr<GnsTransport>;

    Json plan;
    std::vector<std::uint16_t> ports;
    std::vector<Socket> listeners;

    void SetUp() override {
        std::ifstream file("peer.json");
        ASSERT_TRUE(file);
        file >> plan;
        ports = plan.at("ports").get<std::vector<std::uint16_t>>();
        ASSERT_FALSE(ports.empty());
        ASSERT_LE(ports.size(), SessionJoinLimits{}.connections);
        ASSERT_TRUE(GnsLink::Init());
    }

    void TearDown() override {
        guest.reset();
        host.reset();
        listeners.clear();
        GnsLink::Shutdown();
    }

    static void Publish(const Json& data, const char* path = "result.json") {
        std::ofstream out("publishing.tmp");
        out << data << '\n';
        out.close();
        ASSERT_TRUE(out);
        std::filesystem::rename("publishing.tmp", path);
    }

    static constexpr auto kPollSleep = std::chrono::milliseconds(2);
    // How long a joining player waits for a host that says nothing. It is as long as in
    // modes/NetSession.cpp: a host is silent while it encodes a checkpoint.
    static constexpr auto kHostSilence = std::chrono::seconds(30);

    static void Poll() {
        GnsLink::RunCallbacks();
        std::this_thread::sleep_for(kPollSleep);
    }

    // The client counts its stall limit in Poll calls, and every Poll here takes kPollSleep.
    static SessionJoinClientConfig JoinConfig() {
        SessionJoinClientConfig config;
        config.stall_polls = static_cast<std::uint64_t>(kHostSilence / kPollSleep);
        return config;
    }

    // Both processes of a case run on one machine and read this clock.
    static std::int64_t Nanoseconds() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count();
    }

    // How far a body walked from where it first appeared.
    struct Walk {
        bool seen = false;
        double x = 0.0;
        double z = 0.0;
        double far_mm = 0.0;
        void Note(double now_x, double now_z) {
            if (!seen) {
                seen = true;
                x = now_x;
                z = now_z;
            }
            far_mm = std::max(far_mm, std::hypot(now_x - x, now_z - z));
        }
    };

    // When each peer saw the hash of a tick, for comparing recovery with the host's clock.
    std::map<std::uint64_t, std::int64_t> hash_ns;
    // A guest keeps the hashes it verified in each epoch, once that epoch was active.
    std::vector<Json> epoch_hashes;
    std::optional<std::uint64_t> recording_after;
    std::uint64_t stale_sent = 0;
    // Those among them that name an epoch other than the current one.
    std::uint64_t other_epoch_sent = 0;

    // Input that the host has to refuse: another epoch, or no newer than what it has.
    void SendStale(std::uint32_t epoch, std::uint32_t sequence) {
        auto* const link = Luminumbra::Server::SessionGuestTestPeer::Link(*guest);
        ASSERT_NE(link, nullptr);
        ASSERT_TRUE(link->SendFrame(EncodeSessionInput({epoch, sequence, {9}})));
        ++stale_sent;
        other_epoch_sent += epoch != guest->epoch();
    }

    void Listen() {
        for (const auto port : ports) {
            auto socket = std::make_shared<GnsTransport>();
            ASSERT_TRUE(socket->Listen(port, "127.0.0.1"));
            listeners.push_back(std::move(socket));
        }
        Publish(true, "listening");
    }

    Socket Open(std::size_t index) const {
        auto socket = listeners.empty() ? std::make_shared<GnsTransport>() : listeners.at(index);
        if (listeners.empty() && !socket->Connect("127.0.0.1", ports.at(index)))
            return {};
        const auto end = Clock::now() + std::chrono::seconds(30);
        while (!socket->IsPeerConnected() && Clock::now() < end)
            Poll();
        return socket->IsPeerConnected() ? socket : nullptr;
    }

    static Json Hashes(const Trace& trace) {
        auto result = Json::array();
        for (const auto& [tick, hash] : trace)
            result.push_back({tick, std::to_string(hash)});
        return result;
    }

    // The first successful guest carries the pack through every return. An aborted
    // transfer can consume an id, so in that case give it to the resident instead.
    std::uint64_t Owner() const {
        return plan.at("interrupt").get<bool>() ? 1 : kGuest;
    }

    void CheckPack(const GameSession& game) const {
        ASSERT_NE(game.Packs(), nullptr);
        ASSERT_EQ(Carried(game, Owner()), 7u);
        ASSERT_EQ(Left(game), 0u);
        ASSERT_EQ(game.Packs()->All().size(), 1u);
    }

    void Serve() {
        const auto guests = plan.at("guests").get<std::size_t>();
        SessionJoinLimits limits;
        const auto bots = plan.at("bots").get<std::uint32_t>();
        ASSERT_GE(bots, 1u);
        ASSERT_LE(bots, 4u);
        limits.players = guests + bots;
        auto config = PackConfig();
        config.avatar_count = static_cast<int>(bots);
        ASSERT_NO_FATAL_FAILURE(Host(std::move(config), limits.players, limits.reserve_ticks));
        ASSERT_NO_FATAL_FAILURE(Give(Owner(), 7));
        ASSERT_NO_FATAL_FAILURE(Steps(10));
        ASSERT_NO_FATAL_FAILURE(Listen());
        // Keep the fixture's trace and note when the host computed each hash.
        host->on_session_hash = [this, trace = std::move(host->on_session_hash)](
                                    std::uint64_t tick, std::uint64_t hash) {
            trace(tick, hash);
            hash_ns[tick] = Nanoseconds();
        };
        // Per body in the roster: how far it walked and the last command the host applied.
        // Per host avatar: how far it walked.
        struct Applied {
            Walk walk;
            std::uint32_t sequence = 0;
        };
        std::map<std::uint64_t, Applied> bodies;
        std::vector<Walk> bot_walks(bots);
        std::size_t peak_bytes = 0;
        std::size_t peak_ticks = 0;
        std::size_t peak_connections = 0;
        std::size_t peak_joining = 0;
        std::size_t peak_players = 0;
        bool published = false;
        bool full = false;
        bool malformed = false;
        while (host->TickCount() < 12000) {
            const auto start = Clock::now();
            GnsLink::RunCallbacks();
            for (auto& socket : listeners) {
                if (socket && socket->IsPeerConnected()) {
                    ASSERT_TRUE(host->AddPlayer(socket));
                    socket.reset();
                }
            }
            const float direction = (host->TickCount() / 30) % 2 == 0 ? 0.25f : -0.25f;
            for (std::uint32_t bot = 0; bot < bots; ++bot)
                host->SetAvatarMove(bot, 0.0f, direction);
            const auto step = host->RunFixedTicks(1);
            ASSERT_FALSE(step.region_fault) << step.region_fault_message;
            for (const auto& entry : host->Session()->BodyRoster().entries()) {
                const auto& body = entry.ledger.state();
                auto& applied = bodies[body.key.id];
                applied.walk.Note(static_cast<double>(body.position_mm[0]),
                                  static_cast<double>(body.position_mm[2]));
                applied.sequence = body.ledger.last_command_sequence;
            }
            for (std::size_t bot = 0; bot < bots && bot < host->Avatars().size(); ++bot)
                bot_walks[bot].Note(host->Avatars()[bot].position.x * 1000.0,
                                    host->Avatars()[bot].position.z * 1000.0);
            const auto state = host->SessionStatus();
            ASSERT_LE(state.history_bytes, limits.history_bytes);
            ASSERT_LE(state.history_ticks, limits.history_ticks);
            ASSERT_LE(state.connections, limits.connections);
            ASSERT_LE(state.joining, limits.joining);
            ASSERT_LE(state.in_world, guests);
            peak_bytes = std::max(peak_bytes, state.history_bytes);
            peak_ticks = std::max(peak_ticks, state.history_ticks);
            peak_connections = std::max(peak_connections, state.connections);
            peak_joining = std::max(peak_joining, state.joining);
            peak_players = std::max(peak_players, state.in_world);
            full = full || state.last_refusal == SessionJoinRefusal::Full;
            malformed = malformed || state.last_refusal == SessionJoinRefusal::Protocol;
            if (!published && std::filesystem::exists("snapshot")) {
                ASSERT_EQ(state.in_world, guests);
                ASSERT_EQ(state.suspended, 0u);
                ASSERT_EQ(state.joining, 0u);
                ASSERT_FALSE(state.accepting_new);
                ASSERT_NO_FATAL_FAILURE(CheckPack(*host->Session()));
                const auto checkpoint = host->SessionCheckpointReport();
                ASSERT_TRUE(checkpoint.error.empty()) << checkpoint.error;
                ASSERT_GT(checkpoint.transfer_bytes, 0u);
                ASSERT_LE(checkpoint.transfer_bytes, limits.checkpoint_bytes);
                auto players = Json::array();
                for (const auto& [id, applied] : bodies)
                    players.push_back({{"id", id},
                                       {"sequence", applied.sequence},
                                       {"travel_mm", applied.walk.far_mm}});
                auto walks = Json::array();
                for (const auto& walk : bot_walks)
                    walks.push_back(walk.far_mm);
                auto times = Json::array();
                for (const auto& [tick, ns] : hash_ns)
                    times.push_back({tick, ns});
                Publish({{"hashes", Hashes(host_trace)},
                         {"hash_ns", times},
                         {"players", players},
                         {"bot_travel_mm", walks},
                         {"history_bytes", peak_bytes},
                         {"history_limit", limits.history_bytes},
                         {"history_ticks", peak_ticks},
                         {"connections", peak_connections},
                         {"joining", peak_joining},
                         {"ignored_inputs", state.ignored_inputs},
                         {"other_epoch_inputs", state.other_epoch_inputs},
                         {"guests", peak_players},
                         {"bots", host->SessionPopulation().bots},
                         {"transfer_bytes", checkpoint.transfer_bytes},
                         {"full", full},
                         {"malformed", malformed},
                         {"items", Carried(*host->Session(), Owner())}});
                published = true;
            }
            if (published && state.in_world == 0) {
                ASSERT_EQ(host->Avatars().size(), bots);
                const auto& game = *host->Session();
                // A resident keeps its pack. A guest who left puts it down, and nobody can
                // reach seven items that are still assigned to somebody who is gone.
                const bool resident = plan.at("interrupt").get<bool>();
                const auto carried = Carried(game, Owner());
                const auto left = Left(game);
                ASSERT_EQ(carried, resident ? 7u : 0u);
                ASSERT_EQ(left, resident ? 0u : 7u);
                Publish({{"carried", carried}, {"left", left}}, "departure.json");
                return;
            }
            const auto ended = Clock::now();
            const auto due = start + std::chrono::nanoseconds(1'000'000'000 / 30);
            std::this_thread::sleep_until(due);
            std::this_thread::sleep_for(
                SessionJoinPause(state.joining, ended - due, ended - start));
        }
        FAIL() << "Host exhausted its tick budget";
    }

    void Malformed() {
        auto socket = Open(0);
        ASSERT_TRUE(socket);
        ASSERT_TRUE(socket->SendFrame({static_cast<std::uint8_t>(SessionJoinTag::Hello)}));
        SessionFrame answer;
        while (!socket->TryReceiveFrame(answer)) {
            ASSERT_TRUE(socket->IsPeerConnected());
            Poll();
        }
        SessionJoinRefusal reason{};
        ASSERT_TRUE(DecodeSessionJoinRefuse(answer, reason));
        ASSERT_EQ(reason, SessionJoinRefusal::Protocol);
        Publish({{"refusal", "protocol"}});
    }

    void Visit(const std::string& role) {
        guest = std::make_unique<SessionGuest>(PackConfig(), root.path());
        ASSERT_TRUE(guest->Prepare()) << guest->error();
        guest->on_hash = [this](std::uint64_t tick, std::uint64_t hash) {
            guest_trace[tick] = hash;
            hash_ns[tick] = Nanoseconds();
            if (recording_after && tick > *recording_after)
                epoch_hashes.back().push_back(
                    Json::array({tick, std::to_string(hash), hash_ns[tick]}));
        };
        std::uint64_t player = 0;
        std::vector<std::uint32_t> epochs;
        const auto pause_ms = plan.at("pause_ms").get<int>();
        std::uint64_t caught_up = 0;
        std::uint64_t peak_step = 0;
        for (std::size_t index = 0; index < ports.size(); ++index) {
            auto socket = Open(index);
            ASSERT_TRUE(socket);
            ASSERT_TRUE(guest->Connect(socket, JoinConfig())) << guest->error();
            while (guest->phase() != SessionJoinPhase::Active) {
                Poll();
                guest->Poll();
                if (role == "interrupt" && guest->staged_bytes() > 0) {
                    ASSERT_LT(guest->staged_bytes(), guest->transfer_bytes());
                    const auto partial = guest->staged_bytes();
                    const auto total = guest->transfer_bytes();
                    socket->Close();
                    while (guest->phase() != SessionJoinPhase::Failed) {
                        Poll();
                        guest->Poll();
                    }
                    ASSERT_EQ(guest->refusal(), SessionJoinRefusal::Closed);
                    ASSERT_EQ(guest->staged_bytes(), 0u);
                    ASSERT_EQ(guest->restores(), 0u);
                    ASSERT_EQ(guest->world(), nullptr);
                    Publish({{"partial", partial}, {"total", total}, {"discarded", true}});
                    return;
                }
                if (guest->phase() == SessionJoinPhase::Failed) {
                    ASSERT_EQ(role, "overflow")
                        << guest->error() << DescribeSessionJoinRefusal(guest->refusal());
                    ASSERT_EQ(guest->refusal(), SessionJoinRefusal::Full);
                    Publish({{"refusal", "full"}});
                    return;
                }
            }
            ASSERT_EQ(role, "guest");
            if (!player)
                player = guest->player();
            ASSERT_EQ(guest->player(), player);
            ASSERT_EQ(guest->epoch(), index + 1);
            epochs.push_back(guest->epoch());
            ASSERT_NO_FATAL_FAILURE(CheckPack(*guest->world()->Session()));
            if (index + 1 == ports.size()) {
                Publish(true, "active");
                while (!std::filesystem::exists("sample")) {
                    Poll();
                    guest->Poll();
                    ASSERT_EQ(guest->phase(), SessionJoinPhase::Active);
                }
            }
            const auto active = guest->completed_tick();
            epoch_hashes.push_back(Json::array());
            recording_after = active;
            // Input of the epoch before can never apply again, whatever it asks for.
            if (index > 0) {
                ASSERT_NO_FATAL_FAILURE(SendStale(guest->epoch() - 1, 5000));
            }
            if (pause_ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
            bool stale_sequence = false;
            // The epoch ends when its ticks are done and it has every cadence hash of them.
            while (guest->completed_tick() < active + 40 || epoch_hashes.back().size() < 4) {
                const auto before = guest->completed_tick();
                Poll();
                guest->Poll();
                ASSERT_GE(guest->completed_tick(), before);
                peak_step = std::max(peak_step, guest->completed_tick() - before);
                ASSERT_LE(peak_step, SessionJoinClientConfig{}.ticks_per_poll);
                ASSERT_TRUE(guest->Move(0.25f, 0.0f));
                ASSERT_EQ(guest->phase(), SessionJoinPhase::Active);
                // Once the host applied commands, it has seen input one, and takes it no more.
                if (!stale_sequence && guest->body() &&
                    guest->body()->ledger.state().ledger.last_command_sequence >= 2) {
                    ASSERT_NO_FATAL_FAILURE(SendStale(guest->epoch(), 1));
                    stale_sequence = true;
                }
            }
            recording_after.reset();
            ASSERT_TRUE(stale_sequence) << "the host never applied a command of this guest";
            caught_up = guest->completed_tick() - active;
            if (index + 1 < ports.size()) {
                socket->Close();
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        }
        ASSERT_NO_FATAL_FAILURE(CheckPack(*guest->world()->Session()));
        Publish({{"hashes", Hashes(guest_trace)},
                 {"hash_epochs", epoch_hashes},
                 {"body_id", SessionBodyKey(player).id},
                 {"stale_sent", stale_sent},
                 {"other_epoch_sent", other_epoch_sent},
                 {"stall_ms",
                  std::chrono::duration_cast<std::chrono::milliseconds>(JoinConfig().stall_polls *
                                                                        kPollSleep)
                      .count()},
                 {"player", player},
                 {"epochs", epochs},
                 {"restores", guest->restores()},
                 {"pause_ms", pause_ms},
                 {"active_ticks", caught_up},
                 {"peak_ticks_per_poll", peak_step},
                 {"items", Carried(*guest->world()->Session(), Owner())}});
        const bool loss = plan.at("server_loss").get<bool>();
        while (!std::filesystem::exists("finish")) {
            Poll();
            guest->Poll();
            if (loss && guest->phase() == SessionJoinPhase::Failed) {
                ASSERT_TRUE(guest->refusal() == SessionJoinRefusal::Closed ||
                            guest->refusal() == SessionJoinRefusal::Timeout);
                Publish({{"reason", DescribeSessionJoinRefusal(guest->refusal())}}, "lost.json");
                return;
            }
            ASSERT_EQ(guest->phase(), SessionJoinPhase::Active);
        }
        ASSERT_FALSE(loss);
        guest->Leave();
        while (guest->phase() != SessionJoinPhase::Failed) {
            Poll();
            guest->Poll();
        }
        ASSERT_EQ(guest->refusal(), SessionJoinRefusal::Closed);
    }

    void Lockstep(bool serving) {
        // Two avatars that the agreed inputs move. Their state is part of the entity hash.
        auto config = PackConfig();
        config.avatar_count = 2;
        host = std::make_unique<ServerWorldRunner>(
            std::move(config),
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = true});
        ASSERT_TRUE(host->Boot()) << host->GetBootError();
        ASSERT_EQ(host->Avatars().size(), 2u);
        ASSERT_NO_FATAL_FAILURE(Give(1, 7));
        if (serving) {
            ASSERT_NO_FATAL_FAILURE(Listen());
        }
        auto socket = Open(0);
        ASSERT_TRUE(socket);
        LockstepConfig cfg;
        cfg.local_client_id = serving ? 0 : 1;
        cfg.peer_client_id = 1 - cfg.local_client_id;
        cfg.seed = host->Session()->GetMetadata().resolvedSeed;
        cfg.system_config_identity = host->Session()->SystemConfigIdentity();
        cfg.preset_content_hash = host->Session()->PresetContentHash();
        cfg.protocol.rock_kit = host->Session()->RockKitDigest();
        cfg.protocol.packages = host->Session()->PackageIdentities();
        cfg.reconnect = ports.size() > 1;
        // Peer 1 of a divergence case applies the other avatar's input the wrong way from this
        // tick on, as a peer would whose simulation had drifted.
        constexpr std::uint64_t kDriftTick = 45;
        struct Peer {
            ServerWorldRunner& world;
            std::uint8_t id;
            bool drift;
            // Where the avatars started, and how far each went.
            std::array<Walk, 2> walks{};
            std::vector<Json> checkpoints;
        };
        Peer peer{*host,
                  static_cast<std::uint8_t>(cfg.local_client_id),
                  plan.at("diverge").get<bool>() && cfg.local_client_id == 1};
        LockstepHooks hooks;
        hooks.user = &peer;
        // Every avatar walks to the left, stands still or walks to the right, in stretches of
        // 26, 31 and 5 ticks, in a different order for each player. The stretches do not divide
        // the hash interval, so the avatars are never at the same place at two checkpoints.
        hooks.collect_local_input = [](std::uint64_t tick, void* opaque) {
            const auto id = static_cast<Peer*>(opaque)->id;
            return SessionFrame{id, WalkCode(tick, id)};
        };
        hooks.apply_and_step = [](std::uint64_t tick, const SessionFrame& merged, void* opaque) {
            auto& self = *static_cast<Peer*>(opaque);
            if (merged != SessionFrame{0, WalkCode(tick, 0), 1, WalkCode(tick, 1)})
                return false;
            const auto direction = [](std::uint8_t byte) {
                return static_cast<float>(byte) - 1.0f;
            };
            float first = direction(merged[1]);
            if (self.drift && tick >= kDriftTick)
                first = first > 0.0f ? -1.0f : 1.0f;
            self.world.SetAvatarMove(0, first * 0.25f, 0.0f);
            self.world.SetAvatarMove(1, direction(merged[3]) * 0.25f, 0.0f);
            // Region preparation can defer a tick. Retry without collecting fresh inputs.
            for (int retry = 0; retry < 60; ++retry) {
                const auto step = self.world.RunFixedTicks(1);
                if (step.region_fault)
                    return false;
                if (step.ticks_executed == 1) {
                    const auto& avatars = self.world.Avatars();
                    for (std::size_t i = 0; i < self.walks.size() && i < avatars.size(); ++i)
                        self.walks[i].Note(avatars[i].position.x * 1000.0,
                                           avatars[i].position.z * 1000.0);
                    return self.world.TickCount() == tick;
                }
            }
            return false;
        };
        // The same hashes that the shipped lockstep mode exchanges, with every section.
        hooks.capture_hashes = [](std::uint64_t tick, HashMsg& hash, void* opaque) {
            auto& self = *static_cast<Peer*>(opaque);
            self.world.CaptureLockstepHashes(tick, hash);
            self.checkpoints.push_back(
                Json::array({tick, hash.entities, hash.terrain, hash.water, hash.world_hash}));
        };
        LockstepSession session(cfg, socket.get(), hooks);
        session.SetDumpPath("desync.lrec1");
        while (!session.Handshake()) {
            const auto status = session.Status();
            ASSERT_TRUE(status.handshake_error.empty()) << status.handshake_error;
            Poll();
        }
        constexpr std::uint64_t ticks = 120;
        std::size_t index = 0;
        std::size_t peak = 0;
        while (true) {
            Poll();
            if (!serving && index + 1 < ports.size() &&
                session.AgreedTick() >= ticks * (index + 1) / ports.size()) {
                ASSERT_TRUE(session.Status().resumable);
                socket->Close();
            }
            const auto result = session.PumpTick(ticks);
            if (plan.at("diverge").get<bool>() && result.outcome == TickOutcome::Desync) {
                // Both peers have to see where they parted, and neither may go on.
                const auto status = session.Status();
                ASSERT_TRUE(status.desynced);
                Publish({{"desync", true},
                         {"section", status.desync_section},
                         {"tick", status.desync_tick},
                         {"agreed", session.AgreedTick()}});
                while (!std::filesystem::exists("finish"))
                    Poll();
                return;
            }
            ASSERT_NE(result.outcome, TickOutcome::Desync);
            ASSERT_NE(result.outcome, TickOutcome::PeerDisconnected);
            const auto usage = session.AdmissionStatus();
            ASSERT_LE(usage.retained_bytes, usage.byte_limit);
            ASSERT_LE(usage.peer_inputs + usage.peer_hashes, usage.message_limit);
            ASSERT_LE(usage.replay_bytes, usage.replay_byte_limit);
            peak = std::max(peak, usage.retained_bytes);
            if (result.outcome == TickOutcome::Suspended && !session.Status().reconnecting) {
                ASSERT_LT(++index, ports.size());
                socket = Open(index);
                ASSERT_TRUE(socket);
                ASSERT_TRUE(session.Reconnect(socket.get()));
            }
            if (result.outcome == TickOutcome::Finished && usage.confirmed_hash_tick == ticks)
                break;
        }
        ASSERT_FALSE(plan.at("diverge").get<bool>()) << "the drifted peers never noticed";
        ASSERT_EQ(session.Status().epoch, ports.size());
        ASSERT_EQ(session.AgreedTick(), ticks);
        ASSERT_EQ(Carried(*host->Session(), 1), 7u);
        ASSERT_EQ(Left(*host->Session()), 0u);
        auto travel = Json::array();
        for (const auto& walk : peer.walks)
            travel.push_back(walk.far_mm);
        Publish({{"checkpoints", peer.checkpoints},
                 {"travel_mm", travel},
                 {"ticks", session.AgreedTick()},
                 {"confirmed", session.AdmissionStatus().confirmed_hash_tick},
                 {"epochs", session.Status().epoch},
                 {"world_hash", host->ComputeWorldHash()},
                 {"retained_bytes", peak},
                 {"retained_limit", session.AdmissionStatus().byte_limit},
                 {"items", Carried(*host->Session(), 1)}});
        // The other side still needs our last hash, possibly after a retransmission.
        while (!std::filesystem::exists("finish"))
            Poll();
    }
};

TEST_F(GnsProcessTest, DISABLED_Peer) {
    const auto role = plan.at("role").get<std::string>();
    if (plan.at("model") == "lockstep") {
        ASSERT_TRUE(role == "host" || role == "guest");
        Lockstep(role == "host");
    } else {
        ASSERT_EQ(plan.at("model"), "session");
        if (role == "host")
            Serve();
        else if (role == "malformed")
            Malformed();
        else
            Visit(role);
    }
}
#endif

TEST_F(SessionPackTest, APlayerWhoReturnsHasThePackAlsoAfterASaveMeanwhile) {
    auto config = PackConfig();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Enter());
    link->open[1] = false;
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    ASSERT_EQ(host->SessionStatus().suspended, 1u);
    EXPECT_EQ(Carried(*host->Session(), kGuest), 7u);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    EXPECT_EQ(guest->player(), kGuest);
    EXPECT_EQ(Carried(*guest->world()->Session(), kGuest), 7u);
    EXPECT_EQ(Left(*host->Session()), 0u);

    // Away again, and the host saves, closes and opens the world.
    link->open[1] = false;
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    ASSERT_EQ(host->SessionStatus().suspended, 1u);
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    link->open[0] = false;
    guest->Poll();
    guest->Poll();
    host_trace.clear();
    guest_trace.clear();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_EQ(Carried(*host->Session(), kGuest), 7u);
    EXPECT_EQ(Left(*host->Session()), 0u);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    EXPECT_EQ(guest->player(), kGuest);
    EXPECT_EQ(Carried(*guest->world()->Session(), kGuest), 7u);
    EXPECT_EQ(host->Session()->Packs()->All().size(), 1u);
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ExpectSameTraces(4);
}

TEST_F(SessionPackTest, ThePackIsPutDownOnceWhenThePlaceExpires) {
    ASSERT_NO_FATAL_FAILURE(Host(PackConfig(), 4, 60));
    ASSERT_NO_FATAL_FAILURE(Enter());
    link->open[1] = false;
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    ASSERT_EQ(host->SessionStatus().suspended, 1u);
    EXPECT_EQ(Carried(*host->Session(), kGuest), 7u);
    EXPECT_EQ(Left(*host->Session()), 0u);
    ASSERT_NO_FATAL_FAILURE(Steps(100));
    EXPECT_EQ(host->Avatars().size(), 1u);
    EXPECT_EQ(Carried(*host->Session(), kGuest), 0u);
    EXPECT_EQ(Left(*host->Session()), 7u);

    // Whoever comes now is somebody else and finds it where it stands.
    guest.reset();
    guest_trace.clear();
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    EXPECT_NE(guest->player(), kGuest);
    EXPECT_EQ(Carried(*guest->world()->Session(), guest->player()), 0u);
    EXPECT_EQ(Left(*guest->world()->Session()), 7u);
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ExpectSameTraces(4);
}

// A dead player keeps its wounds and unsettled gear through a real restart on disk, even when
// the process ends before its gear is on the ground.
TEST_F(SessionPackTest, TheDeadSurviveARestartOfTheHost) {
    using Luminumbra::world::DeathGear;
    constexpr std::uint64_t kOwn = 1;
    auto config = PackConfig();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Give(kOwn, 7));
    const auto health = [&]() -> const Luminumbra::world::BodyHealth& {
        return host->Session()->Health()->Find(SessionBodyKey(kOwn).id)->health;
    };
    auto weak = health();
    weak.health = 1;
    ASSERT_TRUE(host->Session()->Health()->Set(SessionBodyKey(kOwn).id, weak));
    const auto at = HostBody(kOwn).position_mm;
    luminumbra::game::CreatureStrike strike;
    strike.creature = 900;
    strike.target = SessionBodyKey(kOwn);
    strike.from_mm = {at[0], at[1] + 800, at[2] + 1200};
    strike.at_mm = {at[0], at[1] + 1000, at[2] + 200};
    strike.mass_g = 2000;
    strike.closing_mm_s = 5000;
    ASSERT_TRUE(host->Session()->StrikeAvatar(strike));
    ASSERT_NO_FATAL_FAILURE(Steps(1));
    ASSERT_TRUE(health().down());
    ASSERT_NE(health().gear, DeathGear::Settled);
    ASSERT_EQ(Carried(*host->Session(), kOwn), 7u);
    const auto died = health();

    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    host_trace.clear();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    EXPECT_EQ(health(), died);
    EXPECT_EQ(Carried(*host->Session(), kOwn), 7u);
    EXPECT_EQ(Left(*host->Session()), 0u);
    ASSERT_NO_FATAL_FAILURE(Steps(30, [&] { return health().gear == DeathGear::Settled; }));
    EXPECT_EQ(health().gear, DeathGear::Settled);
    EXPECT_EQ(Carried(*host->Session(), kOwn), 0u);
    EXPECT_EQ(Left(*host->Session()), 7u) << "once, and all of it";
    ASSERT_NO_FATAL_FAILURE(Steps(300, [&] { return !health().down(); }));
    EXPECT_FALSE(health().down());
    EXPECT_EQ(health().health, 1'000'000u);
    EXPECT_EQ(Left(*host->Session()), 7u);
}

// See also SessionJoinTest.OneCredentialUsedTwiceAtOnceGivesOneAvatar.
TEST_F(SessionPackTest, TwoJoinsWithOneCredentialGiveOnePack) {
    ASSERT_NO_FATAL_FAILURE(Host(PackConfig()));
    ASSERT_NO_FATAL_FAILURE(Enter());
    // The host still believes in the first link, and the second join stops on its way.
    const auto first = link;
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    const auto second = link;
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_EQ(guest->player(), kGuest);
    EXPECT_EQ(host->Avatars().size(), 2u);
    EXPECT_EQ(host->SessionStatus().in_world, 1u);
    for (const auto* game : {host->Session(), guest->world()->Session()}) {
        EXPECT_EQ(game->Packs()->All().size(), 1u);
        EXPECT_EQ(Carried(*game, kGuest), 7u);
        EXPECT_EQ(Left(*game), 0u);
    }
    ExpectSameTraces(4);
}

TEST_F(SessionPackTest, ThePackOfAPlayerAloneOutlivesSavingAndClosing) {
    auto config = PackConfig();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Give(1, 9));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_EQ(Carried(*host->Session(), 1), 9u);
    EXPECT_EQ(Left(*host->Session()), 0u);
}

// Someone who visits sees the host's fires, also what happens to them later. The equal
// traces cover the warmth, wetness and food of every player as well.
TEST_F(SessionWorldRunnerTest, AGuestSeesTheHostsFiresAndTheirState) {
    using Luminumbra::Components::FuelBedState;
    using Luminumbra::world::Hearths;
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config), 2));
    const auto spawn = host->Session()->GetMetadata().spawnPoint;
    std::string error;
    ASSERT_TRUE(host->Session()->PlaceLitHearth({spawn.x + 1.0f, spawn.y, spawn.z}, 0, 6, error))
        << error;
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    const auto expect_same = [&](FuelBedState state) {
        const auto theirs = host->Session()->PlacedHearths();
        const auto seen = guest->world()->Session()->PlacedHearths();
        ASSERT_EQ(theirs.size(), 1u);
        ASSERT_EQ(seen.size(), 1u);
        EXPECT_EQ(seen[0].id, theirs[0].id);
        EXPECT_EQ(seen[0].position_mm, theirs[0].position_mm);
        EXPECT_EQ(Hearths::Rules().StateOf(theirs[0].bed), state);
        EXPECT_EQ(Hearths::Rules().StateOf(seen[0].bed), state);
    };
    ASSERT_NO_FATAL_FAILURE(expect_same(FuelBedState::Burning));
    ASSERT_EQ(host->SubmitCommand("hearth.put_out 1", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ASSERT_NO_FATAL_FAILURE(expect_same(FuelBedState::Embers));
    ExpectSameTraces(4);
}

TEST_F(SessionWorldRunnerTest, AGuestFollowsAStreamedWorldThatIsEditedAndReturns) {
    auto config = Config();
    config.avatar_count = 1;
    // The host saves while others play. A save must not change its world.
    config.autosave_interval_ticks = 45;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config), 2));
    host->SetAvatarMove(0, 0.3f, -0.8f);
    ASSERT_EQ(host->SubmitCommand("test.dig 6", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    EXPECT_EQ(host->SessionPopulation().admission, ServerAdmission::AcceptingNew);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_EQ(host->Avatars().size(), 2u);
    EXPECT_EQ(guest->restores(), 1u);
    const auto player = guest->player();
    const auto spawned = host->Avatars()[1].position;
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_GT(host->Avatars()[1].position.y, spawned.y - 3.0f) << "it stands on the terrain";
    ASSERT_EQ(host->SubmitCommand("test.dig -6", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(100));
    const auto walked = host->Avatars()[1].position;
    EXPECT_GT(std::hypot(walked.x - spawned.x, walked.z - spawned.z), 2.0f);
    ASSERT_EQ(guest->phase(), SessionJoinPhase::Active)
        << DescribeSessionJoinRefusal(guest->refusal());
    ASSERT_NO_FATAL_FAILURE(ExpectSameTraces(10));

    for (std::uint32_t round = 1; round <= 3; ++round) {
        SCOPED_TRACE(round);
        link->open[1] = false;
        ASSERT_NO_FATAL_FAILURE(Steps(20));
        EXPECT_EQ(host->SessionStatus().suspended, 1u);
        // The place stays taken, so only its player can use it.
        EXPECT_EQ(host->SessionPopulation().players, 1u);
        EXPECT_EQ(host->SessionPopulation().admission, ServerAdmission::ReturningOnly);
        EXPECT_EQ(host->Avatars().size(), 2u);
        const auto waiting = HostBody(player);
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        EXPECT_EQ(HostBody(player).position_mm, waiting.position_mm);
        ASSERT_NO_FATAL_FAILURE(Connect());
        ASSERT_NO_FATAL_FAILURE(UntilActive());
        ASSERT_NO_FATAL_FAILURE(Steps(40));
        EXPECT_EQ(HostBody(player).key, waiting.key);
        EXPECT_EQ(HostBody(player).session_epoch, round + 1);
        EXPECT_NE(HostBody(player).position_mm, waiting.position_mm) << "it walks again";
        EXPECT_EQ(guest->player(), player);
        EXPECT_EQ(host->SessionPopulation().players, 2u);
        EXPECT_EQ(host->SessionPopulation().max_players, 2u);
        EXPECT_EQ(host->SessionPopulation().bots, 1u);
        EXPECT_EQ(guest->epoch(), round + 1);
        EXPECT_EQ(guest->restores(), 1u) << "history is enough";
        EXPECT_EQ(host->Avatars().size(), 2u);
    }
    ExpectSameTraces(20);
    guest->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_EQ(host->Avatars().size(), 1u);
}

TEST_F(SessionWorldRunnerTest, AGuestLearnsAndSharesTheSurvivalRuleOfTheHost) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config), 2));
    ASSERT_EQ(host->SubmitCommand("needs.survival 1", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    const auto* needs = guest->world()->Session()->Needs();
    ASSERT_NE(needs, nullptr);
    EXPECT_TRUE(needs->survival());
    // A guest with the gentle rates would soon hash another state.
    ASSERT_NO_FATAL_FAILURE(Steps(240));
    ASSERT_NO_FATAL_FAILURE(ExpectSameTraces(30));
}

// The guest takes food off the ground and eats it. Both worlds feed it once and lose the food.
TEST_F(SessionWorldRunnerTest, AGuestEatsWhatItPickedUp) {
    using Kind = Luminumbra::world::SessionActionKind;
    using Result = Luminumbra::world::SessionActionResult;
    namespace fs = std::filesystem;
    const fs::path items = "data/common/items";
    fs::create_directories(root.path() / items);
    fs::copy(fs::path(LUMINUMBRA_SOURCE_ROOT) / items, root.path() / items);
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config), 2));
    ASSERT_NE(host->Session()->Items(), nullptr);
    std::uint32_t fish = 0;
    for (const auto& [type, id] : host->Session()->Items()->Types())
        if (id == "cooked-fish")
            fish = type;
    // The food lies around the place where players arrive, before the guest gets the world.
    const auto arrival = host->Avatars()[0].position;
    for (int x = -4; x <= 4; ++x)
        for (int z = -4; z <= 4; ++z) {
            const float at_x = arrival.x + static_cast<float>(x);
            const float at_z = arrival.z + static_cast<float>(z);
            const float ground = host->Session()->GetWorldSystem()->GetTerrainHeightAt(at_x, at_z);
            const auto mm = Luminumbra::TestSupport::Value(
                Luminumbra::world::SessionActionAim({at_x, ground, at_z}));
            ASSERT_NE(host->Session()->SpawnGroundObject(fish, mm[0], mm[1], mm[2], 0, 0), 0u);
        }
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    const auto id = host->Session()->BodyParticipants()[1].key.id;
    ASSERT_EQ(host->SubmitCommand("needs.set " + std::to_string(id) + " 1 0 0.2",
                                  Commands::Permission::Modify)
                  .status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(10));

    std::optional<SessionGuest::Answer> answer;
    const auto ask = [&](Kind kind, const Luminumbra::Vec3& aim) {
        answer.reset();
        ASSERT_TRUE(guest->Do(kind, aim, 0));
        ASSERT_NO_FATAL_FAILURE(Steps(400, [&] {
            answer = guest->TakeAnswer();
            return answer.has_value();
        }));
        if (!answer)
            FAIL() << "Missing answer from the host";
        ASSERT_NO_FATAL_FAILURE(Steps(120)); // the host refuses requests that follow too fast
    };
    const auto eye = host->Avatars()[1].position;
    Luminumbra::Vec3 nearest(1.0e6f);
    for (const auto& [number, item] : host->Session()->GetGroundObjects().objects()) {
        const Luminumbra::Vec3 at(static_cast<float>(item.x_mm) / 1000.0f,
                                  static_cast<float>(item.y_mm) / 1000.0f,
                                  static_cast<float>(item.z_mm) / 1000.0f);
        if (glm::distance(at, eye) < glm::distance(nearest, eye))
            nearest = at;
    }
    const auto lying = host->Session()->GetGroundObjects().size();
    ASSERT_NO_FATAL_FAILURE(ask(Kind::PickUp, nearest));
    ASSERT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::Done);
    EXPECT_EQ(host->Session()->GetGroundObjects().size(), lying - 1);
    ASSERT_NO_FATAL_FAILURE(ask(Kind::Eat, host->Avatars()[1].position));
    EXPECT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::Done);
    ASSERT_NO_FATAL_FAILURE(ask(Kind::Eat, host->Avatars()[1].position));
    EXPECT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::NothingHeld);
    ASSERT_NO_FATAL_FAILURE(Steps(240));
    for (auto* world : {host->Session(), guest->world()->Session()}) {
        EXPECT_NEAR(world->Needs()->Find(id)->needs.food, 600'000, 5'000);
        EXPECT_EQ(world->GetGroundObjects().size(), lying - 1);
    }
    ASSERT_NO_FATAL_FAILURE(ExpectSameTraces(30));
}

TEST_F(SessionWorldRunnerTest, AGuestSharesTheWildfireRuleOfTheHost) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config), 2));
    // Neither world refuses the command, so both carry the rule, which their traces hash.
    ASSERT_EQ(host->SubmitCommand("danger.wildfire 1", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    // One hash every ten ticks.
    ASSERT_NO_FATAL_FAILURE(Steps(120));
    ASSERT_NO_FATAL_FAILURE(ExpectSameTraces(10));
    for (const auto* line : {"danger.wildfire 0", "danger.wildfire 1"}) {
        ASSERT_EQ(host->SubmitCommand(line, Commands::Permission::Modify).status,
                  Commands::Status::Queued);
        ASSERT_NO_FATAL_FAILURE(Steps(20));
        ASSERT_EQ(guest->phase(), SessionJoinPhase::Active)
            << DescribeSessionJoinRefusal(guest->refusal());
        ASSERT_NO_FATAL_FAILURE(ExpectSameTraces(10));
    }
}

TEST_F(SessionWorldRunnerTest, EveryOtherPlayerLearnsWhatAGuestDoes) {
    using Kind = Luminumbra::world::SessionActionKind;
    ShipFounders();
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config)));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    SessionGuest watcher(Config(), root.path());
    ASSERT_TRUE(watcher.Prepare()) << watcher.error();
    const auto other_link = std::make_shared<Support::LinkState>();
    ASSERT_TRUE(watcher.Connect(std::make_shared<Support::LinkEnd>(other_link, 1)));
    ASSERT_TRUE(host->AddPlayer(std::make_shared<Support::LinkEnd>(other_link, 0)));
    const auto watch = [&](const std::function<bool()>& done) {
        ASSERT_NO_FATAL_FAILURE(Steps(4000, [&] {
            other_link->Advance();
            watcher.Poll();
            return done();
        }));
    };
    ASSERT_NO_FATAL_FAILURE(watch([&] { return watcher.phase() == SessionJoinPhase::Active; }));
    (void)watcher.TakeDeeds();

    const auto& self = host->Avatars()[1].position;
    const Luminumbra::Vec3 aim(
        self.x,
        host->Session()->GetWorldSystem()->GetTerrainHeightAt(self.x, self.z + 3.0f),
        self.z + 3.0f);
    ASSERT_TRUE(guest->Do(Kind::Dig, aim, 0));
    std::vector<Luminumbra::world::SessionDeed> seen;
    ASSERT_NO_FATAL_FAILURE(watch([&] {
        EXPECT_TRUE(guest->TakeDeeds().empty()) << "its own deed is answered, not reported";
        for (const auto& deed : watcher.TakeDeeds())
            seen.push_back(deed);
        return !seen.empty();
    }));
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].kind, Kind::Dig);
    EXPECT_EQ(seen[0].player, guest->player());
    EXPECT_NEAR(seen[0].at_mm[2] / 1000.0, aim.z, 0.01);
    EXPECT_TRUE(watcher.TakeDeeds().empty()) << "news is told once";
}

TEST_F(SessionWorldRunnerTest, WhatAGuestDoesHappensInBothWorldsAndIsAnswered) {
    using Kind = Luminumbra::world::SessionActionKind;
    using Result = Luminumbra::world::SessionActionResult;
    ShipFounders();
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config)));
    ASSERT_NO_FATAL_FAILURE(Connect());
    EXPECT_FALSE(guest->Do(Kind::Dig, {})) << "not before it plays";
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    std::optional<SessionGuest::Answer> answer;
    const auto ask = [&](Kind kind, const Luminumbra::Vec3& aim, std::uint32_t subject = 0) {
        ASSERT_NO_FATAL_FAILURE(Steps(20)); // the hands need a moment between two deeds
        answer.reset();
        ASSERT_TRUE(guest->Do(kind, aim, subject));
        ASSERT_NO_FATAL_FAILURE(Steps(400, [&] {
            answer = guest->TakeAnswer();
            return answer.has_value();
        }));
        if (!answer)
            FAIL() << "Missing answer from the host";
        EXPECT_EQ(answer->kind, kind);
    };
    const auto ahead = [&](float distance) {
        const auto& self = host->Avatars()[1].position;
        const float z = self.z + distance;
        return Luminumbra::Vec3(
            self.x, host->Session()->GetWorldSystem()->GetTerrainHeightAt(self.x, z), z);
    };
    const auto near = ahead(3.0f);
    ASSERT_NO_FATAL_FAILURE(ask(Kind::Dig, near));
    EXPECT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::Done);
    // The generated height does not know of a dig; the ground that is loaded does.
    const auto dug = host->Session()->GetWorldSystem()->LoadedSurfaceHeightAt(
        static_cast<int>(std::lround(near.x)), static_cast<int>(std::lround(near.z)));
    ASSERT_TRUE(dug);
    EXPECT_LT(Luminumbra::TestSupport::Value(dug), near.y - 0.5f);
    ASSERT_NO_FATAL_FAILURE(ask(Kind::Dig, ahead(40.0f)));
    EXPECT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::TooFar);
    ASSERT_NO_FATAL_FAILURE(ask(Kind::PickUp, ahead(1.0f)));
    EXPECT_EQ(Luminumbra::TestSupport::Value(answer).result, Result::NothingThere);
    ASSERT_NE(guest->hands(), nullptr);
    EXPECT_EQ(guest->hands()->last_sequence, 3u);
    const auto* hosted = host->SessionActionState(guest->player());
    ASSERT_NE(hosted, nullptr);
    EXPECT_EQ(*hosted, *guest->hands());
    ASSERT_NO_FATAL_FAILURE(Steps(40));
    ExpectSameTraces(5);
}

// Founders appear on the host's first tick, so the joining world must still be empty when
// their checkpoint arrives.
TEST_F(SessionWorldRunnerTest, AGuestJoinsAWorldWithTheShippedFounders) {
    ShipFounders();
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    ASSERT_GT(host->CreatureCount(), 0u);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(80));
    // One hash every ten ticks.
    ExpectSameTraces(8);
}

// The smoke watches water across a region seam. Founders must not move an unattended
// host to its spawn point instead, and the fixed animals beside them need identities.
TEST_F(SessionWorldRunnerTest, AnUnattendedSmokeKeepsItsWaterSeamBesideFounders) {
    ShipFounders();
    auto config = Config();
    config.simulation_smoke = true;
    config.ecology_roster = true;
    config.planted_roster = true;
    host = std::make_unique<ServerWorldRunner>(std::move(config));
    ASSERT_TRUE(host->Boot()) << host->GetBootError();
    ASSERT_NE(host->Session()->GetDistantPolicy(), nullptr);
    ASSERT_TRUE(host->Session()->GetDistantPolicy()->Founders().has_value());
    const auto seam = host->SimulationSmokeAnchor();
    ASSERT_TRUE(seam.has_value());
    const auto report = host->RunFixedTicks(30);
    EXPECT_FALSE(report.region_fault) << report.region_fault_message;
    EXPECT_EQ(report.ticks_executed, 30u);
    if (seam) {
        EXPECT_GT(host->Session()->SimulationSmokeWetRegionSeamPairs(*seam), 0);
    }
}

TEST_F(SessionWorldRunnerTest, CustodyRehostDisposesOfAnActiveVisitorsSlotOnce) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(CarryGroundItem());
    const auto player = guest->player();
    const auto carried = Support::Value(host->SessionActionState(player)->items.front());
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    guest.reset();

    // Without returning membership, the old visitor must give up its slot.
    auto metadata = SavedMetadata();
    ASSERT_EQ(metadata.erase("session_players"), 1u);
    ASSERT_NO_FATAL_FAILURE(WriteMetadata(metadata));
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_EQ(host->Avatars().size(), 1u);
    EXPECT_EQ(host->SessionActionState(player), nullptr);
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    const auto recovered = host->Session()->TakeGroundObject(carried.id);
    if (!recovered)
        FAIL() << "Expected the carried item to return";
    EXPECT_EQ(recovered->state, carried.state);
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_EQ(host->Session()->GetGroundObjects().find(carried.id), nullptr);
}

TEST_F(SessionWorldRunnerTest, CustodyWaitingItemSurvivesSaveAndRehostWithoutMembership) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config, 4, 0));
    ASSERT_NO_FATAL_FAILURE(CarryGroundItem());
    const auto player = guest->player();
    const auto carried = Support::Value(host->SessionActionState(player)->items.front());
    guest.reset();
    link->open[1] = false;
    auto& ground =
        const_cast<Luminumbra::world::GroundObjectStore&>(host->Session()->GetGroundObjects());
    const auto before = ground;
    auto& ledger = const_cast<Luminumbra::world::ActiveRegionLedger&>(
        host->Session()->GetActiveRegionLedger());
    auto filler = carried;
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(filler.id));
    } while (ground.insert(filler));
    ASSERT_GT(ground.size(), before.size());
    ASSERT_NO_FATAL_FAILURE(Steps(40, [&] { return host->Avatars().size() == 1; }));
    ASSERT_EQ(host->Avatars().size(), 1u);
    ASSERT_EQ(host->SessionActionState(player), nullptr);
    ASSERT_EQ(ground.find(carried.id), nullptr);
    ground = before;
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();

    // Changing the host count invalidates membership. Save again before any retry.
    config.avatar_count = 0;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_TRUE(host->Avatars().empty());
    const auto* previous = host->Session()->RestoredOwnerContinuation();
    ASSERT_NE(previous, nullptr);
    ASSERT_EQ(previous->avatars.size(), 1u);
    ASSERT_NE(previous->anchor, previous->origin);
    const auto stream_tick = previous->stream_tick;
    ASSERT_GT(stream_tick, 0u);
    ASSERT_EQ(host->Session()->GetGroundObjects().find(carried.id), nullptr);
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    auto metadata = SavedMetadata();
    ASSERT_EQ(metadata.erase("session_players"), 1u);
    ASSERT_NO_FATAL_FAILURE(WriteMetadata(metadata));
    ASSERT_NO_FATAL_FAILURE(Host(config));
    const auto* saved = host->Session()->RestoredOwnerContinuation();
    ASSERT_NE(saved, nullptr);
    EXPECT_TRUE(saved->avatars.empty());
    EXPECT_EQ(saved->stream_tick, stream_tick);
    EXPECT_EQ(saved->anchor, saved->origin);
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    const auto* returned = host->Session()->GetGroundObjects().find(carried.id);
    ASSERT_NE(returned, nullptr);
    EXPECT_EQ(returned->state, carried.state);
    EXPECT_EQ(returned->type, carried.type);
    ASSERT_TRUE(host->Session()->TakeGroundObject(carried.id));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_EQ(host->Session()->GetGroundObjects().find(carried.id), nullptr);
}

TEST_F(SessionWorldRunnerTest, RefusedShutdownKeepsTheLastCommittedWorld) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    ASSERT_EQ(host->Avatars().size(), 1u);
    const auto id = host->Session()->SpawnGroundObject(7, host->Avatars().front().position, 0, 0);
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(host->Session()->SaveWorldState());
    config.world_id = host->Session()->GetMetadata().worldId;
    const auto committed = SavedMetadata();

    ASSERT_TRUE(host->Session()->TakeGroundObject(id));
    host->Session()->SetSessionRecord([] { return std::string{}; });
    std::ostringstream output;
    const auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(output);
    sink->set_pattern("%v");
    Log::GetDispatcherSink()->Attach(sink);
    const auto shutdown = host->Shutdown();
    Log::GetDispatcherSink()->Detach(sink);
    EXPECT_TRUE(shutdown.save_failed);
    const auto log = output.str();
    EXPECT_NE(log.find("World save refused (cannot encode session membership)"), std::string::npos);
    EXPECT_EQ(log.find("World save refused"), log.rfind("World save refused"));
    EXPECT_NE(log.find("shutdown save failed"), std::string::npos);
    EXPECT_EQ(log.find("last committed save"), std::string::npos);
    host.reset();

    ASSERT_EQ(SavedMetadata(), committed);
    ASSERT_NO_FATAL_FAILURE(Host(config));
    EXPECT_NE(host->Session()->GetGroundObjects().find(id), nullptr);
}

TEST_F(SessionWorldRunnerTest, ShutdownReportsFailureWithAnInvalidSnapshot) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    ASSERT_TRUE(host->Session()->SaveWorldState());
    const auto directory = host->Session()->GetWorldSaveDir();
    {
        std::ofstream index(Luminumbra::Persistence::snapshot_index_path(directory));
        ASSERT_TRUE(index << "{}");
    }
    ASSERT_FALSE(Luminumbra::Persistence::WorldSaveService::validate_save(directory, nullptr));
    std::ostringstream output;
    const auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(output);
    sink->set_pattern("%v");
    Log::GetDispatcherSink()->Attach(sink);
    const auto result = host->Shutdown();
    Log::GetDispatcherSink()->Detach(sink);
    EXPECT_TRUE(result.save_failed);
    EXPECT_NE(output.str().find("shutdown save failed"), std::string::npos);
    EXPECT_EQ(output.str().find("last committed save"), std::string::npos);
}

// The host process ends and another one opens the save. Its players come back as themselves.
TEST_F(SessionWorldRunnerTest, AGuestReturnsToARestartedHostAsItself) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    // It walks away from the place where it appeared, and carries something.
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ASSERT_NO_FATAL_FAILURE(GuestPicksUpItem());
    const auto player = guest->player();
    const auto carried = *host->SessionActionState(player);
    const auto body = HostBody(player);
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    link->open[0] = false;
    guest->Poll();
    guest->Poll();
    ASSERT_EQ(guest->phase(), SessionJoinPhase::Failed);

    host_trace.clear();
    guest_trace.clear();
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_EQ(host->Avatars().size(), 2u);
    EXPECT_EQ(HostBody(player).key, body.key);
    for (const std::size_t axis : {0u, 2u})
        EXPECT_LE(std::abs(HostBody(player).position_mm[axis] - body.position_mm[axis]), 1000);
    ASSERT_NE(host->SessionActionState(player), nullptr);
    EXPECT_EQ(host->SessionActionState(player)->items, carried.items);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_EQ(host->SessionStatus().suspended, 1u);

    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    EXPECT_EQ(guest->player(), player);
    EXPECT_EQ(host->Avatars().size(), 2u);
    ASSERT_NE(guest->hands(), nullptr);
    EXPECT_EQ(guest->hands()->items, carried.items);
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ExpectSameTraces(4);
}

TEST_F(SessionWorldRunnerTest, SavedWheatSurvivesHostRestartWithoutItsProfile) {
    namespace C = Luminumbra::Components;
    using Kind = Luminumbra::world::SessionActionKind;
    const auto profile = root.path() / "data/common/foliage/species/wheat.json";
    std::filesystem::create_directories(profile.parent_path());
    {
        std::ofstream file(profile);
        file << R"({"id":"wheat","lifespan_ticks":2400})";
        file.close();
        ASSERT_TRUE(file);
    }

    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_EQ(host->Avatars().size(), 2u);
    const auto player = guest->player();
    const auto wheat = luminumbra::foliage::SpeciesId16("wheat");
    ASSERT_TRUE(guest->Do(Kind::Plant, host->Avatars().back().position, wheat));
    ASSERT_NO_FATAL_FAILURE(
        Steps(200, [&] { return host->SessionActionState(player) != nullptr; }));
    ASSERT_NE(host->SessionActionState(player), nullptr);
    const auto hands = *host->SessionActionState(player);
    ASSERT_EQ(hands.last_kind, Kind::Plant);
    ASSERT_EQ(hands.last_result, Luminumbra::world::SessionActionResult::Done);
    ASSERT_EQ(host->Session()->GetRegistry().view<C::PlantTag>().size(), 1u);
    const auto before = host->Session()->ComputePlantSubHash();
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(config.world_id.empty());
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    guest.reset();
    ASSERT_TRUE(std::filesystem::remove(profile));

    ASSERT_NO_FATAL_FAILURE(Host(config));
    // A fresh player roster would lose the planting action even if the plant loaded.
    ASSERT_NE(host->SessionActionState(player), nullptr);
    EXPECT_EQ(*host->SessionActionState(player), hands);
    const auto& registry = host->Session()->GetRegistry();
    const auto plants = registry.view<const C::PlantTag>();
    ASSERT_EQ(plants.size(), 1u);
    const auto entity = plants.front();
    ASSERT_TRUE(registry.all_of<C::PlantGrowthComponent>(entity));
    ASSERT_TRUE(registry.all_of<C::CropLifecycleComponent>(entity));
    EXPECT_EQ(registry.get<C::PlantGrowthComponent>(entity).species_id, wheat);
    const auto& life = registry.get<C::CropLifecycleComponent>(entity);
    EXPECT_EQ(life.species_id, wheat);
    EXPECT_EQ(life.lifespan_ticks, 2400u);
    EXPECT_EQ(host->Session()->ComputePlantSubHash(), before);
}

TEST_F(SessionWorldRunnerTest, ALockedPlayerRaceStopsTheHostAndLeavesTheSaveIntact) {
    namespace fs = std::filesystem;
    const auto path = root.path() / luminumbra::game::kRaceBodiesPath;
    fs::create_directories(path.parent_path());
    const auto original =
        R"({"schema":"luminumbra.race_bodies.v1","races":{"ilo":{"selectable":true}}})";
    std::ofstream(path) << original;
    auto config = Config();
    config.avatar_count = 1;
    config.host_character = "ilo";
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    ASSERT_EQ(host->SessionCharacter(1), "ilo");
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    const auto metadata = SavedMetadata();
    ASSERT_TRUE(metadata.contains("session_players"));

    fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / luminumbra::game::kRaceBodiesPath,
                  path,
                  fs::copy_options::overwrite_existing);
    config.session_host = SessionJoinLimits{};
    host = std::make_unique<ServerWorldRunner>(config);
    EXPECT_FALSE(host->Boot());
    EXPECT_NE(host->GetBootError().find("ilo"), std::string::npos) << host->GetBootError();
    EXPECT_NE(host->GetBootError().find("not selectable"), std::string::npos);
    host.reset();
    EXPECT_EQ(SavedMetadata(), metadata);

    std::ofstream(path) << original;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    EXPECT_EQ(host->SessionCharacter(1), "ilo");
}

TEST_F(SessionWorldRunnerTest, ReturningHostAdoptsInlineInventoryOnce) {
    ASSERT_NO_FATAL_FAILURE(RestartWithInlineInventory(true));
}

TEST_F(SessionWorldRunnerTest, ReplacementHostAdoptsInlineInventoryOnce) {
    ASSERT_NO_FATAL_FAILURE(RestartWithInlineInventory(false));
}

TEST_F(SessionWorldRunnerTest, LegacyInlineDropsCannotReplaceTheLiveGround) {
    namespace world = Luminumbra::world;
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    auto& session = *host->Session();
    ASSERT_EQ(host->Avatars().size(), 1u);
    const auto id = session.SpawnGroundObject(7, host->Avatars().front().position, 0, 0);
    ASSERT_NE(id, 0u);
    const auto item = session.TakeGroundObject(id);
    if (!item)
        FAIL() << "Expected a ground item";
    world::SessionRecord record;
    record.own = 1;
    Luminumbra::World::SessionRoster roster;
    ASSERT_TRUE(roster.Adopt(1, 0, SessionBodyKey(1)));
    roster.Capture(record.roster);
    world::SessionActions actions;
    actions.Capture(record.actions);
    world::SessionBytes::PutItem(record.actions, *item);
    session.SetSessionRecord([record] { return world::EncodeSessionRecord(record, {}); });
    const auto snapshot = root.path() / "inline";
    ASSERT_TRUE(session.SaveWorldStateTo(snapshot));
    session.SetSessionRecord({});

    ASSERT_TRUE(actions.Restore(record.actions));
    actions.RetryDrops(session);
    ASSERT_FALSE(actions.HasItems());
    ASSERT_NE(session.GetGroundObjects().find(id), nullptr);
    EXPECT_FALSE(session.LoadWorldStateFrom(snapshot));
    EXPECT_NE(session.GetWorldOpenError().find("legacy inline session inventory"),
              std::string::npos);
    EXPECT_NE(session.GetGroundObjects().find(id), nullptr);
}

TEST_F(SessionWorldRunnerTest, AFailedRestoreSessionLeavesNoHalfRestoredState) {
    namespace fs = std::filesystem;
    const auto path = root.path() / luminumbra::game::kRaceBodiesPath;
    fs::create_directories(path.parent_path());
    std::ofstream(path)
        << R"({"schema":"luminumbra.race_bodies.v1","races":{"ilo":{"selectable":true}}})";
    auto config = Config();
    config.avatar_count = 1;
    config.host_character = "ilo";
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    ASSERT_NO_FATAL_FAILURE(GuestPicksUpItem());
    const auto player = guest->player();
    ASSERT_GT(host->SessionActionState(player)->last_sequence, 0u);
    ASSERT_FALSE(host->SessionDeeds().empty());
    ASSERT_EQ(host->SessionDeeds().front().player, player);
    ASSERT_EQ(host->SessionCharacter(1), "ilo");
    const auto next_tick = host->TickCount() + 1;
    std::vector<std::string> errors;
    const auto shipped = luminumbra::game::LoadRaceBodies(LUMINUMBRA_SOURCE_ROOT, errors);
    ASSERT_TRUE(errors.empty());
    host->Session()->SetGameTablesDigest(shipped->SessionDigest());
    Luminumbra::world::RuntimeCheckpointReport report;
    const auto captured = Luminumbra::world::RuntimeCheckpoint::Capture(*host->Session(), report);
    ASSERT_TRUE(captured) << report.error;
    std::string checkpoint;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    guest.reset();

    fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / luminumbra::game::kRaceBodiesPath,
                  path,
                  fs::copy_options::overwrite_existing);
    const auto scratch = root.path() / "restore_scratch";
    fs::create_directories(scratch);
    auto join_config = Config();
    join_config.joins_session = true;
    ServerWorldRunner joiner(join_config);
    ASSERT_TRUE(joiner.Boot()) << joiner.GetBootError();
    ASSERT_NE(joiner.Session(), nullptr);

    EXPECT_FALSE(joiner.RestoreSession(checkpoint, scratch));
    EXPECT_NE(joiner.GetBootError().find("ilo"), std::string::npos) << joiner.GetBootError();
    EXPECT_NE(joiner.GetBootError().find("not selectable"), std::string::npos)
        << joiner.GetBootError();
    EXPECT_EQ(joiner.Session(), nullptr);
    EXPECT_TRUE(joiner.Avatars().empty());
    EXPECT_TRUE(joiner.SessionCharacter(1).empty());
    EXPECT_EQ(joiner.SessionBody(1), nullptr);
    EXPECT_EQ(joiner.SessionActionState(player), nullptr);
    // The checkpoint carries the player's hands. Deeds only live for one tick.
    EXPECT_TRUE(joiner.SessionDeeds().empty());
    EXPECT_TRUE(fs::is_empty(scratch));
    EXPECT_FALSE(joiner.RestoreSession(checkpoint, scratch));
    std::optional<std::uint64_t> hash;
    SessionTickRecord tick_record;
    tick_record.tick = next_tick;
    EXPECT_FALSE(joiner.ApplySessionTick(tick_record, false, hash));
    EXPECT_FALSE(joiner.Shutdown().save_failed);
}

TEST_F(SessionWorldRunnerTest, ADamagedPlayerRecordStopsTheHostByName) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    auto metadata = SavedMetadata();
    ASSERT_TRUE(metadata.contains("session_players"));
    metadata["session_players"] = "00";
    WriteMetadata(metadata);
    config.session_host = SessionJoinLimits{};
    host = std::make_unique<ServerWorldRunner>(config);
    EXPECT_FALSE(host->Boot());
    EXPECT_EQ(host->GetBootError(), "The saved record of the session players is damaged");
    host.reset();
    EXPECT_EQ(SavedMetadata(), metadata) << "the save stays as it was";
}

// A save without the record of its players, as an older host wrote it. The avatars that it
// still holds leave, and the old credential is refused.
TEST_F(SessionWorldRunnerTest, ARestartedHostStartsWithoutPlayersItHasNoRecordOf) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(config));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    ASSERT_EQ(host->SubmitCommand("test.dig 6", Commands::Permission::Modify).status,
              Commands::Status::Queued);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    ASSERT_EQ(host->Avatars().size(), 2u);
    config.world_id = host->Session()->GetMetadata().worldId;
    ASSERT_FALSE(host->Shutdown().save_failed);
    host.reset();
    link->open[0] = false;
    guest->Poll();
    guest->Poll();
    ASSERT_EQ(guest->phase(), SessionJoinPhase::Failed);

    auto metadata = SavedMetadata();
    ASSERT_EQ(metadata.erase("session_players"), 1u);
    WriteMetadata(metadata);
    ASSERT_NO_FATAL_FAILURE(Host(config));
    EXPECT_EQ(host->Avatars().size(), 1u);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(
        Steps(200, [this] { return guest->phase() == SessionJoinPhase::Failed; }));
    EXPECT_EQ(guest->refusal(), SessionJoinRefusal::Credential);
    EXPECT_EQ(host->Avatars().size(), 1u);

    // It can join again as somebody new.
    guest.reset();
    guest_trace.clear();
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    EXPECT_EQ(host->Avatars().size(), 2u);
    ExpectSameTraces(4);
}

// Every state of the body reaches a bound prediction, also after a return.
TEST_F(SessionWorldRunnerTest, APredictionFollowsTheBodyOfItsPlayer) {
    auto config = Config();
    config.avatar_count = 1;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config)));
    host->SetAvatarMove(0, 1.0f, 0.0f);
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NE(guest->body(), nullptr);
    luminumbra::body::BodyRegistry group;
    ASSERT_TRUE(group.Add(*guest->body()));
    // A change of owners replaces the plan, so keep this one.
    const auto plan = guest->world()->Session()->BodyPlan();
    const auto prediction = std::make_shared<BodyPrediction>(
        std::move(group),
        SessionBodyKey(guest->player()),
        plan->policy_epoch,
        [this, plan](std::uint64_t tick) -> std::optional<BodyPredictionProxy> {
            // The ground around the body, from the guest's own world.
            const auto& state = guest->body()->ledger.state();
            const auto scene = std::make_unique<luminumbra::body::CandidateSet>();
            luminumbra::body::WorkBudget work;
            const Luminumbra::Vec3 feet{static_cast<float>(state.position_mm[0]) / 1000.0f,
                                        static_cast<float>(state.position_mm[1]) / 1000.0f,
                                        static_cast<float>(state.position_mm[2]) / 1000.0f};
            if (!guest->world()->Session()->GatherBodyScene(
                    luminumbra::body::PathBoxOf(state, plan->standing, 750), *scene, work, feet))
                return std::nullopt;
            const auto found = scene->view();
            return BodyPredictionProxy{{tick, tick, tick}, {found.begin(), found.end()}};
        },
        plan->profile);
    guest->BindPrediction(prediction);
    for (const std::uint32_t epoch : {1u, 2u}) {
        SCOPED_TRACE(epoch);
        ASSERT_NO_FATAL_FAILURE(Steps(40));
        EXPECT_FALSE(prediction->suspended());
        EXPECT_EQ(prediction->owner().key, SessionBodyKey(guest->player()));
        EXPECT_EQ(prediction->owner().session_epoch, epoch);
        const auto status = prediction->last_correction().status;
        EXPECT_TRUE(status == PredictionStatus::Matched || status == PredictionStatus::Replayed ||
                    status == PredictionStatus::Baseline)
            << static_cast<int>(status);
        // At most the commands that wait for the host lie between the two.
        const auto& real = guest->body()->ledger.state().position_mm;
        const auto& predicted = prediction->owner().position_mm;
        EXPECT_LT(std::hypot(static_cast<double>(predicted[0] - real[0]),
                             static_cast<double>(predicted[2] - real[2])),
                  1000.0);
        if (epoch == 1) {
            link->open[1] = false;
            ASSERT_NO_FATAL_FAILURE(Steps(20));
            ASSERT_NO_FATAL_FAILURE(Connect());
            ASSERT_NO_FATAL_FAILURE(UntilActive());
        }
    }
    ExpectSameTraces(5);
}

TEST_F(SessionWorldRunnerTest, AViewCanTurnBeforeTheHostDoes) {
    ASSERT_NO_FATAL_FAILURE(Host(Config()));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    // Without Steps, which walks and so turns the body itself.
    const auto step = [this] {
        const auto report = host->RunFixedTicks(1);
        ASSERT_FALSE(report.region_fault) << report.region_fault_message;
        link->Advance();
        guest->Poll();
    };
    luminumbra::body::PollInput still;
    const auto settled = [this] {
        const auto look = guest->unapplied_look();
        return look.yaw == 0 && look.pitch == 0;
    };
    ASSERT_TRUE(guest->Act(still));
    for (int i = 0; i < 60; ++i)
        ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_TRUE(settled());
    const auto before = guest->body()->ledger.state();

    auto turn = still;
    turn.look_yaw = 700;
    turn.look_pitch = -300;
    ASSERT_TRUE(guest->Act(turn));
    EXPECT_EQ(guest->unapplied_look().yaw, 700);
    ASSERT_TRUE(guest->Act(still));
    int waited = 0;
    for (; waited < 60 && !settled(); ++waited) {
        // The body and what it still has to turn by always add up to what the player did.
        const auto look = guest->unapplied_look();
        const auto& state = guest->body()->ledger.state();
        EXPECT_EQ((state.yaw + look.yaw - before.yaw - 700) % (360 * 256), 0);
        EXPECT_EQ(state.pitch + look.pitch, before.pitch - 300);
        ASSERT_NO_FATAL_FAILURE(step());
    }
    EXPECT_GT(waited, 0);
    EXPECT_TRUE(settled());
    EXPECT_EQ(guest->body()->ledger.state().pitch, before.pitch - 300);
}

// Red: walking starts a round trip after the key, or the forecast reaches the guest's world.
// Green: the forecast moves at once, the body arrives at the same place, and the worlds agree.
TEST_F(SessionWorldRunnerTest, TheOwnBodyMovesBeforeTheHostAnswers) {
    ASSERT_NO_FATAL_FAILURE(Host(Config()));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    link->faults.latency = 4;
    const auto step = [this] {
        const auto report = host->RunFixedTicks(1);
        ASSERT_FALSE(report.region_fault) << report.region_fault_message;
        link->Advance();
        guest->Poll();
    };
    luminumbra::body::PollInput still;
    ASSERT_TRUE(guest->Act(still));
    for (int i = 0; i < 90; ++i)
        ASSERT_NO_FATAL_FAILURE(step());
    const auto rest = guest->body()->ledger.state().position_mm;
    ASSERT_NE(guest->forecast(), nullptr);
    EXPECT_EQ(guest->forecast()->position_mm, rest) << "nothing to predict while standing";

    const auto away = [&rest](const luminumbra::body::BodyState& state) {
        return std::hypot(static_cast<double>(state.position_mm[0] - rest[0]),
                          static_cast<double>(state.position_mm[2] - rest[2]));
    };
    ASSERT_TRUE(guest->Move(1.0f, 0.0f));
    int shown_at = -1;
    int real_at = -1;
    double largest_step = 0.0;
    double before = 0.0;
    for (int i = 0; i < 45; ++i) {
        ASSERT_NO_FATAL_FAILURE(step());
        const auto* forecast = guest->forecast();
        ASSERT_NE(forecast, nullptr);
        EXPECT_EQ(forecast->tick, guest->body()->ledger.state().tick);
        const double shown = away(*forecast);
        largest_step = std::max(largest_step, std::abs(shown - before));
        before = shown;
        if (shown_at < 0 && shown > 0.0)
            shown_at = i;
        if (real_at < 0 && away(guest->body()->ledger.state()) > 0.0)
            real_at = i;
    }
    ASSERT_GE(shown_at, 0);
    ASSERT_GE(real_at, 0);
    EXPECT_LT(shown_at, real_at);
    EXPECT_LE(shown_at, 2) << "with the first command, not with its answer";
    EXPECT_LT(largest_step, 300.0) << "no jump while it walks";
    EXPECT_GT(away(guest->body()->ledger.state()), 1000.0);

    // Both come to rest at the same place, and nothing of it is part of the world.
    ASSERT_TRUE(guest->Act(still));
    for (int i = 0; i < 90; ++i)
        ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_NE(guest->forecast(), nullptr);
    EXPECT_EQ(guest->forecast()->position_mm, guest->body()->ledger.state().position_mm);
    ExpectSameTraces(5);

    link->open[1] = false;
    ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_NO_FATAL_FAILURE(step());
    EXPECT_EQ(guest->forecast(), nullptr);
}

TEST_F(SessionWorldRunnerTest, BothWorldsHoldTheTracksOfAGuest) {
    ASSERT_NO_FATAL_FAILURE(Host(Config()));
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(90));
    ASSERT_TRUE(guest->Move(1.0f, 0.0f));
    ASSERT_NO_FATAL_FAILURE(Steps(90));
    luminumbra::body::PollInput still;
    ASSERT_TRUE(guest->Act(still));
    ASSERT_NO_FATAL_FAILURE(Steps(90)); // the last step reaches both
    const auto prints = [](const Luminumbra::world::GameSession& session) {
        return std::ranges::count_if(session.GetTraceField().cells(), [](const auto& it) {
            return it.second.actor == Luminumbra::world::TraceActorKind::Player;
        });
    };
    ASSERT_NE(guest->world(), nullptr);
    EXPECT_GE(prints(*guest->world()->Session()), 3);
    EXPECT_EQ(prints(*guest->world()->Session()), prints(*host->Session()));
    ExpectSameTraces(5);
}

// A host of a body that moves 100 mm per command, for the arithmetic alone.
class GuestForecastTest : public testing::Test {
protected:
    GuestForecast forecast;
    luminumbra::body::BodyState confirmed;
    std::size_t steps = 0;
    std::uint32_t sent = 0;

    GuestForecastTest() {
        confirmed.key = SessionBodyKey(2);
        confirmed.session_epoch = confirmed.control_epoch = 1;
        confirmed.tick = 100;
    }
    static void Walk(luminumbra::body::BodyState& state, std::uint32_t sequence) {
        ++state.tick;
        state.position_mm[0] += 100;
        state.ledger.last_command_sequence = sequence;
    }
    // The host has applied everything but the newest `waiting` commands.
    void Tick(std::uint32_t waiting) {
        luminumbra::body::BodyIntentV1 command;
        command.key = confirmed.key;
        command.command_sequence = ++sent;
        const auto applied = sent > waiting ? sent - waiting : 0;
        if (applied > confirmed.ledger.last_command_sequence)
            Walk(confirmed, applied);
        else
            ++confirmed.tick;
        forecast.Update(confirmed, command, [this](const auto& commands) {
            steps = commands.size();
            std::vector<luminumbra::body::BodyState> states;
            auto state = confirmed;
            for (const auto& each : commands) {
                Walk(state, each.command_sequence);
                states.push_back(state);
            }
            return states;
        });
    }
    std::int64_t Shown() const {
        return forecast.shown()->position_mm[0];
    }
};

TEST_F(GuestForecastTest, AnUndisturbedBodyNeedsNoCorrection) {
    for (int i = 0; i < 20; ++i) {
        const auto before = forecast.shown() ? Shown() : 0;
        Tick(5);
        EXPECT_EQ(Shown(), before + 100);
        EXPECT_EQ(forecast.shown()->tick, confirmed.tick);
        EXPECT_EQ(forecast.correction()[0], 0);
        EXPECT_LE(steps, 6u);
    }
}

TEST_F(GuestForecastTest, ACorrectionIsSmoothAndEnds) {
    for (int i = 0; i < 10; ++i)
        Tick(4);
    confirmed.position_mm[0] -= 500; // Something stopped it.
    auto wrong = std::int64_t{500};
    for (int i = 0; i < 40; ++i) {
        const auto before = Shown();
        Tick(4);
        EXPECT_GE(Shown(), before - 100) << "never back in one leap";
        EXPECT_LE(Shown(), before + 100);
        EXPECT_LE(forecast.correction()[0], wrong);
        wrong = forecast.correction()[0];
    }
    EXPECT_EQ(wrong, 0);
}

TEST_F(GuestForecastTest, ANewPlaceIsShownAtOnce) {
    for (int i = 0; i < 10; ++i)
        Tick(3);
    confirmed.position_mm[0] += 50000;
    Tick(3);
    EXPECT_EQ(forecast.correction()[0], 0);
    EXPECT_EQ(Shown(), confirmed.position_mm[0] + 300);
    ++confirmed.session_epoch;
    confirmed.position_mm[0] += 200;
    Tick(3);
    EXPECT_EQ(forecast.correction()[0], 0) << "another life of the body";
}

TEST_F(GuestForecastTest, AHostThatFallsBehindBoundsTheWork) {
    for (std::size_t i = 0; i < 4 * GuestForecast::kSteps; ++i)
        Tick(1000);
    EXPECT_EQ(steps, GuestForecast::kSteps);
    EXPECT_EQ(Shown(), 100 * static_cast<std::int64_t>(GuestForecast::kSteps));
}

TEST_F(SessionWorldRunnerTest, AHostNeedsNoPlayerOfItsOwn) {
    auto config = Config();
    config.avatar_count = 0;
    ASSERT_NO_FATAL_FAILURE(Host(std::move(config)));
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    const auto worlds = SavedWorlds();
    EXPECT_EQ(worlds, 1u);
    guest = std::make_unique<SessionGuest>(Config(), root.path());
    ASSERT_TRUE(guest->Prepare()) << guest->error();
    EXPECT_EQ(SavedWorlds(), worlds) << "a joining world leaves no save behind";
    guest.reset();
    ASSERT_NO_FATAL_FAILURE(Connect());
    ASSERT_NO_FATAL_FAILURE(UntilActive());
    ASSERT_NO_FATAL_FAILURE(Steps(40));
    EXPECT_EQ(host->Avatars().size(), 1u);
    guest->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    EXPECT_EQ(host->Avatars().size(), 0u);
    EXPECT_EQ(host->Session()->BodyRoster().size(), 0u);
    ExpectSameTraces(3);
}

TEST_F(SessionWorldRunnerTest, NothingOfASessionExistsUnlessAsked) {
    auto config = Config();
    config.avatar_count = 1;
    host = std::make_unique<ServerWorldRunner>(config);
    ASSERT_TRUE(host->Boot()) << host->GetBootError();
    auto state = std::make_shared<Support::LinkState>();
    EXPECT_FALSE(host->AddPlayer(std::make_shared<Support::LinkEnd>(state, 0)));
    EXPECT_EQ(host->SessionFingerprint(), 0u);
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_EQ(host->SessionStatus().connections, 0u);
    EXPECT_TRUE(host->SessionCheckpointReport().error.empty());
    EXPECT_EQ(host->TickCount(), 20u);

    config.session_host = SessionJoinLimits{};
    config.water_smoke = true;
    ServerWorldRunner workload(config);
    EXPECT_FALSE(workload.Boot()) << "joined worlds could not reproduce it";

    config.water_smoke = false;
    ASSERT_TRUE(Luminumbra::Server::UseBalancedBodies(config));
    ServerWorldRunner inexact(config);
    EXPECT_FALSE(inexact.Boot()) << "only exact bodies continue alike everywhere";
}
} // namespace
