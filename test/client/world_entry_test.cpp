#include "../support/GameSessionTestWorld.h"
#include "../support/PersistenceFileOps.h"
#include "../support/SessionEnergyTick.h"
#include "../support/WorldgenTestData.h"
#include "luminumbra_client/app/ProfileFlyGround.h"
#include "luminumbra_client/rendering/FrameCpuSteps.h"
#include "luminumbra_client/world/WorldEntry.h"
#include "luminumbra_client/world/WorldEntryPreparation.h"
#include "luminumbra_client/world/WorldPresentation.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/persistence/CreatedWorldArtifacts.h"
#include "luminumbra_common/persistence/SyntheticSaveFixture.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/WorldClock.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Luminumbra::Client::WorldEntry;
using Luminumbra::Client::WorldEntryResult;
using Luminumbra::Client::WorldEntryStage;
using Luminumbra::Client::WorldEntryState;
using Luminumbra::Persistence::CreatedWorldArtifacts;

constexpr auto kStageCount = static_cast<std::size_t>(WorldEntryStage::Count);
struct Request {
    std::string identity;
    std::shared_ptr<int> lifetime;
};

struct Runner {
    std::array<unsigned, kStageCount> pending{};
    std::optional<WorldEntryStage> refusal;
    std::vector<WorldEntryStage> calls;
    std::vector<WorldEntryStage> authoritative_steps;
    std::string opened_identity;
    std::string error;
    unsigned drains = 0;
    unsigned pending_drains = 0;

    WorldEntryResult run(WorldEntryStage stage, const Request& request) {
        calls.push_back(stage);
        auto& remaining = pending[static_cast<std::size_t>(stage)];
        if (remaining != 0) {
            --remaining;
            return WorldEntryResult::Pending;
        }
        if (refusal == stage) {
            error = "World open refused";
            return WorldEntryResult::Failed;
        }
        opened_identity = request.identity;
        authoritative_steps.push_back(stage);
        return WorldEntryResult::Complete;
    }
    WorldEntryResult drain() {
        ++drains;
        if (pending_drains != 0) {
            --pending_drains;
            return WorldEntryResult::Pending;
        }
        return WorldEntryResult::Complete;
    }
};

void Advance(WorldEntry<Request>& entry, Runner& runner) {
    entry.advance(
        [&](WorldEntryStage stage, const Request& request) { return runner.run(stage, request); },
        [&] { return runner.drain(); });
}

using Luminumbra::Client::LateWorldNotice;
using Luminumbra::Client::WorldPresentationGate;
using Luminumbra::Client::WorldPresentationReadiness;
using Luminumbra::Client::WorldPresentationState;
using namespace std::chrono_literals;

constexpr WorldPresentationReadiness kPresentationReady{.terrain = true,
                                                        .horizon = true,
                                                        .water = true,
                                                        .foliage = true,
                                                        .uploads = true,
                                                        .streaming = true};

// Compile-time oracle also exercises the real policy in syntax-only validation.
// Entering immediately makes this assertion fail without running native code.
constexpr bool PresentationPolicyBlocksUntilReady() {
    constexpr std::array fields{&WorldPresentationReadiness::terrain,
                                &WorldPresentationReadiness::horizon,
                                &WorldPresentationReadiness::water,
                                &WorldPresentationReadiness::foliage,
                                &WorldPresentationReadiness::uploads,
                                &WorldPresentationReadiness::streaming};
    for (const auto field : fields) {
        auto readiness = kPresentationReady;
        readiness.*field = false;
        WorldPresentationGate gate;
        for (unsigned frame = 0; frame < 12; ++frame) {
            if (gate.observe(readiness, 0s) != WorldPresentationState::Waiting || !gate.waiting()) {
                return false;
            }
        }
        if (gate.observe(kPresentationReady, 0s) != WorldPresentationState::Ready ||
            gate.waiting()) {
            return false;
        }
    }
    WorldPresentationGate wall;
    return wall.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline - 1ns) ==
               WorldPresentationState::Waiting &&
           wall.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline) ==
               WorldPresentationState::TimedOut &&
           !wall.waiting();
}
static_assert(PresentationPolicyBlocksUntilReady());

// A fast PC draws many loading frames per second. Counting them would end the wait
// long before the deadline, although the same work is still running.
constexpr bool PresentationIsBoundedByTimeOnly() {
    using Luminumbra::Client::kWorldPresentationFrameDeadline;
    WorldPresentationGate gate;
    for (unsigned frame = 0; frame <= kWorldPresentationFrameDeadline; ++frame)
        if (gate.observe({}, 0s) != WorldPresentationState::Waiting)
            return false;
    gate.restart_for_view();
    return gate.waiting() && gate.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline) ==
                                 WorldPresentationState::TimedOut;
}
static_assert(PresentationIsBoundedByTimeOnly());

// Water around a capture camera far from the spawn: the evicted spawn band can never be
// prepared again and does not show, so only the band around the camera decides.
constexpr bool TimelapseWaterFollowsTheCamera() {
    using Luminumbra::Client::CameraInSpawnBand;
    const auto yes = [] {
        return true;
    };
    const auto no = [] {
        return false;
    };
    Luminumbra::Client::TimelapseWater away, near_spawn, never;
    return !away.prepare(false, no, no) && away.prepare(false, no, yes) &&
           !away.prepare(false, yes, no) && !near_spawn.prepare(true, no, no) &&
           near_spawn.prepare(true, yes, no) && near_spawn.prepare(true, no, no) &&
           !never.prepare(true, no, no) && CameraInSpawnBand(-12, 12, 0, 0, 12) &&
           !CameraInSpawnBand(0, 13, 0, 0, 12) && !CameraInSpawnBand(-13, 0, 0, 0, 12);
}
static_assert(TimelapseWaterFollowsTheCamera());

TEST(ProfileFly, ReportsWhenTheCameraWasInsideAHill) {
    Luminumbra::Client::ProfileFlyPath path;
    path.start(1.0);
    // 100 frames per second along x at a fixed height of 10 m.
    for (int frame = 0; frame <= 100; ++frame)
        path.record(frame * 0.01, static_cast<float>(frame), 10.0f, 0.0f);
    EXPECT_GT(path.samples(), 10u);
    EXPECT_LT(path.samples(), 25u);
    const auto hills = path.underground([](float x, float) {
        if (x > 85.0f)
            return 11.0f;
        return x > 20.0f && x < 50.0f ? 10.0f + (x > 30.0f && x < 40.0f ? 9.0f : 2.0f) : 4.0f;
    });
    ASSERT_EQ(hills.size(), 2u);
    EXPECT_NEAR(hills[0].begin, 0.25, 0.06);
    EXPECT_NEAR(hills[0].end, 0.45, 0.06);
    EXPECT_FLOAT_EQ(hills[0].deepest, 9.0f);
    EXPECT_FLOAT_EQ(hills[1].deepest, 1.0f);
    EXPECT_TRUE(path.underground([](float, float) { return 10.0f; }).empty());
}

constexpr bool PresentationStepsReportFarLand() {
    using Luminumbra::Client::DescribeWorldPresentation;
    const auto planning = DescribeWorldPresentation(true, 30, 120);
    return planning.fraction == 0.25f && planning.done == 30 && planning.total == 120 &&
           DescribeWorldPresentation(true, 0, 0).total == 1 &&
           DescribeWorldPresentation(false, 30, 120).done == 0;
}
static_assert(PresentationStepsReportFarLand());

constexpr bool PresentationFailurePolicy() {
    WorldPresentationGate waiting;
    if (waiting.permits_entry(false, true) || waiting.permits_entry(true, true)) {
        return false;
    }
    WorldPresentationGate timeout;
    timeout.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline);
    WorldPresentationGate ready;
    for (unsigned frame = 0; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame) {
        ready.observe(kPresentationReady, 0s);
    }
    return !Luminumbra::Client::InitialWaterPrepared(false, 0) &&
           !Luminumbra::Client::InitialWaterPrepared(false, 1) &&
           !Luminumbra::Client::InitialWaterPrepared(true, 1) &&
           Luminumbra::Client::InitialWaterPrepared(true, 0) &&
           timeout.permits_entry(false, false) && timeout.permits_entry(false, true) &&
           !timeout.permits_entry(true, false) && !timeout.permits_entry(true, true) &&
           !ready.permits_entry(true, false) && ready.permits_entry(true, true) &&
           Luminumbra::Client::NearTerrainPrepared(1, 1, 0, 0) &&
           !Luminumbra::Client::NearTerrainPrepared(0, 0, 0, 0) &&
           !Luminumbra::Client::NearTerrainPrepared(1, 0, 0, 0) &&
           !Luminumbra::Client::NearTerrainPrepared(1, 1, 1, 0) &&
           !Luminumbra::Client::NearTerrainPrepared(1, 1, 0, 1);
}
static_assert(PresentationFailurePolicy());

TEST(WorldPresentation, EmptyUploadQueueAndTimeoutCannotHideReadinessFailure) {
    EXPECT_TRUE(PresentationFailurePolicy());
}

constexpr bool PresentationViewsShareDeadline() {
    WorldPresentationGate view;
    view.restart_for_view();
    for (unsigned frame = 0; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame) {
        view.observe(kPresentationReady, 0s);
    }
    if (view.waiting()) {
        return false;
    }
    view.restart_for_view();
    view.restart_for_view();
    for (unsigned frame = 1; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame) {
        if (view.observe(kPresentationReady, 0s) != WorldPresentationState::Waiting) {
            return false;
        }
    }
    if (view.observe(kPresentationReady, 0s) != WorldPresentationState::Ready) {
        return false;
    }
    WorldPresentationGate wall;
    for (unsigned frame = 0; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame) {
        wall.observe(kPresentationReady, 0s);
    }
    wall.restart_for_view();
    if (wall.observe(kPresentationReady, Luminumbra::Client::kWorldPresentationWallDeadline) !=
        WorldPresentationState::TimedOut) {
        return false;
    }
    wall.restart_for_view();
    return wall.timed_out();
}
static_assert(PresentationViewsShareDeadline());

TEST(WorldPresentation, FinalCameraNeedsFreshFramesWithinTheOriginalDeadline) {
    EXPECT_TRUE(PresentationViewsShareDeadline());
}

TEST(WorldEntry, PendingPreparationOwnsTheSessionAndDoesNotBlockCancellation) {
    Luminumbra::Client::ActiveSession active;
    Luminumbra::Client::WorldEntryPreparation preparation(active);
    EXPECT_FALSE(preparation.session_present());
    active = std::make_unique<Luminumbra::world::GameSession>();
    EXPECT_TRUE(preparation.session_present());
    auto* original = active.get();
    const auto frame_thread = std::this_thread::get_id();
    std::stop_source stop;
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<int> calls = 0;
    const auto work = [&](Luminumbra::world::GameSession& session) {
        ++calls;
        EXPECT_EQ(&session, original);
        EXPECT_NE(std::this_thread::get_id(), frame_thread);
        EXPECT_EQ(released.wait_for(5s), std::future_status::ready);
        return !stop.stop_requested();
    };
    EXPECT_EQ(preparation.advance(work), WorldEntryResult::Pending);
    stop.request_stop();
    for (int frame = 0; frame < 5; ++frame) {
        EXPECT_EQ(preparation.advance(work), WorldEntryResult::Pending);
        EXPECT_FALSE(active);
        EXPECT_TRUE(preparation.session_present());
    }
    release.set_value();
    EXPECT_EQ(preparation.finish(), WorldEntryResult::Failed);
    EXPECT_EQ(active.get(), original);
    EXPECT_TRUE(preparation.session_present());
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(preparation.advance([](auto&) -> bool { throw std::runtime_error("refused"); }),
              WorldEntryResult::Pending);
    EXPECT_EQ(preparation.finish(), WorldEntryResult::Failed);
    EXPECT_EQ(active.get(), original);
    EXPECT_EQ(preparation.failure_message(), "refused");
    EXPECT_EQ(preparation.advance([](auto&) { return false; }), WorldEntryResult::Pending);
    EXPECT_EQ(preparation.finish(), WorldEntryResult::Failed);
    EXPECT_NE(preparation.failure_message(), "refused");
    active.reset();
    EXPECT_FALSE(preparation.session_present());
}

TEST(WorldEntry, CancellationStopsSurfaceBuildBetweenJoinedBatches) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(2);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("CancelSurface", "1337", "default"));
    auto* world = session.GetWorldSystem();
    ASSERT_NE(world, nullptr);
    const auto spawn = session.GetMetadata().spawnPoint;

    // A pre-stopped token returns before creating any chunks.
    std::stop_source pre_stopped;
    pre_stopped.request_stop();
    EXPECT_FALSE(world->EnsureSurfaceReadyNear(
        spawn, session.GetPhysicsSystem(), 4, 4, -1, pre_stopped.get_token()));
    EXPECT_TRUE(world->snapshot_streamed_chunks().empty());

    // Requesting stop after the first joined 64-chunk sub-batch must halt before
    // remaining batches, skirts, mesh snapshots, collision installation and settling.
    std::stop_source mid_stop;
    std::size_t batches_observed = 0;
    std::size_t first_batch_completed = 0;
    std::size_t total_jobs = 0;
    world->debug_set_surface_build_batch_observer([&](std::size_t completed, std::size_t total) {
        ++batches_observed;
        first_batch_completed = completed;
        total_jobs = total;
        mid_stop.request_stop();
    });
    EXPECT_FALSE(session.PrepareInitialSimulation(4, 4, mid_stop.get_token()));
    world->debug_set_surface_build_batch_observer({});

    EXPECT_EQ(batches_observed, 1u);
    EXPECT_EQ(first_batch_completed, 64u);
    EXPECT_GT(total_jobs, 128u);
    EXPECT_EQ(world->get_streaming_telemetry_stats().frames_observed, 0u);

    const auto chunks = world->snapshot_streamed_chunks();
    ASSERT_EQ(chunks.size(), total_jobs);
    std::size_t built_chunks = 0;
    std::size_t unbuilt_chunks = 0;
    for (const auto& chunk : chunks) {
        if (chunk->mesh_version.load(std::memory_order_acquire) > 0u)
            ++built_chunks;
        else
            ++unbuilt_chunks;
        EXPECT_EQ(chunk->get_state(), Luminumbra::ChunkState::Loading);
        EXPECT_EQ(chunk->applied_transition_faces.load(std::memory_order_acquire), 0u);
        EXPECT_EQ(chunk->near_terrain_snapshot.load(std::memory_order_acquire), nullptr);
        EXPECT_FALSE(chunk->has_collision.load(std::memory_order_acquire));
    }
    EXPECT_EQ(built_chunks, 64u);
    EXPECT_EQ(unbuilt_chunks, total_jobs - 64u);

    // Retrying without cancellation completes the full surface and installs collisions.
    ASSERT_TRUE(world->EnsureSurfaceReadyNear(spawn, session.GetPhysicsSystem(), 4, 4));
    std::size_t collided = 0;
    for (const auto& chunk : world->snapshot_streamed_chunks()) {
        EXPECT_EQ(chunk->get_state(), Luminumbra::ChunkState::Ready);
        if (chunk->has_collision.load(std::memory_order_acquire))
            ++collided;
    }
    EXPECT_GT(collided, 0u);
}

