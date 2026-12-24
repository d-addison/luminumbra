#include "../support/GameSessionTestWorld.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace {
namespace P = Luminumbra::Persistence;
namespace Support = Luminumbra::TestSupport;
using Luminumbra::Vec3;
using Luminumbra::world::GameSession;
using Luminumbra::world::OwnerContinuationOptions;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointLimits;
using Luminumbra::world::RuntimeCheckpointReport;

class RuntimeCheckpointTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh(const std::string& seed = "1337", bool persistent = false) {
        auto game =
            std::make_unique<GameSession>(OwnerContinuationOptions{.owner_continuation = true});
        game->SetRootPath(root.root_string());
        game->SetJobSystem(&jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetAetherStateEnabled(true);
        const bool created = persistent ? game->CreateWorld("Checkpoint", seed, "default")
                                        : game->CreateTransientWorld("Checkpoint", seed, "default");
        if (!created)
            throw std::runtime_error(game->GetWorldOpenError());
        return game;
    }

    static void Advance(GameSession& game) {
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(game.GetRegionSchedulerFault());
    }

    static std::string Hash(GameSession& game) {
        const auto result = game.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        if (!result.capture.has_value())
            throw std::runtime_error("Live authority capture failed");
        return result.capture->composite;
    }

    static void Trace(const char* operation, const RuntimeCheckpointReport& report) {
        std::cout << operation << " tick=" << report.tick << " chunks=" << report.chunks
                  << " captured_bytes=" << report.captured_bytes
                  << " transfer_bytes=" << report.transfer_bytes
                  << " elapsed_us=" << report.elapsed.count() << '\n';
    }

    static void Continue(GameSession& game, std::string& hashes) {
        auto delivered = std::make_shared<std::vector<std::string>>();
        game.GetSimulationEventBus().subscribe([delivered](const auto& event) {
            if (event.payload == "east")
                delivered->push_back(event.payload);
        });
        for (int step = 0; step < 6; ++step) {
            ASSERT_NO_FATAL_FAILURE(Advance(game));
            game.GetPhysicsSystem()->update(
                static_cast<float>(game.GetSimulationClock().fixed_dt()));
            std::string physics;
            ASSERT_TRUE(game.CaptureOwnerContinuation(physics));
            hashes += Hash(game) + " " + P::StableChecksum(physics) + "\n";
            EXPECT_EQ(delivered->size(), step == 0 ? 0u : 1u);
        }
    }

    void Produce(std::string& bytes, std::string& hashes) {
        auto host = Fresh();
        host->SetReplicatedSimulationAnchors({});
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        const Vec3 visited(-1000, 40, 1000);
        host->RecordExploredAreas({&visited, 1});
        auto chunk = Support::SchedulerChunk(0, 32);
        chunk->sdf_data.front() = 2.5f;
        chunk->mark_voxel_data_dirty();
        chunk->water_edge_flux.front() = 13;
        ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
        host->GetWorldSystem()->SetWaterSimWindowCursor(19);
        Support::ClockTestPlant(host->GetRegistry(), {8, 20, 8});
        ASSERT_NE(host->SpawnGroundObject(7, Vec3{320, 160, 320}, 4, 0), 0u);
        (void)host->GetSimulationEventBus().schedule_at(4, "region.visit", "east", 2);
        ASSERT_NE(host->GetEnergyFieldState(), nullptr);
        ASSERT_TRUE(host->GetEnergyFieldState()->QueueRegionalDeposit(42, 201, -101, 1, 100));
        const auto body = host->GetPhysicsSystem()->create_dynamic_sphere(
            Vec3(4, 40, 4), Vec3(0.25f, 0, 0), 0.3f);
        ASSERT_FALSE(body.IsInvalid());
        const auto boundary = Hash(*host);
        hashes = boundary + "\n";
        RuntimeCheckpointReport report;
        const auto frozen = RuntimeCheckpoint::Capture(*host, report);
        ASSERT_TRUE(frozen) << report.error;
        Trace("capture", report);
        EXPECT_EQ(report.tick, 2u);
        EXPECT_EQ(report.chunks, 1u);
        EXPECT_GT(report.captured_bytes, 0u);
        EXPECT_LE(report.captured_bytes, RuntimeCheckpointLimits::kMaxBytes);
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(Hash(*host), boundary);

        // Only the frozen inputs survive. Even the registry and physics are
        // destroyed before the worker serializes the earlier tick.
        ASSERT_NO_FATAL_FAILURE(Continue(*host, hashes));
        chunk->sdf_data.front() = -6.0f;
        chunk->water_edge_flux.front() = 0;
        host.reset();
        ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
        Trace("encode", report);
        EXPECT_EQ(report.authority_hash, boundary);
        EXPECT_EQ(report.transfer_bytes, bytes.size());
        EXPECT_LE(bytes.size(), RuntimeCheckpointLimits::kMaxBytes);
    }