TEST(WorldEntry, ShutdownWhilePreparationPendingStopsRestoresOwnershipBeforeRollbackAndTeardown) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::Client::ActiveSession active;
    active = std::make_unique<Luminumbra::world::GameSession>();
    active->SetRootPath(root.root_string());
    active->SetJobSystem(&jobs);
    auto* original = active.get();

    CreatedWorldArtifacts artifacts;
    ASSERT_TRUE(active->CreateWorld("ShutdownPending", "1337", "default", nullptr, artifacts))
        << active->GetWorldOpenError();
    const auto save_dir = root.path() / "worlds/saves" / active->GetMetadata().worldId;
    ASSERT_TRUE(std::filesystem::exists(save_dir));

    WorldEntry<Request> entry;
    ASSERT_TRUE(entry.request(Request{.identity = "ShutdownPending", .lifetime = {}}));
    entry.loading_painted();

    std::stop_source stop;
    std::promise<void> started;
    std::promise<void> observed_stop;
    auto observed_stop_future = observed_stop.get_future();
    bool save_allowed = true;
    std::vector<std::string> sequence;
    Luminumbra::Client::WorldEntryPreparation preparation(active);

    const auto run_stage = [&](WorldEntryStage stage, const Request&) {
        if (stage != WorldEntryStage::PrepareHorizon)
            return WorldEntryResult::Complete;
        return preparation.advance([&, token = stop.get_token()](Luminumbra::world::GameSession&) {
            started.set_value();
            std::promise<void> woken;
            auto woken_future = woken.get_future();
            std::stop_callback on_stop(token, [&] { woken.set_value(); });
            if (token.stop_requested()) {
                observed_stop.set_value();
                return false;
            }
            if (woken_future.wait_for(5s) == std::future_status::ready && token.stop_requested()) {
                observed_stop.set_value();
                return false;
            }
            return true;
        });
    };
    const auto drain_entry = [&]() {
        save_allowed = false;
        stop.request_stop();
        if (preparation.busy() && preparation.poll() == WorldEntryResult::Pending)
            return WorldEntryResult::Pending;
        EXPECT_EQ(active.get(), original);
        if (auto* world = active->GetWorldSystem())
            world->clear_world(active->GetPhysicsSystem());
        EXPECT_TRUE(artifacts.rollback().empty());
        sequence.push_back("rollback");
        return WorldEntryResult::Complete;
    };

    while (entry.stage() != WorldEntryStage::PrepareHorizon)
        entry.advance(run_stage, drain_entry);
    entry.advance(run_stage, drain_entry);
    ASSERT_EQ(started.get_future().wait_for(5s), std::future_status::ready);
    ASSERT_TRUE(entry.active());
    ASSERT_TRUE(preparation.busy());
    ASSERT_FALSE(active);
    ASSERT_TRUE(preparation.session_present());
    // Polling alone cannot reclaim ownership while preparation is still pending.
    EXPECT_EQ(preparation.poll(), WorldEntryResult::Pending);
    EXPECT_FALSE(active);

    // Shutdown with preparation still pending must request stop and join via
    // finish() before diagnostics, rollback, saving and teardown.
    save_allowed = false;
    stop.request_stop();
    EXPECT_EQ(preparation.finish(), WorldEntryResult::Failed);
    EXPECT_EQ(observed_stop_future.wait_for(5s), std::future_status::ready);
    EXPECT_FALSE(preparation.busy());
    ASSERT_EQ(active.get(), original);
    sequence.push_back("ownership_restored");

    // Diagnostics see the restored session.
    EXPECT_NE(active->GetWorldSystem(), nullptr);
    sequence.push_back("diagnostics");

    // Single shutdown cancel/advance completes rollback because finish() already joined.
    ASSERT_TRUE(entry.active());
    entry.cancel();
    entry.advance(run_stage, drain_entry);
    EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
    EXPECT_FALSE(std::filesystem::exists(save_dir));

    // Incomplete entry suppresses SaveSessionOnExit.
    EXPECT_FALSE(save_allowed);
    sequence.push_back("save_checked");

    // Session teardown happens only after ownership, diagnostics, rollback and save check.
    active.reset();
    sequence.push_back("teardown");
    EXPECT_EQ(sequence,
              (std::vector<std::string>{
                  "ownership_restored", "diagnostics", "rollback", "save_checked", "teardown"}));
}

TEST(WorldEntry, BackgroundSettlementMatchesSynchronousBootWithOneJobWorker) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto create = [&] {
        auto session = std::make_unique<Luminumbra::world::GameSession>();
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        return session;
    };
    auto reference = create();
    ASSERT_TRUE(reference->CreateTransientWorld("Presentation", "1337", "default"));
    reference->GetWorldSystem()->debug_set_streaming_radius_cap(1);
    ASSERT_TRUE(reference->PrepareInitialSimulation(0, 0));
    const auto hash = Luminumbra::TestSupport::SessionWorldHash(*reference);
    const auto water = reference->GetWorldSystem()->debug_water_state_hash();
    Luminumbra::Client::ActiveSession active;
    active = create();
    ASSERT_TRUE(active->CreateTransientWorld("Presentation", "1337", "default"));
    active->GetWorldSystem()->debug_set_streaming_radius_cap(1);
    Luminumbra::Client::WorldEntryPreparation preparation(active);
    const auto prepare = [](auto& session) {
        return session.PrepareInitialSimulation(0, 0);
    };
    ASSERT_EQ(preparation.advance(prepare), WorldEntryResult::Pending);
    auto result = WorldEntryResult::Pending;
    while (result == WorldEntryResult::Pending) {
        ASSERT_FALSE(active);
        result = preparation.advance(prepare);
        std::this_thread::yield();
    }
    ASSERT_EQ(result, WorldEntryResult::Complete);
    ASSERT_TRUE(active);
    EXPECT_EQ(active->GetWorldClock().tick(), 0u);
    const auto passes =
        reference->GetWorldSystem()->get_streaming_telemetry_stats().frames_observed;
    ASSERT_GT(passes, 0u);
    EXPECT_EQ(active->GetWorldSystem()->get_streaming_telemetry_stats().frames_observed, passes);
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(*active), hash);
    EXPECT_EQ(active->GetWorldSystem()->debug_water_state_hash().hash, water.hash);
    for (int tick = 0; tick < 3; ++tick) {
        ASSERT_EQ(reference->TickSimulation(reference->GetSimulationClock().fixed_dt()), 1u);
        ASSERT_EQ(active->TickSimulation(active->GetSimulationClock().fixed_dt()), 1u);
        EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(*active),
                  Luminumbra::TestSupport::SessionWorldHash(*reference));
    }
}

TEST(WorldPresentation, WaterMeshesResumeWithinTheFrameAllowance) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    const auto preset = std::filesystem::path("worlds/atlas/presets/archipelago.json");
    std::filesystem::copy_file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / preset,
                               root.path() / preset);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Water", "1337", "archipelago"));
    const auto spawn = session.GetMetadata().spawnPoint;
    auto* world = session.GetWorldSystem();
    ASSERT_TRUE(world->EnsureSurfaceReadyNear(spawn, session.GetPhysicsSystem(), 1, 1));
    const auto hash = Luminumbra::TestSupport::SessionWorldHash(session);
    const auto chunks = world->snapshot_streamed_chunks();
    ASSERT_GT(chunks.size(), 1u);
    for (const auto& chunk : chunks)
        chunk->water_mesh_generated.store(false);
    bool ready = false;
    std::size_t frames = 0;
    while (!ready && frames < 2 * chunks.size() + 1) {
        std::size_t attempts = 0;
        ready = world->PrepareInitialWaterPresentationNear(
            spawn, 1, false, [&] { return ++attempts <= 1; });
        ASSERT_LE(attempts, 2u);
        ++frames;
    }
    ASSERT_TRUE(ready);
    EXPECT_GE(frames, chunks.size());
    for (const auto& chunk : chunks)
        EXPECT_TRUE(chunk->water_mesh_generated.load());
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(session), hash);
}

TEST(WorldPresentation, EmptyPublishedTerrainAndWaterPreparationPreserveAuthority) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs; // outlives the session; its destructor shuts the workers down
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Presentation", "1337", "default"));
    auto* world = session.GetWorldSystem();
    const auto spawn = session.GetMetadata().spawnPoint;
    world->SetWaterSystem(nullptr);
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    world->SetWaterSystem(session.GetWaterSystem());
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    ASSERT_TRUE(world->EnsureSurfaceReadyNear(spawn, session.GetPhysicsSystem(), 0, 0));
    const auto authority = Luminumbra::TestSupport::SessionWorldHash(session);
    const auto inventory = world->snapshot_streamed_chunks();
    ASSERT_FALSE(inventory.empty());
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    for (const auto& chunk : inventory) {
        EXPECT_TRUE(chunk->water_mesh_generated.load());
        EXPECT_FALSE(chunk->has_water_sim.load());
    }
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(session), authority);
    EXPECT_EQ(world->snapshot_streamed_chunks().size(), inventory.size());
    EXPECT_EQ(session.GetWorldClock().tick(), 0u);
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(session), authority);

    for (const auto& chunk : inventory) {
        chunk->mesh_vertices.clear();
        chunk->mesh_indices.clear();
    }
    const auto prepared = [&](const auto& coverage) {
        return Luminumbra::Client::NearTerrainPrepared(coverage.expected_surface_chunks,
                                                       coverage.ready_surface_chunks,
                                                       coverage.pending_lod_chunks,
                                                       coverage.lod_unknown_chunks);
    };
    EXPECT_TRUE(prepared(world->get_camera_local_coverage_stats(spawn, 0)));
    for (const auto& chunk : inventory) {
        chunk->set_state(Luminumbra::ChunkState::Meshing);
    }
    EXPECT_FALSE(prepared(world->get_camera_local_coverage_stats(spawn, 0)));
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    for (const auto& chunk : inventory) {
        chunk->set_state(Luminumbra::ChunkState::Ready);
    }
    auto& first = *inventory.front();
    const auto lod = first.current_lod.load();
    first.current_lod.store(-1);
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    first.current_lod.store(3);
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    first.current_lod.store(lod);
    first.pending_lod.store(0);
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    first.pending_lod.store(-1);
    for (const int invalid_radius : {-1, 13, std::numeric_limits<int>::max()}) {
        EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, invalid_radius));
    }
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(
        Luminumbra::Vec3(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f), 0));
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(
        Luminumbra::Vec3(std::numeric_limits<float>::max(), 0.0f, 0.0f), 0));
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0, true));
    const auto seeded = Luminumbra::TestSupport::SessionWorldHash(session);
    for (const auto& chunk : inventory) {
        EXPECT_TRUE(chunk->has_water_sim.load());
        EXPECT_TRUE(chunk->water_mesh_generated.load());
    }
    EXPECT_EQ(session.GetWorldClock().tick(), 0u);
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0, true));
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(session), seeded);
    // A completed dry-water mesh is ready too, without changing the saved grid.
    for (const auto& chunk : inventory) {
        std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 0);
        chunk->water_mesh_generated.store(false);
    }
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    for (const auto& chunk : inventory) {
        EXPECT_TRUE(chunk->water_mesh_generated.load());
        EXPECT_TRUE(chunk->water_mesh_vertices.empty());
        EXPECT_TRUE(chunk->water_mesh_indices.empty());
    }
    // A partial saved grid refuses before replacing even the first mesh.
    auto& partial = *inventory.back();
    const auto version = inventory.front()->water_mesh_version.load();
    partial.water_depth_mm.pop_back();
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    EXPECT_EQ(inventory.front()->water_mesh_version.load(), version);
    partial.water_depth_mm.push_back(0);
    partial.water_level_data.pop_back();
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    EXPECT_EQ(inventory.front()->water_mesh_version.load(), version);
    partial.water_level_data.push_back(0.0f);
    for (const int invalid_resolution : {0, 3, 33, std::numeric_limits<int>::max()}) {
        partial.current_water_resolution.store(invalid_resolution);
        EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    }
}

TEST(WorldPresentation, CaptureWaterIsJudgedAroundACameraFarFromTheSpawn) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Presentation", "1337", "default"));
    auto* world = session.GetWorldSystem();
    const auto spawn = session.GetMetadata().spawnPoint;
    constexpr int kRadius = 1;
    world->debug_set_streaming_radius_cap(kRadius + 1);
    ASSERT_TRUE(world->EnsureSurfaceReadyNear(spawn, session.GetPhysicsSystem(), kRadius, kRadius));
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, kRadius, true));

    const Luminumbra::Vec3 camera(spawn.x + 1200.0f, spawn.y + 60.0f, spawn.z - 800.0f);
    const auto around_spawn = [&] {
        return world->PrepareInitialWaterPresentationNear(spawn, kRadius, true);
    };
    const auto around_camera = [&] {
        return world->PrepareInitialWaterPresentationNear(camera, kRadius, true);
    };
    Luminumbra::Client::TimelapseWater water;
    // The spawn band is still loaded here, but the picture shows other land.
    EXPECT_FALSE(water.prepare(false, around_spawn, around_camera));
    // The world is held while a capture waits: streaming runs, simulation does not.
    bool prepared = false;
    for (int pass = 0; pass < 600 && !prepared; ++pass) {
        world->update(session.GetRegistry(), camera, session.GetPhysicsSystem(), false);
        world->wait_for_streaming_jobs();
        prepared = water.prepare(false, around_spawn, around_camera);
    }
    EXPECT_FALSE(around_spawn());
    EXPECT_TRUE(prepared);
}

TEST(WorldPresentation, WaterPreparationNeedsTheAdmissionAnchorNotAnotherChunkColumn) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateTransientWorld("Presentation", "1337", "default"));
    auto* world = session.GetWorldSystem();
    const auto spawn = session.GetMetadata().spawnPoint;
    ASSERT_TRUE(world->EnsureSurfaceReadyNear(spawn, session.GetPhysicsSystem(), 0, 0));
    const auto inventory = world->snapshot_streamed_chunks();
    ASSERT_FALSE(inventory.empty());
    // A camera one chunk column away from the admitted column (as the vista framing places
    // it) names chunks admission never loaded; preparation refuses instead of streaming.
    const Luminumbra::Vec3 other_column(spawn.x, spawn.y, spawn.z + 16.0f);
    EXPECT_FALSE(world->PrepareInitialWaterPresentationNear(other_column, 0));
    EXPECT_EQ(world->snapshot_streamed_chunks().size(), inventory.size());
    for (const auto& chunk : inventory) {
        EXPECT_FALSE(chunk->water_mesh_generated.load());
    }
    ASSERT_TRUE(world->PrepareInitialWaterPresentationNear(spawn, 0));
    for (const auto& chunk : inventory) {
        EXPECT_TRUE(chunk->water_mesh_generated.load());
    }
    EXPECT_EQ(world->snapshot_streamed_chunks().size(), inventory.size());
}

TEST(WorldPresentation, EveryMissingPartBlocksAndNamesItsFailure) {
    constexpr std::array fields{&WorldPresentationReadiness::terrain,
                                &WorldPresentationReadiness::horizon,
                                &WorldPresentationReadiness::water,
                                &WorldPresentationReadiness::foliage,
                                &WorldPresentationReadiness::uploads,
                                &WorldPresentationReadiness::streaming};
    constexpr std::array names{"terrain", "horizon", "water", "foliage", "uploads", "streaming"};
    EXPECT_TRUE(kPresentationReady.ready());
    EXPECT_FALSE(WorldPresentationReadiness{}.ready());
    for (std::size_t part = 0; part < fields.size(); ++part) {
        auto readiness = kPresentationReady;
        readiness.*fields[part] = false;
        EXPECT_FALSE(readiness.ready());
        WorldPresentationGate gate;
        for (unsigned frame = 0; frame < 12; ++frame) {
            EXPECT_EQ(gate.observe(readiness, 0s), WorldPresentationState::Waiting);
            EXPECT_TRUE(gate.waiting());
        }
        EXPECT_EQ(gate.missing_parts(), names[part]);
        EXPECT_EQ(gate.observe(kPresentationReady, 0s), WorldPresentationState::Ready);
        EXPECT_FALSE(gate.waiting());
        // New arrivals after entry cannot pause an already running simulation.
        EXPECT_EQ(gate.observe({}, 0s), WorldPresentationState::Ready);
    }
}

TEST(WorldPresentation, MinimumFramesAndWallDeadlineBoundaryAreDeterministic) {
    WorldPresentationGate minimum;
    for (unsigned frame = 1; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame) {
        EXPECT_EQ(minimum.observe(kPresentationReady, 0s), WorldPresentationState::Waiting);
    }
    EXPECT_EQ(minimum.observe(kPresentationReady, 0s), WorldPresentationState::Ready);
    EXPECT_FALSE(minimum.timed_out());
    WorldPresentationGate frames;
    for (unsigned frame = 0; frame <= Luminumbra::Client::kWorldPresentationFrameDeadline;
         ++frame) {
        EXPECT_EQ(frames.observe({}, 0s), WorldPresentationState::Waiting);
    }
    EXPECT_EQ(frames.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline),
              WorldPresentationState::TimedOut);
    EXPECT_FALSE(frames.waiting());
    EXPECT_EQ(frames.missing_parts(), "terrain,horizon,water,foliage,uploads,streaming");
    EXPECT_EQ(frames.waited_seconds(), 120.0);
    EXPECT_EQ(frames.frames(), Luminumbra::Client::kWorldPresentationFrameDeadline + 2);
    EXPECT_EQ(frames.observe(kPresentationReady, 0s), WorldPresentationState::TimedOut);
    EXPECT_EQ(frames.missing_parts(), "terrain,horizon,water,foliage,uploads,streaming");
    WorldPresentationGate wall;
    auto missing_water = kPresentationReady;
    missing_water.water = false;
    EXPECT_EQ(wall.observe(missing_water, Luminumbra::Client::kWorldPresentationWallDeadline - 1ns),
              WorldPresentationState::Waiting);
    EXPECT_EQ(wall.observe(missing_water, Luminumbra::Client::kWorldPresentationWallDeadline),
              WorldPresentationState::TimedOut);
    EXPECT_EQ(wall.missing_parts(), "water");
    // A wall deadline before the minimum still opens the gate with a diagnostic.
    WorldPresentationGate minimum_timeout;
    EXPECT_EQ(minimum_timeout.observe(kPresentationReady,
                                      Luminumbra::Client::kWorldPresentationWallDeadline),
              WorldPresentationState::TimedOut);
    EXPECT_EQ(minimum_timeout.missing_parts(), "minimum_frames");
    WorldPresentationGate ready_at_deadline;
    EXPECT_EQ(ready_at_deadline.observe({}, 0s), WorldPresentationState::Waiting);
    EXPECT_EQ(ready_at_deadline.observe({}, 0s), WorldPresentationState::Waiting);
    EXPECT_EQ(ready_at_deadline.observe(kPresentationReady,
                                        Luminumbra::Client::kWorldPresentationWallDeadline),
              WorldPresentationState::Ready);
}

TEST(WorldPresentation, WaitingKeepsTickZeroAndHashAfterTicksMatchesImmediateEntry) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    {
        Luminumbra::world::GameSession immediate, delayed;
        for (auto* session : {&immediate, &delayed}) {
            session->SetRootPath(root.root_string());
            session->SetJobSystem(&jobs);
            ASSERT_TRUE(session->CreateTransientWorld("Presentation", "1337", "default"));
            session->GetWorldSystem()->debug_set_streaming_radius_cap(1);
        }
        const auto initial_hash = Luminumbra::TestSupport::SessionWorldHash(delayed);
        WorldPresentationGate gate;
        for (unsigned frame = 0; frame < 32; ++frame) {
            EXPECT_EQ(gate.observe({}, 0s), WorldPresentationState::Waiting);
            if (!gate.waiting()) {
                delayed.TickSimulation(1.0 / 30.0);
            }
            delayed.GetWorldSystem()->update(delayed.GetRegistry(),
                                             delayed.GetMetadata().spawnPoint,
                                             delayed.GetPhysicsSystem(),
                                             /*advance_simulation=*/false);
            EXPECT_EQ(delayed.GetWorldClock().tick(), 0u);
            EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(delayed), initial_hash);
        }
        ASSERT_EQ(gate.observe(kPresentationReady, 0s), WorldPresentationState::Ready);
        for (unsigned tick = 0; tick < 6; ++tick) {
            immediate.TickSimulation(1.0 / 30.0);
            delayed.TickSimulation(1.0 / 30.0);
            EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(delayed),
                      Luminumbra::TestSupport::SessionWorldHash(immediate));
        }
        EXPECT_EQ(delayed.GetWorldClock().tick(), 6u);
    }
    jobs.shutdown();
}

TEST(WorldEntry, CallbackOnlyOwnsRequestUntilLoadingHasBeenPresented) {
    WorldEntry<Request> entry;
    Runner runner;
    entry.loading_painted(); // A previous menu presentation cannot satisfy a new request.
    Request form{.identity = "saved-world", .lifetime = {}};
    ASSERT_TRUE(entry.request(form));
    form.identity = "edited after click";
    EXPECT_EQ(entry.state(), WorldEntryState::Requested);
    EXPECT_TRUE(runner.calls.empty());
    EXPECT_FALSE(entry.request(Request{.identity = "double click", .lifetime = {}}));
    for (unsigned frame = 0; frame < 3; ++frame)
        Advance(entry, runner);
    EXPECT_TRUE(runner.calls.empty());
    EXPECT_FLOAT_EQ(entry.progress(), 0.0f);

    entry.loading_painted(); // Host has submitted AND presented the loading frame.
    EXPECT_EQ(entry.state(), WorldEntryState::LoadingPainted);
    EXPECT_TRUE(runner.calls.empty());
    Advance(entry, runner);
    ASSERT_EQ(runner.calls.size(), 1u);
    EXPECT_EQ(runner.calls.front(), WorldEntryStage::Validate);
    EXPECT_EQ(runner.opened_identity, "saved-world");
    EXPECT_GT(entry.progress(), 0.0f);
}

TEST(WorldEntry, OneStagePerAdvanceAndPendingNeverChangesAuthoritativeOrder) {
    std::vector<WorldEntryStage> expected;
    for (std::size_t index = 0; index < kStageCount; ++index)
        expected.push_back(static_cast<WorldEntryStage>(index));
    for (const unsigned delay : {0u, 1u, 7u}) {
        WorldEntry<Request> entry;
        Runner runner;
        runner.pending.fill(delay);
        ASSERT_TRUE(entry.request(Request{.identity = "fixed-seed-and-save", .lifetime = {}}));
        entry.loading_painted();
        for (std::size_t frame = 0; frame < kStageCount * (delay + 1); ++frame) {
            const auto before = runner.calls.size();
            const auto stage = entry.stage();
            Advance(entry, runner);
            ASSERT_EQ(runner.calls.size(), before + 1);
            EXPECT_EQ(runner.calls.back(), stage);
        }
        EXPECT_EQ(entry.state(), WorldEntryState::Ready);
        EXPECT_FALSE(entry.active());
        EXPECT_FLOAT_EQ(entry.progress(), 1.0f);
        EXPECT_EQ(runner.authoritative_steps, expected);
        EXPECT_EQ(runner.opened_identity, "fixed-seed-and-save");
        Advance(entry, runner);
        EXPECT_EQ(runner.calls.size(), kStageCount * (delay + 1));
        EXPECT_EQ(runner.drains, 0u);
    }
}

TEST(WorldEntry, RefusalStopsAllLaterStagesAndAllowsRetry) {
    WorldEntry<Request> entry;
    Runner runner;
    runner.refusal = WorldEntryStage::OpenWorld;
    ASSERT_TRUE(entry.request(Request{.identity = "incompatible-save", .lifetime = {}}));
    entry.loading_painted();
    Advance(entry, runner);
    Advance(entry, runner);
    Advance(entry, runner);
    EXPECT_EQ(entry.state(), WorldEntryState::Failed);
    EXPECT_FALSE(entry.active());
    EXPECT_EQ(runner.error, "World open refused");
    EXPECT_EQ(runner.calls.back(), WorldEntryStage::OpenWorld);
    const auto calls = runner.calls.size();
    Advance(entry, runner);
    EXPECT_EQ(runner.calls.size(), calls);
    runner.refusal.reset();
    ASSERT_TRUE(entry.request(Request{.identity = "repaired-save", .lifetime = {}}));
    EXPECT_EQ(entry.stage(), WorldEntryStage::Validate);
    Advance(entry, runner);
    EXPECT_EQ(runner.calls.size(), calls); // Retry needs its own loading presentation.
}

TEST(WorldEntry, CancellationBeforePaintRunsOnlyOwnershipDrain) {
    WorldEntry<Request> entry;
    Runner runner;
    ASSERT_TRUE(entry.request(Request{.identity = "cancelled", .lifetime = {}}));
    entry.cancel();
    entry.loading_painted();
    Advance(entry, runner);
    EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
    EXPECT_TRUE(runner.calls.empty());
    EXPECT_EQ(runner.drains, 1u);
    Advance(entry, runner);
    EXPECT_EQ(runner.drains, 1u);
}

TEST(WorldEntry, CancelAtEveryStageRetainsOwnersUntilDrainCompletes) {
    for (std::size_t stage_index = 0; stage_index < kStageCount; ++stage_index) {
        WorldEntry<Request> entry;
        Runner runner;
        auto owner = std::make_shared<int>(1);
        const std::weak_ptr<int> lifetime = owner;
        ASSERT_TRUE(entry.request(Request{.identity = "world", .lifetime = std::move(owner)}));
        entry.loading_painted();
        for (std::size_t index = 0; index < stage_index; ++index)
            Advance(entry, runner);
        runner.pending[stage_index] = 1;
        Advance(entry, runner); // A worker or GL stage is still in flight.
        const auto calls = runner.calls.size();
        runner.pending_drains = 1;
        entry.cancel();
        Advance(entry, runner);
        EXPECT_EQ(entry.state(), WorldEntryState::Cancelling);
        EXPECT_FALSE(lifetime.expired());
        EXPECT_FALSE(entry.request(Request{.identity = "replacement", .lifetime = {}}));
        entry.loading_painted();
        Advance(entry, runner);
        EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
        EXPECT_TRUE(lifetime.expired());
        EXPECT_EQ(runner.calls.size(), calls);
        EXPECT_EQ(runner.drains, 2u);
    }
}

TEST(WorldEntry, PressAndReleaseBetweenAdvancesCancelsBeforeEveryNextStage) {
    for (std::size_t boundary = 0; boundary < kStageCount; ++boundary) {
        WorldEntry<Request> entry;
        Runner runner;
        ASSERT_TRUE(entry.request(Request{.identity = "world", .lifetime = {}}));
        entry.loading_painted();
        for (std::size_t index = 0; index < boundary; ++index)
            Advance(entry, runner);
        const auto calls = runner.calls.size();
        // GLFW can deliver both events in one poll after a blocking stage.
        entry.cancel_input(true);
        entry.cancel_input(false);
        Advance(entry, runner);
        EXPECT_EQ(entry.state(), WorldEntryState::Cancelled) << boundary;
        EXPECT_EQ(runner.calls.size(), calls) << boundary;
        EXPECT_EQ(runner.drains, 1u) << boundary;
    }
}