    void Consume(const std::string& bytes, std::string& hashes) {
        RuntimeCheckpointReport report;
        auto world = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
        ASSERT_TRUE(world) << report.error;
        Trace("restore", report);
        auto& session = world->session();
        ASSERT_EQ(session.GetSimulationTickCount(), 2u);
        EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 3u);
        EXPECT_EQ(session.GetGroundObjects().size(), 1u);
        EXPECT_EQ(session.GetExploredAreas().revision_at({-63, 62}), 1u);
        EXPECT_EQ(session.GetRegistry().view<Luminumbra::Components::PlantTag>().size(), 1u);
        EXPECT_EQ(session.GetWorldSystem()->GetWaterSimWindowCursor(), 19u);
        const auto chunk = session.GetWorldSystem()->find_streamed_chunk({0, 0, 0});
        ASSERT_TRUE(chunk);
        EXPECT_TRUE(chunk->has_terrain_authority());
        EXPECT_TRUE(chunk->has_water_authority());
        ASSERT_FALSE(chunk->sdf_data.empty());
        EXPECT_EQ(chunk->sdf_data.front(), 2.5f);
        ASSERT_FALSE(chunk->water_edge_flux.empty());
        EXPECT_EQ(chunk->water_edge_flux.front(), 13);
        const auto pond = Support::SchedulerChunk(0, 32);
        EXPECT_EQ(chunk->water_depth_mm, pond->water_depth_mm);
        EXPECT_EQ(chunk->water_rest_level, pond->water_rest_level);
        const auto* owners = session.RestoredOwnerContinuation();
        ASSERT_NE(owners, nullptr);
        ASSERT_EQ(owners->bodies.size(), 1u);
        hashes = Hash(session) + "\n";
        EXPECT_EQ(hashes, report.authority_hash + "\n");
        ASSERT_NO_FATAL_FAILURE(Continue(session, hashes));
    }
};

TEST_F(RuntimeCheckpointTest, PopulatedWetContinuation) {
    std::string bytes, expected, actual;
    // The process harness runs each half in its own private working directory.
    if (std::filesystem::exists("checkpoint.consume")) {
        bytes = Support::ReadClockTestFile("runtime.bin");
        ASSERT_FALSE(bytes.empty());
        ASSERT_NO_FATAL_FAILURE(Consume(bytes, actual));
        ASSERT_TRUE(std::ofstream("resumed.txt", std::ios::binary) << actual);
        return;
    }
    ASSERT_NO_FATAL_FAILURE(Produce(bytes, expected));
    if (std::filesystem::exists("checkpoint.produce")) {
        ASSERT_TRUE(std::ofstream("runtime.bin", std::ios::binary) << bytes);
        ASSERT_TRUE(std::ofstream("uninterrupted.txt", std::ios::binary) << expected);
        return;
    }
    ASSERT_NO_FATAL_FAILURE(Consume(bytes, actual));
    EXPECT_EQ(actual, expected);
}

TEST_F(RuntimeCheckpointTest, ColdAuthorityIsTransferredOrEncodingFailsAtomically) {
    auto host = Fresh("1337", true);
    const auto pond = Support::SchedulerChunk(0, 32);
    auto* world = host->GetWorldSystem();
    ASSERT_TRUE(world->adopt_streamed_chunk(pond));
    ASSERT_TRUE(host->SaveWorldState());
    world->clear_world(host->GetPhysicsSystem());
    world->replace_durable_chunks({pond->get_coords()});
    ASSERT_FALSE(world->find_streamed_chunk(pond->get_coords()));
    const auto expected = Hash(*host);
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_EQ(report.chunks, 1u);
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    EXPECT_EQ(report.authority_hash, expected);

    const auto directory = host->GetWorldSaveDir();
    std::filesystem::rename(P::WorldSaveService::region_file_path(directory, 0, 0),
                            directory / "unavailable.lmr");
    std::string sentinel = "unchanged";
    EXPECT_FALSE(frozen->Encode(sentinel, report));
    EXPECT_EQ(sentinel, "unchanged");
    EXPECT_FALSE(report.error.empty());
    host.reset();
    const auto resumed = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
    ASSERT_TRUE(resumed) << report.error;
    EXPECT_EQ(Hash(resumed->session()), expected);
    EXPECT_FALSE(resumed->session().GetWorldSystem()->find_streamed_chunk(pond->get_coords()));
    EXPECT_EQ(resumed->session().GetWorldSystem()->durable_chunk_count(), 1u);
}