TEST(WorldEntry, ReleaseAloneAndInputOutsideAnEntryDoNotCancelTheNextRequest) {
    WorldEntry<Request> entry;
    Runner runner;
    entry.cancel_input(true);
    ASSERT_TRUE(entry.request(Request{.identity = "world", .lifetime = {}}));
    entry.loading_painted();
    entry.cancel_input(false);
    Advance(entry, runner);
    EXPECT_EQ(entry.state(), WorldEntryState::Running);
    ASSERT_EQ(runner.calls.size(), 1u);
    EXPECT_EQ(runner.calls.front(), WorldEntryStage::Validate);
    EXPECT_EQ(runner.drains, 0u);
}

class WorldEntryFilesystem : public testing::Test {
protected:
    void SetUp() override {
        std::random_device entropy;
        for (;;) {
            const auto candidate =
                std::filesystem::temp_directory_path() /
                ("world-entry-" + std::to_string(entropy()) + "-" + std::to_string(entropy()));
            if (std::filesystem::create_directory(candidate)) {
                root = candidate;
                break;
            }
        }
        Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root);
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        EXPECT_FALSE(error) << error.message();
    }
    static void Write(const std::filesystem::path& path, const std::string& bytes) {
        std::ofstream output(path, std::ios::binary);
        output << bytes;
        output.close(); // Windows rollback must never encounter an open fixture file.
        ASSERT_TRUE(output.good());
    }
    static std::string Read(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }
    void InstallPresets() {
        const auto presets = root / "worlds/atlas/presets";
        std::filesystem::create_directories(presets);
        std::filesystem::copy_file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                       "worlds/atlas/presets/default.json",
                                   presets / "default.json");
        std::filesystem::copy(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                  "worlds/atlas/presets-rev6",
                              root / "worlds/atlas/presets-rev6",
                              std::filesystem::copy_options::recursive);
    }
    void Publish(CreatedWorldArtifacts& artifacts, const std::filesystem::path& save) {
        artifacts.create_root(save);
        artifacts.write_file(save / "preset.json", "preset bytes\n");
        artifacts.write_file(save / "world_info.json", "metadata bytes\n");
        artifacts.reserve_file(save / "world_info.json.tmp.fixture");
        artifacts.create_directory(save / "chunks");
        artifacts.create_directory(save / "chunks/region");
        artifacts.write_file(save / "chunks/region/active-regions.arl", "ledger bytes\n");
        // A failed temporary-file cleanup must still be owned by rollback.
        artifacts.write_file(save / "active-regions.arl.tmp.fixture", "partial ledger bytes\n");
    }
    static std::map<std::string, std::string> DiskBytes(const std::filesystem::path& directory) {
        std::map<std::string, std::string> result;
        for (const auto& item : std::filesystem::recursive_directory_iterator(directory))
            result.emplace(Luminumbra::Filesystem::GenericUtf8PathString(
                               item.path().lexically_relative(directory)),
                           item.is_directory() ? "<directory>" : Read(item.path()));
        return result;
    }
    std::filesystem::path root;
};

TEST_F(WorldEntryFilesystem, PreparationNeedsNoLiveSessionAndCancellationNeverAdopts) {
    using Luminumbra::world::GameSession;
    InstallPresets();
    GameSession::WorldPreparationOptions options;
    options.root_path = Luminumbra::Filesystem::GenericUtf8PathString(root) + "/";
    options.save_root = root;
    options.configured_save_root = root;
    options.job_system_available = true;
    const auto before = DiskBytes(root);
    std::stop_source stop;
    std::shared_ptr<GameSession::WorldPreparation> creation;
    std::jthread worker([&] {
        creation = GameSession::PrepareWorldCreation(options,
                                                     "Prepared",
                                                     "1337",
                                                     "default",
                                                     nullptr,
                                                     Luminumbra::world::TerrainPresetUse::NewWorld,
                                                     {},
                                                     stop.get_token());
    });
    worker.join();
    ASSERT_TRUE(creation);
    EXPECT_TRUE(GameSession::WorldPreparationError(*creation).empty());
    EXPECT_EQ(DiskBytes(root), before); // Preparing creation writes nothing.
    stop.request_stop();                // Also refuse cancellation after worker completion.
    const auto abandoned_load = GameSession::PrepareWorldLoad(options, "missing", stop.get_token());
    EXPECT_EQ(GameSession::WorldPreparationError(*abandoned_load),
              "Saved-world validation cancelled.");
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    {
        GameSession session;
        session.SetRootPath(options.root_path);
        session.SetJobSystem(&jobs);
        const auto revision = session.WorldRevision();
        EXPECT_FALSE(session.AdoptPreparedWorld(creation));
        EXPECT_EQ(session.GetWorldOpenError(), "Saved-world validation cancelled.");
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_EQ(session.GetWorldSystem(), nullptr);
        EXPECT_EQ(DiskBytes(root), before);

        ASSERT_TRUE(session.CreateWorld("Retained", "1337", "default"));
        const auto id = session.GetMetadata().worldId;
        auto* world = session.GetWorldSystem();
        world->SetWaterSimWindowCursor(19);
        const auto live_revision = session.WorldRevision();
        const auto saved_bytes = DiskBytes(root);
        for (const bool create : {false, true}) {
            auto cancelled = create ? GameSession::PrepareWorldCreation(
                                          options,
                                          "Cancelled",
                                          "0",
                                          "default",
                                          nullptr,
                                          Luminumbra::world::TerrainPresetUse::NewWorld,
                                          {},
                                          stop.get_token())
                                    : GameSession::PrepareWorldLoad(options, id, stop.get_token());
            EXPECT_FALSE(session.AdoptPreparedWorld(cancelled));
            EXPECT_EQ(session.GetWorldSystem(), world);
            EXPECT_EQ(session.WorldRevision(), live_revision);
            EXPECT_EQ(world->GetWaterSimWindowCursor(), 19u);
            EXPECT_EQ(DiskBytes(root), saved_bytes);
        }
        std::stop_source late_cancel;
        auto loaded = GameSession::PrepareWorldLoad(options, id, late_cancel.get_token());
        ASSERT_TRUE(GameSession::WorldPreparationError(*loaded).empty());
        late_cancel.request_stop();
        EXPECT_FALSE(session.AdoptPreparedWorld(loaded));
        EXPECT_EQ(session.GetWorldSystem(), world);
        EXPECT_EQ(session.WorldRevision(), live_revision);
        EXPECT_EQ(world->GetWaterSimWindowCursor(), 19u);
        EXPECT_EQ(DiskBytes(root), saved_bytes);

        auto state_options = session.CaptureWorldPreparationOptions();
        auto initial_state =
            GameSession::PrepareWorldState(state_options, session.GetWorldSaveDir());
        ASSERT_TRUE(GameSession::WorldPreparationError(*initial_state).empty());
        ASSERT_TRUE(session.AdoptPreparedWorld(initial_state));
        EXPECT_EQ(session.GetWorldSystem(), world);
        EXPECT_EQ(session.WorldRevision(), live_revision);
        auto stale_state = GameSession::PrepareWorldState(state_options, session.GetWorldSaveDir());
        auto valid = GameSession::PrepareWorldLoad(state_options, id);
        ASSERT_TRUE(session.AdoptPreparedWorld(valid)) << session.GetWorldOpenError();
        const auto adopted_revision = session.WorldRevision();
        EXPECT_FALSE(session.AdoptPreparedWorld(valid));
        EXPECT_EQ(session.WorldRevision(), adopted_revision);
        EXPECT_FALSE(session.AdoptPreparedWorld({}));
        EXPECT_FALSE(session.AdoptPreparedWorld(stale_state));
        EXPECT_EQ(session.GetWorldOpenError(),
                  "World preparation no longer matches session configuration.");
        EXPECT_EQ(session.WorldRevision(), adopted_revision);
    }
    jobs.shutdown();
}

struct CancelPreparationRead {
    std::stop_source stop;
    std::size_t opens = 0;
    std::size_t cancel_at = 0;
    static CancelPreparationRead*& Active() {
        static CancelPreparationRead* active = nullptr;
        return active;
    }
    static void Read(const std::filesystem::path&, bool opening) {
        auto& state = *Active();
        if (opening && ++state.opens == state.cancel_at)
            state.stop.request_stop();
    }
    explicit CancelPreparationRead(std::size_t ordinal)
        : cancel_at(ordinal) {
        Active() = this;
        Luminumbra::Persistence::detail::set_file_read_observer_for_testing(&Read);
    }
    ~CancelPreparationRead() {
        Luminumbra::Persistence::detail::set_file_read_observer_for_testing(nullptr);
        Active() = nullptr;
    }
    CancelPreparationRead(const CancelPreparationRead&) = delete;
    CancelPreparationRead& operator=(const CancelPreparationRead&) = delete;
};

TEST_F(WorldEntryFilesystem, CancellationAtEverySavedFileReadPreservesLiveState) {
    using Luminumbra::world::GameSession;
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    {
        GameSession session;
        session.SetRootPath(Luminumbra::Filesystem::GenericUtf8PathString(root) + "/");
        session.SetJobSystem(&jobs);
        session.SetAetherStateEnabled(true);
        ASSERT_TRUE(session.CreateWorld("Saved", "1337", "default"));
        ASSERT_NE(session.GetEnergyFieldState(), nullptr);
        session.GetEnergyFieldState()->SetAnchorCell(0, 0);
        session.GetEnergyFieldState()->QueueDeposit(1, 0, 0, 0, 512);
        ASSERT_NO_FATAL_FAILURE(Luminumbra::TestSupport::ApplySnapshotTestEnergy(session, 1));
        constexpr std::size_t kSamples = static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) *
                                         (Luminumbra::CHUNK_SIZE_Y + 1) *
                                         (Luminumbra::CHUNK_SIZE_Z + 1);
        for (int x = 0; x < 2; ++x) {
            auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(x, 0, 0));
            chunk->sdf_data.assign(kSamples, -1.0f);
            chunk->mark_voxel_data_dirty();
            ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
        }
        ASSERT_TRUE(session.SaveWorld());
        const auto energy_before = session.GetEnergyFieldState()->CanonicalBytes();
        const auto id = session.GetMetadata().worldId;
        const auto options = session.CaptureWorldPreparationOptions();
        const auto save_directory = session.GetWorldSaveDir();
        const auto before = DiskBytes(root);
        const auto revision = session.WorldRevision();
        auto* world = session.GetWorldSystem();
        world->SetWaterSimWindowCursor(19);
        for (const bool state_only : {false, true}) {
            std::size_t reads = 0;
            const auto prepare = [&](const std::stop_token& token) {
                return state_only ? GameSession::PrepareWorldState(options, save_directory, token)
                                  : GameSession::PrepareWorldLoad(options, id, token);
            };
            {
                CancelPreparationRead observe(0);
                auto prepared = prepare({});
                ASSERT_TRUE(GameSession::WorldPreparationError(*prepared).empty());
                reads = observe.opens;
            }
            ASSERT_GT(reads, 0u);
            // Fixed tiny fixture; cover each actual read, including repeated catalog
            // validation and final staged state reads, without relying on timing.
            ASSERT_LT(reads, 64u);
            for (std::size_t ordinal = 1; ordinal <= reads; ++ordinal) {
                SCOPED_TRACE(ordinal);
                CancelPreparationRead cancel(ordinal);
                std::shared_ptr<GameSession::WorldPreparation> prepared;
                std::jthread worker([&] { prepared = prepare(cancel.stop.get_token()); });
                worker.join();
                EXPECT_TRUE(cancel.stop.stop_requested());
                EXPECT_EQ(cancel.opens, ordinal); // Cancellation must stop further file work.
                EXPECT_EQ(GameSession::WorldPreparationError(*prepared),
                          "Saved-world validation cancelled.");
                EXPECT_FALSE(session.AdoptPreparedWorld(prepared));
                EXPECT_EQ(session.WorldRevision(), revision);
                EXPECT_EQ(session.GetWorldSystem(), world);
                EXPECT_EQ(world->GetWaterSimWindowCursor(), 19u);
                EXPECT_EQ(session.GetEnergyFieldState()->CanonicalBytes(), energy_before);
                EXPECT_EQ(DiskBytes(root), before);
            }
        }
    }
    jobs.shutdown();
}

TEST_F(WorldEntryFilesystem, PreparedRefusalsRetainDiagnosticsAndLiveState) {
    using Luminumbra::world::GameSession;
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    {
        GameSession session;
        session.SetRootPath(Luminumbra::Filesystem::GenericUtf8PathString(root) + "/");
        session.SetJobSystem(&jobs);
        ASSERT_TRUE(session.CreateWorld("Retained", "1337", "default"));
        const auto id = session.GetMetadata().worldId;
        const auto options = session.CaptureWorldPreparationOptions();
        const auto revision = session.WorldRevision();
        auto* world = session.GetWorldSystem();
        auto empty_state = GameSession::PrepareWorldState(options, {});
        EXPECT_EQ(GameSession::WorldPreparationError(*empty_state),
                  "World state directory is empty.");
        EXPECT_FALSE(session.AdoptPreparedWorld(empty_state));
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_EQ(session.GetWorldSystem(), world);
        const auto metadata = session.GetWorldSaveDir() / "world_info.json";
        const auto original = Read(metadata);
        for (const auto& bytes : {std::string("{"), std::string("{\"container_version\":999}")}) {
            Write(metadata, bytes);
            const auto before = DiskBytes(root);
            auto prepared = GameSession::PrepareWorldLoad(options, id);
            const auto error = GameSession::WorldPreparationError(*prepared);
            EXPECT_FALSE(error.empty());
            EXPECT_FALSE(session.AdoptPreparedWorld(prepared));
            EXPECT_EQ(session.GetWorldOpenError(), error);
            EXPECT_EQ(session.WorldRevision(), revision);
            EXPECT_EQ(session.GetWorldSystem(), world);
            EXPECT_EQ(DiskBytes(root), before);
        }
        std::filesystem::remove(metadata);
        std::filesystem::create_directory(metadata);
        auto unreadable = GameSession::PrepareWorldLoad(options, id);
        EXPECT_FALSE(GameSession::WorldPreparationError(*unreadable).empty());
        EXPECT_FALSE(session.AdoptPreparedWorld(unreadable));
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_EQ(session.GetWorldSystem(), world);
        EXPECT_TRUE(std::filesystem::is_directory(metadata));
        std::filesystem::remove(metadata);
        Write(metadata, original);
        for (const bool create : {false, true}) {
            auto prepared = create ? GameSession::PrepareWorldCreation(
                                         options, "No jobs", "1337", "default", nullptr)
                                   : GameSession::PrepareWorldLoad(options, id);
            ASSERT_TRUE(GameSession::WorldPreparationError(*prepared).empty());
            session.SetJobSystem(nullptr);
            EXPECT_FALSE(session.AdoptPreparedWorld(prepared));
            EXPECT_EQ(session.GetWorldOpenError(),
                      create ? "JobSystem not set before creating world."
                             : "JobSystem not set before loading world.");
            session.SetJobSystem(&jobs);
            EXPECT_EQ(session.WorldRevision(), revision);
            EXPECT_EQ(session.GetWorldSystem(), world);
        }
        auto mismatched_options = options;
        mismatched_options.active_regions = false;
        auto mismatched = GameSession::PrepareWorldCreation(
            mismatched_options, "Refused", "1337", "default", nullptr);
        ASSERT_TRUE(GameSession::WorldPreparationError(*mismatched).empty());
        const auto before = DiskBytes(root);
        EXPECT_FALSE(session.AdoptPreparedWorld(mismatched));
        EXPECT_EQ(session.GetWorldOpenError(),
                  "World preparation no longer matches session configuration.");
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_EQ(session.GetWorldSystem(), world);
        EXPECT_EQ(DiskBytes(root), before);
        auto previous_root =
            GameSession::PrepareWorldCreation(options, "Previous root", "1337", "default", nullptr);
        ASSERT_TRUE(GameSession::WorldPreparationError(*previous_root).empty());
        session.SetSaveRootPath(root / "changed-root");
        EXPECT_FALSE(session.AdoptPreparedWorld(previous_root));
        EXPECT_EQ(session.GetWorldOpenError(),
                  "World preparation no longer matches session configuration.");
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_EQ(session.GetWorldSystem(), world);
        EXPECT_EQ(DiskBytes(root), before);
        session.SetSaveRootPath(options.configured_save_root);
        auto missing = GameSession::PrepareWorldLoad(options, "missing-world");
        EXPECT_FALSE(GameSession::WorldPreparationError(*missing).empty());
        EXPECT_FALSE(session.AdoptPreparedWorld(missing));
        auto unavailable = options;
        unavailable.job_system_available = false;
        auto refused =
            GameSession::PrepareWorldCreation(unavailable, "Refused", "1337", "default", nullptr);
        EXPECT_EQ(GameSession::WorldPreparationError(*refused),
                  "JobSystem not set before creating world.");
        EXPECT_FALSE(session.AdoptPreparedWorld(refused));
    }
    jobs.shutdown();
}

TEST_F(WorldEntryFilesystem, CreatesWorldWithActiveRegionsAndFullArtifactJournal) {
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    CreatedWorldArtifacts artifacts;
    std::filesystem::path save;
    {
        Luminumbra::world::GameSession session;
        session.SetRootPath(root.generic_string() + "/");
        session.SetJobSystem(&jobs);
        ASSERT_TRUE(session.ActiveRegionsEnabled());
        ASSERT_TRUE(session.CreateWorld("New world", "1337", "default", nullptr, artifacts))
            << session.GetWorldOpenError();
        save = root / "worlds/saves" / session.GetMetadata().worldId;
        const auto bytes = DiskBytes(save);
        EXPECT_EQ(bytes.size(), 8u);
        EXPECT_TRUE(bytes.contains("chunks/region/plant-entities.json"));
        EXPECT_TRUE(bytes.contains("preset.json"));
        EXPECT_TRUE(bytes.contains("world_info.json"));
        EXPECT_TRUE(bytes.contains("chunks"));
        EXPECT_TRUE(bytes.contains("chunks/region"));
        EXPECT_TRUE(bytes.contains("chunks/region/active-regions.arl"));
        EXPECT_TRUE(bytes.contains("chunks/region/snapshot.json"));
        EXPECT_TRUE(bytes.contains("chunks/region/world-manifest.json"));
        EXPECT_FALSE(Luminumbra::Persistence::journal_pending(save));
    }
    jobs.shutdown();
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, UnicodeSaveRootCreatesAndReloadsTheExactPresetAndSave) {
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    CreatedWorldArtifacts artifacts;
    {
        Luminumbra::world::GameSession session;
        session.SetRootPath(root.generic_string() + "/");
        const auto save_root = root / std::filesystem::path(u8"世界-é");
        session.SetSaveRootPath(save_root);
        session.SetJobSystem(&jobs);
        ASSERT_TRUE(session.CreateWorld("New world", "1337", "default", nullptr, artifacts))
            << session.GetWorldOpenError();
        const auto id = session.GetMetadata().worldId;
        const auto preset = session.PresetContentHash();
        const auto save = save_root / "worlds/saves" / id;
        const auto before = DiskBytes(save);
        ASSERT_EQ(before.size(), 8u);
        ASSERT_TRUE(before.contains("chunks/region/plant-entities.json"));
        ASSERT_TRUE(before.contains("chunks/region/snapshot.json"));
        ASSERT_TRUE(before.contains("chunks/region/world-manifest.json"));
        ASSERT_FALSE(preset.empty());
        artifacts.release();
        ASSERT_TRUE(session.LoadWorld(id)) << session.GetWorldOpenError();
        EXPECT_EQ(session.PresetContentHash(), preset);
        EXPECT_EQ(session.GetSaveRootPath(), save_root);
        EXPECT_EQ(session.GetMetadata().worldId, id);
        EXPECT_EQ(DiskBytes(save), before);
    }
    jobs.shutdown();
}

TEST_F(WorldEntryFilesystem, JournalMetadataNormalizesCalendarsAndPreservesWaterCursor) {
    using Luminumbra::Persistence::WorldSaveService;
    using Luminumbra::world::WorldCalendar;
    using Luminumbra::world::WorldClock;
    for (const bool active_regions : {false, true}) {
        SCOPED_TRACE(active_regions);
        const auto save = root / (active_regions ? "simulation-calendar" : "render-calendar");
        CreatedWorldArtifacts artifacts;
        artifacts.create_root(save);
        const WorldClock clock(0, WorldCalendar::Legacy());
        nlohmann::json metadata = {{"waterSimCursor", 65}};
        if (active_regions) {
            metadata["simulationTick"] = 0u;
            // Version 2 expressing legacy values normalizes to the legacy encoding.
            metadata["calendar"] = clock.calendar_metadata();
        } else {
            metadata["renderCalendar"] = clock.calendar_metadata();
        }
        ASSERT_TRUE(WorldSaveService::save_metadata(metadata.dump(), save, nullptr, &artifacts));
        const auto saved = nlohmann::json::parse(Read(save / "world_info.json"));
        EXPECT_EQ(saved.at("waterSimCursor"), 65u);
        auto expected = metadata;
        if (active_regions)
            clock.write_metadata(expected);
        EXPECT_EQ(saved, expected);
        EXPECT_EQ(Read(save / "world_info.json"), expected.dump(4) + "\n");
        EXPECT_TRUE(artifacts.rollback().empty());
        EXPECT_FALSE(std::filesystem::exists(save));
    }
}

TEST_F(WorldEntryFilesystem, JournalEntryReloadAndExportRetainCalendarAndWaterCursor) {
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    for (const bool active_regions : {false, true}) {
        SCOPED_TRACE(active_regions);
        Luminumbra::world::GameSession session;
        session.SetRootPath(Luminumbra::Filesystem::GenericUtf8PathString(root) + "/");
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(active_regions);
        CreatedWorldArtifacts artifacts;
        ASSERT_TRUE(session.CreateWorld("Cursor world", "1337", "default", nullptr, artifacts))
            << session.GetWorldOpenError();
        artifacts.release();
        ASSERT_TRUE(session.LoadWorldState());
        const auto calendar = session.GetRenderCalendar();
        session.GetWorldSystem()->SetWaterSimWindowCursor(65);
        ASSERT_TRUE(session.SaveWorld());
        const auto id = session.GetMetadata().worldId;
        ASSERT_TRUE(session.LoadWorld(id)) << session.GetWorldOpenError();
        EXPECT_EQ(session.GetRenderCalendar(), calendar);
        EXPECT_EQ(session.GetWorldSystem()->GetWaterSimWindowCursor(), 65u);
        ASSERT_TRUE(session.LoadWorldFrom(id, root)) << session.GetWorldOpenError();
        EXPECT_EQ(session.GetRenderCalendar(), calendar);
        EXPECT_EQ(session.GetWorldSystem()->GetWaterSimWindowCursor(), 65u);
        const auto exported = root / (active_regions ? "active-export" : "render-export");
        ASSERT_TRUE(session.SaveWorldStateTo(exported, nullptr, true));
        session.GetWorldSystem()->SetWaterSimWindowCursor(19);
        ASSERT_TRUE(session.LoadWorldStateFrom(exported)) << session.GetWorldOpenError();
        EXPECT_EQ(session.GetRenderCalendar(), calendar);
        EXPECT_EQ(session.GetWorldSystem()->GetWaterSimWindowCursor(), 65u);
    }
    jobs.shutdown();
}

TEST_F(WorldEntryFilesystem, StagedReadRefusalKeepsCandidateOpensLiveAndTearsDownSnapshotRead) {
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    std::string id;
    std::filesystem::path save;
    {
        Luminumbra::world::GameSession source;
        source.SetRootPath(Luminumbra::Filesystem::GenericUtf8PathString(root) + "/");
        source.SetJobSystem(&jobs);
        ASSERT_TRUE(source.CreateWorld("Default scheduler", "1337", "default"));
        id = source.GetMetadata().worldId;
        save = source.GetWorldSaveDir();
    }
    const auto before = DiskBytes(root);
    // Catalog admission succeeds; the staged reader then refuses an explicit
    // scheduler mismatch. Exercise canonical, immutable-root and snapshot paths.
    for (unsigned path = 0; path < 3; ++path) {
        SCOPED_TRACE(path);
        Luminumbra::world::GameSession reader;
        reader.SetRootPath(Luminumbra::Filesystem::GenericUtf8PathString(root) + "/");
        reader.SetJobSystem(&jobs);
        reader.SetRegionSchedulerConfig({.work_limit = 0, .hold_ticks = 2, .reduced_shift = 1});
        ASSERT_TRUE(reader.CreateTransientWorld("Retained menu", "1337", "default"));
        const auto revision = reader.WorldRevision();
        reader.GetWorldSystem()->SetWaterSimWindowCursor(19);
        const bool loaded = path == 0   ? reader.LoadWorld(id)
                            : path == 1 ? reader.LoadWorldFrom(id, root)
                                        : reader.LoadWorldStateFrom(save);
        EXPECT_FALSE(loaded);
        EXPECT_NE(reader.GetWorldOpenError().find("persisted region scheduler differs"),
                  std::string::npos);
        // Candidate opens keep the live world when final state validation
        // refuses; only the direct snapshot read tears it down.
        if (path == 2) {
            EXPECT_NE(reader.WorldRevision(), revision);
            EXPECT_FALSE(reader.LoadWorldState());
        } else {
            EXPECT_EQ(reader.WorldRevision(), revision);
        }
        EXPECT_EQ(reader.GetWorldSystem()->GetWaterSimWindowCursor(), 19u);
        EXPECT_FALSE(reader.SaveWorld());
        EXPECT_FALSE(reader.SaveWorldState());
        EXPECT_FALSE(reader.SaveWorldStateTo(root / "refused-export", nullptr, true));
        EXPECT_EQ(DiskBytes(root), before);
    }
    jobs.shutdown();
}

TEST_F(WorldEntryFilesystem, WorldRevisionDistinguishesRefusalFromPartialReplacement) {
    InstallPresets();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    CreatedWorldArtifacts artifacts;
    {
        Luminumbra::world::GameSession session;
        session.SetRootPath(root.generic_string() + "/");
        session.SetJobSystem(&jobs);
        const auto initial = session.WorldRevision();
        ASSERT_TRUE(session.CreateTransientWorld("Menu Vista", "424242", "default"));
        const auto menu_revision = session.WorldRevision();
        EXPECT_NE(menu_revision, initial);
        const auto* menu_world = session.GetWorldSystem();
        const auto menu_spawn = session.GetMetadata().spawnPoint;
        EXPECT_FALSE(session.LoadWorld("missing-world"));
        EXPECT_EQ(session.WorldRevision(), menu_revision);
        EXPECT_EQ(session.GetWorldSystem(), menu_world);
        EXPECT_EQ(session.GetMetadata().spawnPoint, menu_spawn);
        EXPECT_FALSE(session.CreateWorld("Refused", "1337", "../default"));
        EXPECT_EQ(session.WorldRevision(), menu_revision);
        EXPECT_EQ(session.GetWorldSystem(), menu_world);

        // A false return does not imply that the menu world survived: metadata
        // publication happens after the old world has been released.
        Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
            [] { return false; });
        const bool created =
            session.CreateWorld("Interrupted", "1337", "default", nullptr, artifacts);
        Luminumbra::Persistence::WorldSaveService::set_before_active_regions_replace_for_testing(
            nullptr);
        EXPECT_FALSE(created);
        EXPECT_NE(session.WorldRevision(), menu_revision);
        EXPECT_EQ(session.GetMetadata().name, "Interrupted");
    }
    jobs.shutdown();
    EXPECT_TRUE(artifacts.rollback().empty());
}