TEST_F(RuntimeCheckpointTest, RefusesPartialTickReentrancyAndPendingWork) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    RuntimeCheckpointReport report;
    bool called = false;
    host->GetSimulationEventBus().subscribe([&](const auto&) {
        called = true;
        EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
        EXPECT_FALSE(report.error.empty());
    });
    host->GetSimulationEventBus().publish(1, "region.visit", "east");
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    ASSERT_TRUE(called);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
    host->RecordActiveRegionWork({{0, 0}, 1, 0, 0, 0});
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_EQ(host->GetSimulationTickCount(), 1u);
    auto partial = Fresh();
    ASSERT_EQ(partial->TickSimulation(partial->GetSimulationClock().fixed_dt() / 2), 0u);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*partial, report));
    EXPECT_EQ(partial->GetSimulationTickCount(), 0u);
}

TEST_F(RuntimeCheckpointTest, RefusesQueuedCommandsAndModuleTasks) {
    namespace Commands = Luminumbra::Commands;
    using Luminumbra::world::SessionModuleResult;
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    RuntimeCheckpointReport report;
    int runs = 0;
    Commands::Definition command;
    command.name = "game.count";
    command.description = "Count one run";
    command.state = &runs;
    command.authority = Commands::Authority::Authoritative;
    command.execute = [](void* state, const Commands::Invocation&) {
        ++*static_cast<int*>(state);
        return Commands::Result{};
    };
    ASSERT_EQ(host->RegisterModule("game", {{}, {command}}), SessionModuleResult::Ok);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
    ASSERT_EQ(host->SubmitCommand("game.count",
                                  {Commands::EntryPoint::Headless,
                                   Commands::Authority::Authoritative,
                                   Commands::Permission::Modify})
                  .status,
              Commands::Status::Queued);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_FALSE(report.error.empty());
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    EXPECT_EQ(runs, 1);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;

    Luminumbra::world::SessionTask task;
    task.id = "tasks.run";
    task.phase = "Fields";
    task.run = [](void*, const Luminumbra::world::SessionTaskContext&) {
    };
    ASSERT_EQ(host->RegisterModule("tasks", {{task}, {}}), SessionModuleResult::Ok);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    ASSERT_EQ(host->UnregisterModule("tasks"), SessionModuleResult::Ok);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
}

TEST_F(RuntimeCheckpointTest, RefusesMissingPhysicsOwnerWithoutAcknowledgingEdits) {
    std::vector<Luminumbra::World::PlayerAvatar> roster(1);
    auto host = Fresh();
    auto chunk = Support::SchedulerChunk(0, 32);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
    host->ConfigureOwnerContinuation(roster, 1, false, false);
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_NE(report.error.find("physics"), std::string::npos);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
    roster.clear();
    host->ConfigureOwnerContinuation(roster, 0, false, false);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
}

TEST_F(RuntimeCheckpointTest, EnforcesBudgetsCancellationAndOwnerRefusal) {
    auto host = Fresh();
    auto chunk = Support::SchedulerChunk(0, 32);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.bytes = 8}));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.chunks = 0}));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(
        *host, report, {.capture_time = std::chrono::milliseconds::zero()}));
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::stop_source cancelled;
    cancelled.request_stop();
    std::string output = "unchanged";
    EXPECT_FALSE(frozen->Encode(output, report, cancelled.get_token()));
    EXPECT_EQ(output, "unchanged");
    EXPECT_FALSE(report.error.empty());
    auto& registry = host->GetRegistry();
    registry.emplace<Luminumbra::Components::PlantTag>(registry.create());
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_FALSE(report.error.empty());
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
    EXPECT_FALSE(host->GetRegionSchedulerFault());
}

void ResealCheckpoint(std::string& bytes) {
    bytes.resize(bytes.size() - 8);
    const auto digest = Luminumbra::Core::Fnv1a64(
        bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((digest >> (8 * i)) & 255));
}

TEST_F(RuntimeCheckpointTest, RejectsIncompatibleTruncatedAndResealedDivergence) {
    auto host = Fresh();
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto hash = report.authority_hash;
    ASSERT_EQ(hash, Hash(*host));
    ASSERT_GT(bytes.size(), 16u);
    ASSERT_TRUE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report)) << report.error;
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Fresh("42"), root.path(), report));
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes.substr(1), Fresh(), root.path(), report));
    auto incompatible = bytes;
    incompatible.at(6) ^= 1;
    ResealCheckpoint(incompatible);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(incompatible, Fresh(), root.path(), report));
    EXPECT_NE(report.error.find("version"), std::string::npos);
    const auto position = bytes.find(hash);
    ASSERT_NE(position, std::string::npos);
    bytes.at(position) = hash.front() == '0' ? '1' : '0';
    ResealCheckpoint(bytes);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report));
    EXPECT_NE(report.error.find("authority verification"), std::string::npos);
    EXPECT_EQ(Hash(*host), hash);
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
}
} // namespace