TEST_F(WorldEntryFilesystem, CancelAfterOpenWorldRemovesPublishedCreationArtifacts) {
    WorldEntry<Request> entry;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    std::filesystem::create_directory(root / "existing-world");
    Write(root / "existing-world/world_info.json", "existing metadata\n");
    unsigned stages = 0;
    auto run = [&](WorldEntryStage stage, const Request&) {
        ++stages;
        if (stage == WorldEntryStage::OpenWorld)
            Publish(artifacts, save);
        return WorldEntryResult::Complete;
    };
    auto drain = [&] {
        EXPECT_TRUE(artifacts.rollback().empty());
        return WorldEntryResult::Complete;
    };
    ASSERT_TRUE(entry.request(Request{.identity = "created-world", .lifetime = {}}));
    entry.loading_painted();
    for (unsigned index = 0; index < 3; ++index)
        entry.advance(run, drain);
    ASSERT_EQ(entry.stage(), WorldEntryStage::RestoreState);
    ASSERT_EQ(Read(save / "preset.json"), "preset bytes\n");
    ASSERT_EQ(Read(save / "world_info.json"), "metadata bytes\n");
    ASSERT_EQ(Read(save / "chunks/region/active-regions.arl"), "ledger bytes\n");
    entry.cancel_input(true);
    entry.cancel_input(false);
    entry.advance(run, drain);
    EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
    EXPECT_EQ(stages, 3u);
    EXPECT_FALSE(std::filesystem::exists(save));
    EXPECT_EQ(Read(root / "existing-world/world_info.json"), "existing metadata\n");
    EXPECT_TRUE(artifacts.rollback().empty()); // Cleanup is idempotent.
}

TEST_F(WorldEntryFilesystem, LoadCancelLeavesExistingSaveUntouched) {
    using Luminumbra::Persistence::WorldSaveService;
    const Luminumbra::Persistence::SyntheticSaveSpec spec{
        .seed = 1337,
        .chunk_count = 1,
        .edit_count = 1,
        .payload = Luminumbra::Persistence::FixturePayload::Flat,
        .world_id = "existing-world",
        .world_name = "Existing world",
        .preset_source =
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json"};
    const auto fixture = Luminumbra::Persistence::WriteSyntheticSave(spec, root);
    ASSERT_TRUE(fixture.ok) << fixture.error;
    const auto& save = fixture.save_dir;
    auto metadata = nlohmann::json::parse(Read(save / "world_info.json"));
    Luminumbra::world::WorldClock clock;
    clock.write_metadata(metadata);
    Luminumbra::world::ActiveRegionLedger ledger;
    ASSERT_TRUE(ledger.try_set_local_anchor(Luminumbra::Vec3(0.0f, 100.0f, 0.0f)));
    ASSERT_TRUE(WorldSaveService::save_metadata_and_active_regions(metadata.dump(), ledger, save));
    const auto before = DiskBytes(save);
    ASSERT_TRUE(before.contains("preset.json"));
    ASSERT_TRUE(before.contains("world_info.json"));
    ASSERT_TRUE(before.contains("chunks/region/active-regions.arl"));

    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    session->SetRootPath(root.generic_string() + "/");
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WorldEntry<Request> entry;
    CreatedWorldArtifacts artifacts; // Loading never claims creation artifacts.
    unsigned stages = 0;
    auto run = [&](WorldEntryStage stage, const Request& request) {
        ++stages;
        if (stage == WorldEntryStage::OpenWorld) {
            const bool loaded = session->LoadWorld(request.identity);
            EXPECT_TRUE(loaded) << session->GetWorldOpenError();
            if (!loaded)
                return WorldEntryResult::Failed;
        }
        return WorldEntryResult::Complete;
    };
    auto drain = [&] {
        session.reset(); // Real session teardown drains readers before rollback.
        EXPECT_TRUE(artifacts.rollback().empty());
        return WorldEntryResult::Complete;
    };
    ASSERT_TRUE(entry.request(Request{.identity = spec.world_id, .lifetime = {}}));
    entry.loading_painted();
    for (unsigned index = 0; index < 3; ++index)
        entry.advance(run, drain);
    ASSERT_EQ(entry.stage(), WorldEntryStage::RestoreState);
    ASSERT_EQ(session->GetLastLoadedChunkCount(), 1u);
    EXPECT_EQ(session->GetMetadata().worldId, spec.world_id);
    EXPECT_EQ(DiskBytes(save), before);
    entry.cancel_input(true);
    entry.cancel_input(false);
    entry.advance(run, drain);
    EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
    EXPECT_EQ(stages, 3u);
    EXPECT_EQ(session, nullptr);
    jobs.shutdown();
    EXPECT_EQ(DiskBytes(save), before);
}

TEST_F(WorldEntryFilesystem, CancelRollsBackRealMetadataAndActiveRegionWriters) {
    WorldEntry<Request> entry;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    auto run = [&](WorldEntryStage stage, const Request&) {
        if (stage == WorldEntryStage::OpenWorld) {
            artifacts.create_root(save);
            artifacts.write_file(save / "preset.json", "preset bytes\n");
            Luminumbra::world::WorldClock clock;
            Luminumbra::world::ActiveRegionLedger ledger;
            EXPECT_TRUE(ledger.try_set_local_anchor(Luminumbra::Vec3(0.0f, 100.0f, 0.0f)));
            nlohmann::json metadata = {
                {"container_version", Luminumbra::Persistence::WorldSaveService::kContainerVersion},
                {"terrainGenerationRevision", 1},
                {"authorityRulesRevision", 27},
                {"spawnPoint", {{"x", 0.0f}, {"y", 100.0f}, {"z", 0.0f}}}};
            clock.write_metadata(metadata);
            std::vector<std::string> errors;
            EXPECT_TRUE(Luminumbra::Persistence::WorldSaveService::save_metadata_and_active_regions(
                metadata.dump() + "\n", ledger, save, &errors, &artifacts));
            EXPECT_TRUE(errors.empty()) << (errors.empty() ? "" : errors.front());
        }
        return WorldEntryResult::Complete;
    };
    auto drain = [&] {
        EXPECT_TRUE(artifacts.rollback().empty());
        return WorldEntryResult::Complete;
    };
    ASSERT_TRUE(entry.request(Request{.identity = "created-world", .lifetime = {}}));
    entry.loading_painted();
    for (unsigned index = 0; index < 3; ++index)
        entry.advance(run, drain);
    ASSERT_TRUE(std::filesystem::is_regular_file(save / "world_info.json"));
    ASSERT_TRUE(std::filesystem::is_regular_file(save / "chunks/region/active-regions.arl"));
    entry.cancel_input(true);
    entry.cancel_input(false);
    entry.advance(run, drain);
    EXPECT_EQ(entry.state(), WorldEntryState::Cancelled);
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, RollbackRefusesUntrackedArtifactsBeforeDeletingAnyOwnedFile) {
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    Publish(artifacts, save);
    const auto foreign = save / "chunks/region/foreign.bin";
    Write(foreign, "untracked bytes\n");
    const auto error = artifacts.rollback();
    EXPECT_NE(error.find("Untracked world artifact"), std::string::npos);
    EXPECT_EQ(Read(foreign), "untracked bytes\n");
    EXPECT_EQ(Read(save / "preset.json"), "preset bytes\n");
    EXPECT_EQ(Read(save / "world_info.json"), "metadata bytes\n");
    EXPECT_EQ(Read(save / "chunks/region/active-regions.arl"), "ledger bytes\n");
    EXPECT_TRUE(std::filesystem::remove(foreign));
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, ReplacedRootWithSameSaveLayoutSurvivesRollback) {
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    Publish(artifacts, save);
    const auto existing = root / "existing-world";
    CreatedWorldArtifacts existing_artifacts;
    Publish(existing_artifacts, existing);
    existing_artifacts.release();
    Write(existing / "world_info.json", "existing save metadata\n");
    const auto before = DiskBytes(existing);
    const auto created_before = DiskBytes(save);
    const auto moved = root / "moved-creation";
    std::filesystem::rename(save, moved);
    std::filesystem::rename(existing, save);
    EXPECT_NE(artifacts.rollback().find("changed identity"), std::string::npos);
    EXPECT_EQ(DiskBytes(save), before);
    EXPECT_EQ(DiskBytes(moved), created_before);
}

TEST_F(WorldEntryFilesystem, DurableWriterPinsAllowAncestorRenameAndRollbackRetry) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    artifacts.create_directory(save / "chunks");
    artifacts.create_directory(save / "chunks/region");
    std::vector<std::string> errors;
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        save / "preset.json", "preset bytes\n", &errors, &artifacts));
    ASSERT_TRUE(
        WorldSaveService::write_file_durably(save / "world_info.json", "", &errors, &artifacts));
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        save / "chunks/region/active-regions.arl", "ledger bytes\n", &errors, &artifacts));
    ASSERT_TRUE(errors.empty());
    const auto before = DiskBytes(save);
    const auto moved = root / "moved-creation";
    std::filesystem::rename(save, moved);
    ASSERT_TRUE(std::filesystem::create_directory(save));
    EXPECT_NE(artifacts.rollback().find("changed identity"), std::string::npos);
    EXPECT_EQ(DiskBytes(moved), before);
    ASSERT_TRUE(std::filesystem::remove(save));
    std::filesystem::rename(moved, save);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, UncreatedFileReservationDoesNotClaimLaterFile) {
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    const auto file = save / "preset.json";
    artifacts.reserve_file(file);
    Write(file, "existing file created by another writer\n");
    EXPECT_NE(artifacts.rollback().find("changed identity"), std::string::npos);
    EXPECT_EQ(Read(file), "existing file created by another writer\n");
}

TEST_F(WorldEntryFilesystem, DurablePresetWriterPublishesOwnedFileAndRollsBack) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    std::vector<std::string> errors;
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        save / "preset.json", "preset bytes\n", &errors, &artifacts));
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(Read(save / "preset.json"), "preset bytes\n");
    EXPECT_EQ(DiskBytes(save).size(), 1u);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, UnicodeNativePublicationRetainsEveryWriterAndRollbackIdentity) {
    using Luminumbra::Filesystem::PathFromUtf8;
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / std::filesystem::path(u8"世界-é");
    artifacts.create_root(save);
    artifacts.create_directory(save / "chunks");
    artifacts.create_directory(save / "chunks/region");
    const std::array<std::filesystem::path, 3> names{std::filesystem::path(u8"预设.json"),
                                                     "world_info.json",
                                                     "chunks/region/active-regions.arl"};
    std::vector<std::string> errors;
    for (const auto& name : names) {
        // Exercise generic caller spelling as well as native UTF-16 names.
        const auto path = PathFromUtf8(Luminumbra::Filesystem::GenericUtf8PathString(save / name));
        ASSERT_TRUE(
            WorldSaveService::write_file_durably(path, "owned bytes\n", &errors, &artifacts));
        EXPECT_EQ(Read(path), "owned bytes\n");
    }
    EXPECT_TRUE(errors.empty());
    const auto before = DiskBytes(save);
    EXPECT_EQ(before.size(), 5u);
    const auto foreign = save / std::filesystem::path(u8"未知.bin");
    Write(foreign, "protected bytes\n");
    EXPECT_NE(artifacts.rollback().find("Untracked world artifact"), std::string::npos);
    EXPECT_EQ(Read(foreign), "protected bytes\n");
    ASSERT_TRUE(std::filesystem::remove(foreign));
    const auto moved = root / std::filesystem::path(u8"移动世界");
    std::filesystem::rename(save, moved);
    ASSERT_TRUE(std::filesystem::create_directory(save));
    EXPECT_NE(artifacts.rollback().find("changed identity"), std::string::npos);
    EXPECT_EQ(DiskBytes(moved), before);
    ASSERT_TRUE(std::filesystem::remove(save));
    std::filesystem::rename(moved, save);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, UnicodeDurableWriterFailureReportsThePathAndRetainsOwnedStage) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / std::filesystem::path(u8"世界-é");
    const auto file = save / std::filesystem::path(u8"预设.json");
    artifacts.create_root(save);
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    struct ResetInterruption {
        ~ResetInterruption() {
            WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
        }
    } reset;
    std::vector<std::string> errors;
    EXPECT_FALSE(WorldSaveService::write_file_durably(file, "owned bytes\n", &errors, &artifacts));
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors.front().find(Luminumbra::Filesystem::GenericUtf8PathString(file)),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(file));
    const auto stages = DiskBytes(save);
    ASSERT_EQ(stages.size(), 1u);
    EXPECT_EQ(stages.begin()->second, "owned bytes\n");
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, ManifestAllowancePreservesOriginalArtifactExhaustion) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "manifest-budget";
    artifacts.create_root(save);
    artifacts.create_directory(save / "chunks");
    artifacts.create_directory(save / "chunks/region");
    for (unsigned index = 0; index < 8; ++index)
        artifacts.write_file(save / ("owned-" + std::to_string(index)), "owned");
    EXPECT_THROW(artifacts.write_file(save / "overflow", "unadmitted"), std::runtime_error);
    EXPECT_FALSE(std::filesystem::exists(save / "overflow"));
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        WorldSaveService::world_manifest_path(save), "manifest", nullptr, &artifacts));
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        WorldSaveService::plant_entities_path(save), "roster", nullptr, &artifacts));
    EXPECT_THROW(artifacts.reserve_file(save / "plant-entities.json.tmp.extra"),
                 std::runtime_error);
    EXPECT_THROW(artifacts.reserve_file(save / "world-manifest.json.tmp.extra"),
                 std::runtime_error);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, FailedFinalLedgerReservationRollsBackEveryOwnedArtifact) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    std::vector<std::string> errors;
    ASSERT_TRUE(WorldSaveService::write_file_durably(
        save / "preset.json", "preset bytes\n", &errors, &artifacts));
    // Consume three slots with owned partial files so the final ledger temporary
    // reservation exhausts the journal, after metadata and both directories exist.
    artifacts.write_file(save / "partial.bin", "partial bytes\n");
    artifacts.write_file(save / "partial-second.bin", "partial bytes\n");
    artifacts.write_file(save / "partial-third.bin", "partial bytes\n");
    const Luminumbra::world::WorldClock clock;
    Luminumbra::world::ActiveRegionLedger ledger;
    ASSERT_TRUE(ledger.try_set_local_anchor(Luminumbra::Vec3(0.0f, 100.0f, 0.0f)));
    nlohmann::json metadata = {{"container_version", WorldSaveService::kContainerVersion},
                               {"terrainGenerationRevision", 1},
                               {"authorityRulesRevision", 27},
                               {"spawnPoint", {{"x", 0.0f}, {"y", 100.0f}, {"z", 0.0f}}}};
    clock.write_metadata(metadata);
    EXPECT_FALSE(WorldSaveService::save_metadata_and_active_regions(
        metadata.dump() + "\n", ledger, save, &errors, &artifacts));
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_EQ(errors.front(),
              "Cannot save active-region ledger: Invalid world artifact journal capacity.");
    EXPECT_EQ(Read(save / "preset.json"), "preset bytes\n");
    EXPECT_EQ(Read(save / "partial.bin"), "partial bytes\n");
    EXPECT_EQ(Read(save / "partial-second.bin"), "partial bytes\n");
    EXPECT_EQ(Read(save / "partial-third.bin"), "partial bytes\n");
    EXPECT_TRUE(std::filesystem::is_regular_file(save / "world_info.json"));
    EXPECT_TRUE(std::filesystem::is_directory(save / "chunks/region"));
    EXPECT_FALSE(std::filesystem::exists(save / "chunks/region/active-regions.arl"));
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
    EXPECT_TRUE(artifacts.rollback().empty());
}

TEST_F(WorldEntryFilesystem, InterruptedDurablePresetWriterRetainsOwnedTemporaryFile) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    struct ResetInterruption {
        ~ResetInterruption() {
            WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
        }
    } reset;
    std::vector<std::string> errors;
    EXPECT_FALSE(WorldSaveService::write_file_durably(
        save / "preset.json", "preset bytes\n", &errors, &artifacts));
    EXPECT_FALSE(errors.empty());
    EXPECT_FALSE(std::filesystem::exists(save / "preset.json"));
    const auto bytes = DiskBytes(save);
    ASSERT_EQ(bytes.size(), 1u);
    EXPECT_TRUE(bytes.begin()->first.starts_with("preset.json.tmp."));
    EXPECT_EQ(bytes.begin()->second, "preset bytes\n");
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, DurablePresetWriterRefusesExistingDestination) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    Write(save / "preset.json", "existing preset\n");
    EXPECT_THROW(WorldSaveService::write_file_durably(
                     save / "preset.json", "new preset\n", nullptr, &artifacts),
                 std::runtime_error);
    EXPECT_EQ(Read(save / "preset.json"), "existing preset\n");
    EXPECT_FALSE(artifacts.rollback().empty());
    EXPECT_EQ(Read(save / "preset.json"), "existing preset\n");
}

TEST_F(WorldEntryFilesystem, InterruptedMetadataWriterRetainsOwnedTemporaryFileUntilRollback) {
    using Luminumbra::Persistence::WorldSaveService;
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    artifacts.write_file(save / "preset.json", "preset bytes\n");
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    // The writer consumes the interruption before returning; always clear it
    // on exceptional exits as well so later tests see the default writer.
    struct ResetInterruption {
        ~ResetInterruption() {
            WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
        }
    } reset;
    std::vector<std::string> errors;
    EXPECT_FALSE(WorldSaveService::save_metadata("metadata bytes\n", save, &errors, &artifacts));
    ASSERT_FALSE(errors.empty());
    EXPECT_EQ(errors.front(), "interrupted before metadata replacement");
    EXPECT_FALSE(std::filesystem::exists(save / "world_info.json"));
    const auto bytes = DiskBytes(save);
    ASSERT_EQ(bytes.size(), 2u); // Preset plus the unpublished temporary file.
    unsigned temporary_files = 0;
    for (const auto& [name, contents] : bytes) {
        if (name.starts_with("world_info.json.tmp.")) {
            ++temporary_files;
            EXPECT_EQ(contents, "metadata bytes\n");
        }
    }
    EXPECT_EQ(temporary_files, 1u);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_FALSE(std::filesystem::exists(save));
}

TEST_F(WorldEntryFilesystem, SameTypeFileReplacementSurvivesRollback) {
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    Publish(artifacts, save);
    const auto metadata = save / "world_info.json";
    // Keep the original inode allocated, including on filesystems that eagerly reuse IDs.
    const auto moved = root / "original-metadata";
    std::filesystem::rename(metadata, moved);
    const auto replacement = root / "existing-metadata";
    Write(replacement, "existing metadata replacement\n");
    std::filesystem::rename(replacement, metadata);
    const auto before = DiskBytes(save);
    EXPECT_NE(artifacts.rollback().find("changed identity"), std::string::npos);
    EXPECT_EQ(DiskBytes(save), before);
    EXPECT_EQ(Read(moved), "metadata bytes\n");
    EXPECT_EQ(Read(metadata), "existing metadata replacement\n");
}

TEST_F(WorldEntryFilesystem, JournalRefusesExistingSaveAndPathsOutsideOwnedDirectories) {
    const auto existing = root / "existing-world";
    std::filesystem::create_directory(existing);
    Write(existing / "world_info.json", "existing metadata\n");
    CreatedWorldArtifacts refused;
    EXPECT_THROW(refused.create_root(existing), std::runtime_error);
    EXPECT_TRUE(refused.rollback().empty());
    EXPECT_EQ(Read(existing / "world_info.json"), "existing metadata\n");

    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    EXPECT_THROW(artifacts.reserve_file(save / "../outside.bin"), std::runtime_error);
    EXPECT_THROW(artifacts.reserve_file(existing / "world_info.json"), std::runtime_error);
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_EQ(Read(existing / "world_info.json"), "existing metadata\n");
}

TEST_F(WorldEntryFilesystem, ChangedArtifactTypeRefusesRollbackAndReleaseKeepsPublishedSave) {
    CreatedWorldArtifacts artifacts;
    const auto save = root / "created-world";
    artifacts.create_root(save);
    artifacts.reserve_file(save / "preset.json");
    std::filesystem::create_directory(save / "preset.json");
    EXPECT_NE(artifacts.rollback().find("changed type"), std::string::npos);
    EXPECT_TRUE(std::filesystem::is_directory(save / "preset.json"));
    artifacts.release();
    EXPECT_TRUE(artifacts.rollback().empty());
    EXPECT_TRUE(std::filesystem::is_directory(save / "preset.json"));
}

std::string ReadSource(const std::filesystem::path& relative) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / relative);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// main() owns the real GL/UI services. Guard its wiring here while exercising
// the scheduling contract above without those services or a wall clock.
TEST(WorldEntryWiring, PresentationWaitPrecedesBothActivationsAndCapture) {
    const auto source = ReadSource("src/luminumbra_client/main_client.cpp");
    // The far land needs more baked relief than a server keeps (#2979).
    EXPECT_NE(source.find("SHIELD_WorldSystem::kClientHydroCacheRegions"), std::string::npos);
    const auto bypass_start = source.find("if (bypass_loading_ui)");
    const auto bypass_end = source.find("// Hide the main menu UI", bypass_start);
    ASSERT_NE(bypass_start, std::string::npos);
    ASSERT_NE(bypass_end, std::string::npos);
    EXPECT_EQ(source.substr(bypass_start, bypass_end - bypass_start).find("GameState::IN_GAME"),
              std::string::npos);
    EXPECT_NE(source.find("if (wait_for_world_presentation())"), std::string::npos);
    EXPECT_NE(source.find("const bool waiting = wait_for_world_presentation();"),
              std::string::npos);
    const auto preload_start = source.find("auto wait_for_world_presentation =");
    const auto preload_end = source.find("auto activate_loaded_world =", preload_start);
    ASSERT_NE(preload_start, std::string::npos);
    ASSERT_NE(preload_end, std::string::npos);
    const auto preload = source.substr(preload_start, preload_end - preload_start);
    EXPECT_EQ(preload.find("world->update("), std::string::npos);
    EXPECT_NE(preload.find("PresentInitialWaterNear("), std::string::npos);
    {
        const auto at = preload.find("PresentInitialWaterNear(");
        const auto call = preload.substr(at, preload.find(';', at) - at);
        EXPECT_NE(call.find("GetMetadata().spawnPoint"), std::string::npos);
        EXPECT_EQ(call.find("g_camera->Position"), std::string::npos);
    }
    // Water preparation never streams, so world entry must use the admission anchor (the spawn
    // point), never the camera, which may sit outside the admitted band. Captures start there
    // too and judge the camera's surroundings only when the camera is outside that band.
    // The notice for a world that opened early (#2987) may finish that same entry work.
    const auto notice_start = source.find("if (late_world_notice.pending() && world");
    const auto notice_end = source.find("late_world_notice.observe(", notice_start);
    ASSERT_NE(notice_start, std::string::npos);
    ASSERT_NE(notice_end, std::string::npos);
    std::size_t water_calls = 0;
    std::size_t notice_calls = 0;
    for (auto at = source.find("PrepareInitialWaterPresentationNear("); at != std::string::npos;
         at = source.find("PrepareInitialWaterPresentationNear(", at + 1)) {
        ++water_calls;
        const auto call = source.substr(at, source.find(';', at) - at);
        const bool notice = at >= notice_start && at < notice_end;
        notice_calls += notice;
        const bool entry = notice || (at >= preload_start && at < preload_end);
        EXPECT_NE(call.find(entry ? "GetMetadata().spawnPoint" : "center"), std::string::npos);
        EXPECT_EQ(call.find("g_camera->Position"), std::string::npos);
    }
    const auto capture_start = source.find("return timelapse_water.prepare(");
    ASSERT_NE(capture_start, std::string::npos);
    const auto capture =
        source.substr(capture_start, source.find("};", capture_start) - capture_start);
    const auto band = capture.find("CameraInSpawnBand(");
    const auto at_spawn = capture.find("prepare_band(spawn)");
    const auto at_camera = capture.find("prepare_band(g_camera->Position)");
    EXPECT_LT(band, at_spawn);
    EXPECT_LT(at_spawn, at_camera);
    EXPECT_NE(at_camera, std::string::npos);
    EXPECT_EQ(water_calls, 2u);
    EXPECT_EQ(notice_calls, 1u);
    EXPECT_EQ(preload.find("TickSimulation("), std::string::npos);
    EXPECT_NE(preload.find("ObserveWorldPresentation("), std::string::npos);
    const auto simulation_gate = source.find("const bool simulate_frame = !timelapse_held && "
                                             "!scenario_config.temporal_audit &&");
    ASSERT_NE(simulation_gate, std::string::npos);
    const auto simulation_gate_end = source.find(';', simulation_gate);
    ASSERT_NE(simulation_gate_end, std::string::npos);
    EXPECT_NE(source.substr(simulation_gate, simulation_gate_end - simulation_gate)
                  .find("Measurement::frame_simulation_enabled("),
              std::string::npos);
    EXPECT_NE(source.find("if (!presentation_ready)"), std::string::npos);
    EXPECT_EQ(source.find("kTimelapseSettleFrames"), std::string::npos);
}

TEST(WorldEntryWiring, CreateAndLoadCallbacksOnlyRecordRequests) {
    const auto source = ReadSource("src/luminumbra_client/main_client.cpp");
    const auto create = source.find("g_uiManager->SetWorldCreationCallback(");
    const auto load = source.find("g_uiManager->SetLoadWorldCallback(", create);
    const auto end = source.find("g_uiManager->SetSavedWorldList(", load);
    ASSERT_NE(create, std::string::npos);
    ASSERT_NE(load, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    for (const auto& callback :
         {source.substr(create, load - create), source.substr(load, end - load)}) {
        EXPECT_NE(callback.find("world_entry.request("), std::string::npos);
        for (const auto* heavy : {"CreateWorld(",
                                  "LoadWorld(",
                                  "LoadWorldState(",
                                  "prepare_world_entry(",
                                  "finish_world_entry(",
                                  "start_world_creation(",
                                  "start_world_load("})
            EXPECT_EQ(callback.find(heavy), std::string::npos) << heavy;
    }
    const auto loading = source.find("case GameState::WORLD_LOADING:");
    const auto present = source.find("const bool presented = window_host.present();", loading);
    const auto painted = source.find("world_entry.loading_painted();");
    const auto gate =
        source.find("if (presented && currentState == GameState::WORLD_LOADING)", present);
    ASSERT_NE(present, std::string::npos);
    ASSERT_NE(painted, std::string::npos);
    EXPECT_GT(painted, present);
    ASSERT_NE(gate, std::string::npos);
    EXPECT_LT(gate, painted);
    EXPECT_EQ(source.find(';', gate), source.find(';', painted));
    EXPECT_NE(source.find("\"Stages complete\""), std::string::npos);
    EXPECT_NE(source.find("entry_activated_this_frame ? GameState::WORLD_LOADING"),
              std::string::npos);
    const auto ui_update = source.find("g_uiManager->Update();");
    const auto report = source.find("g_uiManager->ShowMessage(world_entry_error);", ui_update);
    ASSERT_NE(report, std::string::npos);
    EXPECT_GT(report, ui_update);
    EXPECT_NE(source.find("RequestLoadDocument(\"main_menu.rml\");",
                          source.find("auto return_entry_to_menu")),
              std::string::npos);
    // Continue opens the picker through the shared screen links. Only the
    // picker's confirmation dispatches the selected ID to the host.
    const auto menu = ReadSource("data/ui/main_menu.rml");
    EXPECT_NE(menu.find(R"(<button id="load_world_btn" data-screen="world_selection.rml")"),
              std::string::npos);
    const auto ui_source = ReadSource("src/luminumbra_client/ui/Rml_UIManager.cpp");
    const auto links = ui_source.find("document->GetElementsByTagName(links, \"button\")");
    const auto target = ui_source.find("element->GetAttribute<Rml::String>(\"data-screen\"", links);
    const auto click = ui_source.find("AddClickSoundListener(element,", target);
    ASSERT_NE(ui_source.find("PushScreen(target, id);", click), std::string::npos);
    const auto confirm = ui_source.find("GetElementById(\"load_selected_btn\")");
    const auto listener = ui_source.find("AddClickSoundListener(load_button,", confirm);
    const auto guard =
        ui_source.find("m_loadWorldCallback && !m_selectedWorldId.empty()", listener);
    const auto dispatch = ui_source.find("m_loadWorldCallback(m_selectedWorldId)");
    ASSERT_NE(dispatch, std::string::npos);
    EXPECT_LT(guard, dispatch);
}
TEST(WorldEntryWiring, CleanupDrainsReadersBeforeReleasingWorldAndSuppressesIncompleteSave) {
    const auto source = ReadSource("src/luminumbra_client/main_client.cpp");
    const auto drain_start = source.find("auto drain_entry =");
    const auto drain_end = source.find("auto return_entry_to_menu =", drain_start);
    ASSERT_NE(drain_start, std::string::npos);
    ASSERT_NE(drain_end, std::string::npos);
    const auto drain = source.substr(drain_start, drain_end - drain_start);
    const auto stop_request = drain.find("entry_stop.request_stop()");
    const auto prep_poll = drain.find("entry_preparation.poll()");
    const auto worker = drain.find("jobSystem.wait(entry_cpu_job)");
    const auto readers = drain.find("prepare_world_entry()");
    const auto geometry = drain.find("renderPipeline.cancel_waterfall_adoption()");
    const auto world = drain.find("world->clear_world(");
    ASSERT_NE(stop_request, std::string::npos);
    ASSERT_NE(prep_poll, std::string::npos);
    ASSERT_NE(worker, std::string::npos);
    ASSERT_NE(readers, std::string::npos);
    ASSERT_NE(geometry, std::string::npos);
    ASSERT_NE(world, std::string::npos);
    EXPECT_LT(stop_request, prep_poll);
    EXPECT_LT(prep_poll, worker);
    EXPECT_LT(worker, readers);
    EXPECT_LT(readers, geometry);
    EXPECT_LT(geometry, world);
    EXPECT_NE(drain.find("entry_save_allowed = false;"), std::string::npos);
    const auto key_callback = source.find("glfwSetKeyCallback(");
    const auto escape = source.find("key == GLFW_KEY_ESCAPE", key_callback);
    const auto latch = source.find("entry_input->cancel_input(action == GLFW_PRESS)", escape);
    const auto forward =
        source.find("key_callback(callback_window, key, scancode, action, mods)", latch);
    ASSERT_NE(key_callback, std::string::npos);
    ASSERT_NE(escape, std::string::npos);
    ASSERT_NE(latch, std::string::npos);
    ASSERT_NE(forward, std::string::npos);
    EXPECT_LT(latch, forward);
    EXPECT_EQ(source.find("glfwGetKey(window, GLFW_KEY_ESCAPE)"), std::string::npos);
    EXPECT_NE(source.find("entry_input->cancel_input(inside && action == GLFW_PRESS)"),
              std::string::npos);
    EXPECT_NE(source.find("glfwSetWindowCloseCallback(window"), std::string::npos);
    EXPECT_NE(source.find("SetNavigationAwayCallback([&] { world_entry.cancel_input(true); })"),
              std::string::npos);
    const auto mouse_callback = source.find("glfwSetMouseButtonCallback(");
    const auto mouse_latch =
        source.find("entry_input->cancel_input(inside && action == GLFW_PRESS)", mouse_callback);
    const auto mouse_forward =
        source.find("mouse_button_callback(callback_window, button, action, mods)", mouse_latch);
    ASSERT_NE(mouse_callback, std::string::npos);
    ASSERT_NE(mouse_latch, std::string::npos);
    ASSERT_NE(mouse_forward, std::string::npos);
    EXPECT_LT(mouse_latch, mouse_forward);
    const auto callbacks = ReadSource("src/luminumbra_client/app/InputCallbacks.cpp");
    const auto mouse_start = callbacks.find("void mouse_button_callback(");
    const auto mouse_end = callbacks.find("void window_focus_callback(", mouse_start);
    ASSERT_NE(mouse_start, std::string::npos);
    ASSERT_NE(mouse_end, std::string::npos);
    const auto mouse_body = callbacks.substr(mouse_start, mouse_end - mouse_start);
    EXPECT_NE(mouse_body.find("ImGui_ImplGlfw_MouseButtonCallback(window, button, action, mods)"),
              std::string::npos);
    EXPECT_NE(mouse_body.find("Rml_UIManager::MouseButtonCallback(window, button, action, mods)"),
              std::string::npos);
    const auto rollback = drain.find("entry_artifacts.rollback()");
    ASSERT_NE(rollback, std::string::npos);
    EXPECT_LT(world, rollback);
    EXPECT_NE(drain.find("world_entry_error += rollback_error"), std::string::npos);

    // Background preparation must not clear the preloaded held-item cache.
    const auto held_preload = source.find("heldDraws.Preload(readItemModels);");
    const auto held_clear = source.find("heldDraws.Clear();", held_preload);
    ASSERT_NE(held_preload, std::string::npos);
    ASSERT_NE(held_clear, std::string::npos);
    const auto held_block = source.substr(held_preload, held_clear - held_preload);
    EXPECT_NE(held_block.find("else if (!entry_preparation.session_present())"), std::string::npos);
    EXPECT_EQ(held_block.find("else if (!gameSession)"), std::string::npos);

    // Shutdown must stop and join pending background preparation before diagnostics,
    // cancellation/rollback, saving and teardown.
    const auto shutdown_prep = source.find("if (entry_preparation.busy()) {", held_clear);
    ASSERT_NE(shutdown_prep, std::string::npos);
    const auto shutdown_prep_end = source.find('}', shutdown_prep);
    ASSERT_NE(shutdown_prep_end, std::string::npos);
    const auto prep_join_body = source.substr(shutdown_prep, shutdown_prep_end - shutdown_prep);
    const auto prep_no_save = prep_join_body.find("entry_save_allowed = false;");
    const auto prep_stop = prep_join_body.find("entry_stop.request_stop();");
    const auto prep_finish = prep_join_body.find("entry_preparation.finish();");
    ASSERT_NE(prep_no_save, std::string::npos);
    ASSERT_NE(prep_stop, std::string::npos);
    ASSERT_NE(prep_finish, std::string::npos);
    EXPECT_LT(prep_stop, prep_finish);

    const auto profile_diag = source.find("PROFILEFLY end", shutdown_prep_end);
    const auto scenario_diag = source.find("scenario_runner->onShutdown();", shutdown_prep_end);
    const auto shutdown_cancel = source.find("world_entry.cancel();", shutdown_prep_end);
    const auto shutdown_drain =
        source.find("world_entry.advance(run_entry_stage, drain_entry);", shutdown_cancel);
    const auto save_guard = source.find("if (entry_save_allowed)", shutdown_drain);
    const auto save = source.find("SaveSessionOnExit(", save_guard);
    const auto world_swap = source.find("renderPipeline.prepare_world_swap();", shutdown_drain);
    const auto teardown = source.find("startup.teardown_client(", save);
    ASSERT_NE(profile_diag, std::string::npos);
    ASSERT_NE(scenario_diag, std::string::npos);
    ASSERT_NE(shutdown_cancel, std::string::npos);
    ASSERT_NE(shutdown_drain, std::string::npos);
    ASSERT_NE(save_guard, std::string::npos);
    ASSERT_NE(save, std::string::npos);
    ASSERT_NE(world_swap, std::string::npos);
    ASSERT_NE(teardown, std::string::npos);
    EXPECT_LT(shutdown_prep_end, profile_diag);
    EXPECT_LT(shutdown_prep_end, scenario_diag);
    EXPECT_LT(profile_diag, shutdown_cancel);
    EXPECT_LT(scenario_diag, shutdown_cancel);
    EXPECT_LT(shutdown_cancel, shutdown_drain);
    EXPECT_LT(shutdown_drain, world_swap);
    EXPECT_LT(shutdown_drain, save_guard);
    EXPECT_LT(save_guard, save);
    EXPECT_LT(save, teardown);
}

TEST(WorldEntryWiring, EarlyCancellationAndRefusalKeepTheMenuWorldAndBackdrop) {
    const auto source = ReadSource("src/luminumbra_client/main_client.cpp");
    const auto requested = source.find("if (world_entry.state() == WorldEntryState::Requested)");
    const auto snapshot =
        source.find("entry_world_revision = gameSession->WorldRevision();", requested);
    const auto loading =
        source.find("SetGameState(window, gameStateManager, GameState::WORLD_LOADING)", requested);
    ASSERT_NE(requested, std::string::npos);
    ASSERT_NE(snapshot, std::string::npos);
    ASSERT_NE(loading, std::string::npos);
    EXPECT_LT(snapshot, loading);

    for (const auto* region : {"auto refuse_world_entry =", "auto drain_entry ="}) {
        const auto start = source.find(region);
        const auto end = source.find("\n    };", start);
        ASSERT_NE(start, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        const auto body = source.substr(start, end - start);
        const auto guard = body.find("if (gameSession->WorldRevision() != entry_world_revision) {");
        ASSERT_NE(guard, std::string::npos) << region;
        const auto begin = body.find('{', guard);
        std::size_t guard_end = begin + 1;
        unsigned depth = 1;
        for (; guard_end < body.size() && depth != 0; ++guard_end) {
            if (body[guard_end] == '{')
                ++depth;
            else if (body[guard_end] == '}')
                --depth;
        }
        ASSERT_EQ(depth, 0u);
        const auto guarded = body.substr(begin, guard_end - begin);
        const auto outside = body.substr(0, guard) + body.substr(guard_end);
        for (const auto* destructive : {"prepare_world_entry()",
                                        "cancel_waterfall_adoption()",
                                        "clear_world(",
                                        "menu_backdrop_active = false",
                                        "g_localPlayer.reset()",
                                        "release_player_controller()"}) {
            EXPECT_EQ(outside.find(destructive), std::string::npos) << region << destructive;
        }
        EXPECT_NE(guarded.find("menu_backdrop_active = false"), std::string::npos);
        // Controller retirement goes through the shared helper.
        EXPECT_NE(guarded.find("release_player_controller()"), std::string::npos);
        if (std::string(region) == "auto drain_entry =") {
            EXPECT_NE(guarded.find("prepare_world_entry()"), std::string::npos);
            EXPECT_NE(guarded.find("cancel_waterfall_adoption()"), std::string::npos);
            EXPECT_NE(guarded.find("clear_world("), std::string::npos);
            const auto wait = body.find("jobSystem.wait(entry_cpu_job)");
            const auto rollback = body.find("entry_artifacts.rollback()");
            ASSERT_NE(wait, std::string::npos);
            ASSERT_NE(rollback, std::string::npos);
            EXPECT_LT(wait, guard);
            EXPECT_GT(rollback, guard_end);
        }
    }

    const auto helper = source.find("auto release_player_controller =");
    ASSERT_NE(helper, std::string::npos);
    const auto helper_end = source.find("\n    };", helper);
    ASSERT_NE(helper_end, std::string::npos);
    const auto helper_body = source.substr(helper, helper_end - helper);
    EXPECT_NE(helper_body.find("g_localPlayer.reset()"), std::string::npos);
}

} // namespace

TEST(FrameCpuSteps, ChargesNestedWorkOnceAndNamesTheSlowestStep) {
    using Steps = Luminumbra::Rendering::FrameCpuSteps;
    using std::chrono::milliseconds;
    static constexpr const char* kPrepare = "Prepare";
    static constexpr const char* kUpload = "TerrainUpload";
    const Steps::Clock::time_point start{};
    Steps steps;
    steps.begin(kPrepare, start);
    steps.begin(kUpload, start + milliseconds(2));
    steps.end(start + milliseconds(12));
    steps.end(start + milliseconds(15));
    steps.begin(kUpload, start + milliseconds(40));
    steps.end(start + milliseconds(41));
    EXPECT_DOUBLE_EQ(steps.sum(), 16.0);
    const Steps frame = steps.take();
    EXPECT_EQ(frame.describe(20.0),
              "slowest=TerrainUpload:11.000ms TerrainUpload=11.000 Prepare=5.000 unnamed=4.000");
    // Work outside every step must not be blamed on a named one.
    EXPECT_EQ(frame.describe(116.0),
              "slowest=unnamed:100.000ms TerrainUpload=11.000 Prepare=5.000 unnamed=100.000");
    EXPECT_DOUBLE_EQ(steps.sum(), 0.0);
}

TEST(LateWorldNotice, ATimeoutIsToldUntilEveryMissingPartHasFinished) {
    auto partial = kPresentationReady;
    partial.horizon = false;
    partial.foliage = false;
    WorldPresentationGate gate;
    gate.observe(partial, Luminumbra::Client::kWorldPresentationWallDeadline);
    ASSERT_TRUE(gate.timed_out());
    LateWorldNotice notice;
    notice.begin(gate, true);
    EXPECT_STREQ(notice.text(), LateWorldNotice::kText);
    notice.observe(partial);
    EXPECT_TRUE(notice.pending());

    // The horizon finishes; walking on has started new streaming, which does not count.
    auto later = partial;
    later.horizon = true;
    later.streaming = false;
    notice.observe(later);
    EXPECT_TRUE(notice.pending());
    later.foliage = true;
    notice.observe(later);
    EXPECT_FALSE(notice.pending());
    EXPECT_STREQ(notice.text(), "");
    notice.observe(partial);
    EXPECT_FALSE(notice.pending()) << "a finished load is not reported again";
}

TEST(LateWorldNotice, AWorldThatLoadedOrARunWithoutAPlayerSaysNothing) {
    WorldPresentationGate loaded;
    for (unsigned frame = 0; frame < Luminumbra::Client::kWorldPresentationMinimumFrames; ++frame)
        loaded.observe(kPresentationReady, 1s);
    ASSERT_FALSE(loaded.waiting());
    LateWorldNotice notice;
    notice.begin(loaded, true);
    EXPECT_STREQ(notice.text(), "");

    WorldPresentationGate late;
    late.observe({}, Luminumbra::Client::kWorldPresentationWallDeadline);
    notice.begin(late, false); // --no-ui and capture runs
    EXPECT_STREQ(notice.text(), "");
    notice.begin(late, true);
    EXPECT_TRUE(notice.pending());
}
