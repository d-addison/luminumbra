#include "../fixtures/TerrainFixtureParams.h"
#include "../support/DeterministicWorkBudget.h"

#include "luminumbra_client/rendering/UploadBudget.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/simulation/SimBudgetTelemetry.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "luminumbra_server/ServerStreamingBudget.h"
#include "luminumbra_server/SimBudgetArtifact.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
using namespace Luminumbra;
using luminumbra::simulation::SimBudgetTelemetry;
using luminumbra::simulation::SimWork;
using TestSupport::CheckWork;
using TestSupport::CompareWork;
using TestSupport::WorkCounts;
using TestSupport::WorkLimits;

Systems::TerrainGenParams FlatWorkBudgetTerrain() {
    auto params = Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 32.5f;
    params.continental_spline.clear();
    params.caves_enabled = false;
    return params;
}

std::uint64_t StreamingBacklog(const Systems::SHIELD_WorldSystem& world) {
    const auto runtime = world.get_runtime_chunk_stats();
    const auto& streaming = world.get_last_streaming_budget_stats();
    // Loading, Meshing and Ready remesh/promotion items all belong to the
    // publication queues. Idle chunks still need dispatch. Do not substitute
    // worker activity: completed jobs can still be waiting for their due tick.
    return world.pending_publication_chunks() + runtime.idle_chunks +
           streaming.deferred_generation +
           (streaming.meshing_candidates - streaming.submitted_meshing);
}

std::vector<Chunk*> ReferenceRenderableScan(const Systems::SHIELD_WorldSystem& world) {
    std::vector<Chunk*> reference;
    // The snapshot follows the resident unordered_map, including its rehash order.
    for (const auto& chunk : world.snapshot_streamed_chunks()) {
        if (chunk->get_state() == ChunkState::Ready &&
            ((!chunk->mesh_vertices.empty() && !chunk->mesh_indices.empty()) ||
             (!chunk->water_mesh_vertices.empty() && !chunk->water_mesh_indices.empty()))) {
            reference.push_back(chunk.get());
        }
    }
    return reference;
}

// A sparse stage repeats one timer value at its top ranks. lower * (1 - w) + upper * w rounds
// 0.000775 at the 600-tick p99 rank one ulp above itself, so p99 exceeded the maximum and the
// capture tool refused the distribution as unsorted.
TEST(DeterministicWorkBudget, SimBudgetPercentilesStayOrderedForEqualTopSamples) {
    using luminumbra::simulation::SimBudgetStage;
    SimBudgetTelemetry telemetry;
    telemetry.SetEnabled(true);
    for (std::uint64_t tick = 1; tick <= 600; ++tick)
        telemetry.Record(SimBudgetStage::Fire, tick, 0, 0.000775);
    const auto summary = telemetry.Summarize(SimBudgetStage::Fire);
    EXPECT_EQ(summary.p50_ms, 0.000775);
    EXPECT_EQ(summary.p95_ms, 0.000775);
    EXPECT_EQ(summary.p99_ms, 0.000775);
    EXPECT_EQ(summary.max_ms, 0.000775);
    EXPECT_LE(summary.p50_ms, summary.p95_ms);
    EXPECT_LE(summary.p95_ms, summary.p99_ms);
    EXPECT_LE(summary.p99_ms, summary.max_ms);
}

TEST(DeterministicWorkBudget, RenderableViewReusesIdleStorageAndMatchesResidentOrder) {
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, FlatWorkBudgetTerrain(), 1337);
    EXPECT_TRUE(world.renderable_chunks_view().empty());
    for (int index = 0; index < 96; ++index) {
        auto chunk = std::make_shared<Chunk>(IVec3(index, 0, 0));
        chunk->set_state(index % 3 == 0 ? ChunkState::Idle : ChunkState::Ready);
        if (index % 5 != 0) {
            chunk->mesh_vertices.resize(1);
            chunk->mesh_indices.resize(1);
        }
        const auto before = world.renderable_view_work();
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        const auto& view = world.renderable_chunks_view();
        const auto after = world.renderable_view_work();
        EXPECT_EQ(after.rebuilds - before.rebuilds, 1u);
        EXPECT_EQ(after.chunk_visits - before.chunk_visits, static_cast<std::uint64_t>(index + 1));
        EXPECT_EQ(view, ReferenceRenderableScan(world));
    }
    const auto& view = world.renderable_chunks_view();
    ASSERT_FALSE(view.empty());
    const auto* storage = view.data();
    const auto before = world.renderable_view_work();
    const auto copies_before = world.snapshot_copies();
    for (int frame = 0; frame < 16; ++frame) {
        EXPECT_EQ(world.renderable_chunks_view().data(), storage);
    }
    const auto after = world.renderable_view_work();
    EXPECT_EQ(after.rebuilds - before.rebuilds, 0u);
    EXPECT_EQ(after.allocations - before.allocations, 0u);
    EXPECT_EQ(after.chunk_visits - before.chunk_visits, 0u);
    EXPECT_EQ(world.snapshot_copies(), copies_before);
    const auto copied = world.get_renderable_chunks();
    EXPECT_EQ(copied, view);
    EXPECT_EQ(world.snapshot_copies() - copies_before, view.size());
    EXPECT_EQ(world.renderable_view_work().rebuilds, after.rebuilds);
    EXPECT_EQ(world.renderable_view_work().allocations - after.allocations, 1u);

    // Refused adoption leaves the valid view and its storage alone.
    EXPECT_FALSE(world.adopt_streamed_chunk(nullptr));
    EXPECT_FALSE(world.adopt_streamed_chunk(std::make_shared<Chunk>(IVec3(0, 0, 0))));
    EXPECT_EQ(world.renderable_chunks_view().data(), storage);
    EXPECT_EQ(world.renderable_view_work().rebuilds, after.rebuilds);

    // A borrowed vector loses all raw pointers before world ownership is released.
    world.clear_world(nullptr);
    EXPECT_TRUE(view.empty());
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    EXPECT_EQ(world.renderable_view_work().rebuilds, after.rebuilds + 1u);
}

TEST(DeterministicWorkBudget, RenderableViewRequiresReadyAndCompleteTerrainOrWater) {
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, FlatWorkBudgetTerrain(), 1337);
    for (const auto state : {ChunkState::Unloaded,
                             ChunkState::Loading,
                             ChunkState::Idle,
                             ChunkState::Meshing,
                             ChunkState::Ready,
                             ChunkState::Unloading}) {
        for (unsigned geometry = 0; geometry < 16; ++geometry) {
            SCOPED_TRACE(static_cast<int>(state));
            SCOPED_TRACE(geometry);
            auto chunk = std::make_shared<Chunk>(
                IVec3(static_cast<int>(geometry), 0, static_cast<int>(state)));
            chunk->set_state(state);
            chunk->mesh_vertices.resize((geometry & 1u) != 0u ? 3u : 0u);
            chunk->mesh_indices.resize((geometry & 2u) != 0u ? 3u : 0u);
            chunk->water_mesh_vertices.resize((geometry & 4u) != 0u ? 3u : 0u);
            chunk->water_mesh_indices.resize((geometry & 8u) != 0u ? 3u : 0u);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
            const auto& view = world.renderable_chunks_view();
            const bool selected =
                state == ChunkState::Ready && ((geometry & 3u) == 3u || (geometry & 12u) == 12u);
            EXPECT_EQ(std::count(view.begin(), view.end(), chunk.get()), selected ? 1 : 0);
            EXPECT_EQ(view, ReferenceRenderableScan(world));
        }
    }
    const auto before = world.renderable_view_work();
    for (int frame = 0; frame < 16; ++frame) {
        (void)world.renderable_chunks_view();
    }
    const auto after = world.renderable_view_work();
    EXPECT_EQ(after.chunk_visits, before.chunk_visits);
    EXPECT_EQ(after.rebuilds, before.rebuilds);
    EXPECT_EQ(after.allocations, before.allocations);
}

TEST(DeterministicWorkBudget, RenderableViewRefreshesReadyMeshClearAndParkedResidency) {
    const auto params = FlatWorkBudgetTerrain();
    JobSystem jobs;
    jobs.startup(1);
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, params, 1337);
    world.debug_set_streaming_radius_cap(1);
    world.set_durable_residency(true);
    entt::registry registry;
    const Vec3 anchor{8, 35, 8};
    auto chunk = std::make_shared<Chunk>(IVec3(0, 2, 0));
    world.GenerateChunkData(*chunk);
    chunk->set_state(ChunkState::Idle);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    EXPECT_TRUE(world.renderable_chunks_view().empty());
    const auto initial_work = world.renderable_view_work();

    // Normal scheduling publishes Idle -> Meshing -> Ready at the tick barrier.
    world.begin_tick(1);
    world.update(registry, anchor, nullptr);
    EXPECT_EQ(chunk->get_state(), ChunkState::Meshing);
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    world.quiesce_streaming_jobs_for_save();
    world.begin_tick(9);
    world.activate_due(9);
    ASSERT_EQ(chunk->get_state(), ChunkState::Ready);
    ASSERT_FALSE(chunk->mesh_vertices.empty());
    const auto& view = world.renderable_chunks_view();
    EXPECT_NE(std::find(view.begin(), view.end(), chunk.get()), view.end());
    EXPECT_EQ(view, ReferenceRenderableScan(world));
    EXPECT_GT(world.renderable_view_work().rebuilds, initial_work.rebuilds);

    // The direct mesher's empty-SDF result clears a Ready mesh without a state flip.
    chunk->sdf_data.assign(chunk->sdf_data.size(), 1.0f);
    chunk->mark_voxel_data_dirty();
    const auto before_clear = world.renderable_view_work();
    World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, 1);
    ASSERT_TRUE(chunk->mesh_vertices.empty());
    EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    EXPECT_EQ(world.renderable_view_work().rebuilds, before_clear.rebuilds + 1u);
    EXPECT_EQ(std::find(view.begin(), view.end(), chunk.get()), view.end());

    // Restore geometry, then park edited authority outside the active radius.
    world.GenerateChunkData(*chunk);
    chunk->mark_voxel_data_dirty();
    World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, 1);
    ASSERT_FALSE(chunk->mesh_vertices.empty());
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    const auto before_park = world.renderable_view_work();
    const int activation_interval = world.get_last_streaming_budget_stats().update_interval_frames;
    ASSERT_GT(activation_interval, 0);
    for (int frame = 0;
         frame < 2 * activation_interval && world.find_streamed_chunk(chunk->get_coords());
         ++frame) {
        const auto tick = static_cast<std::int64_t>(17 + frame * 9);
        world.begin_tick(tick);
        world.update(registry, Vec3{4096, 35, 8}, nullptr);
        world.activate_due(tick + 8);
    }
    EXPECT_EQ(world.find_streamed_chunk(chunk->get_coords()), nullptr);
    ASSERT_GT(world.parking_status().parked_count, 0u);
    EXPECT_TRUE(view.empty());
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    EXPECT_EQ(world.renderable_view_work().rebuilds, before_park.rebuilds + 1u);
    EXPECT_EQ(std::find(view.begin(), view.end(), chunk.get()), view.end());
    ASSERT_TRUE(world.unpark_chunk(chunk->get_id()));
    EXPECT_EQ(chunk->get_state(), ChunkState::Idle);
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    EXPECT_FALSE(world.unpark_chunk(chunk->get_id()));
    world.clear_world(nullptr);
    EXPECT_TRUE(world.renderable_chunks_view().empty());
}

TEST(DeterministicWorkBudget, RenderableViewEvictionClearsPointersBeforeRebuilding) {
    JobSystem jobs;
    jobs.startup(1);
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    auto chunk = std::make_shared<Chunk>(IVec3(1024, 2, 0));
    chunk->set_state(ChunkState::Ready);
    chunk->mesh_vertices.resize(1);
    chunk->mesh_indices.resize(1);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    const auto& view = world.renderable_chunks_view();
    ASSERT_EQ(view, std::vector<Chunk*>{chunk.get()});
    const auto before = world.renderable_view_work();
    // Drive two activation intervals, draining each dispatched batch by its due tick.
    const Vec3 anchor{8, 35, 8};
    for (int frame = 0; frame < 8 && world.find_streamed_chunk(chunk->get_coords()); ++frame) {
        const auto tick = static_cast<std::int64_t>(frame * 9 + 1);
        world.begin_tick(tick);
        world.update(registry, anchor, nullptr);
        world.activate_due(tick + 8);
    }
    EXPECT_EQ(world.find_streamed_chunk(chunk->get_coords()), nullptr);
    EXPECT_TRUE(view.empty());
    EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
    EXPECT_EQ(world.renderable_view_work().rebuilds, before.rebuilds + 1u);
}

TEST(DeterministicWorkBudget, RenderableViewWorkerSurfacePublicationMatchesReference) {
    JobSystem jobs;
    jobs.startup(1);
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    Systems::PhysicsSystem physics;
    physics.startup();
    EXPECT_TRUE(world.renderable_chunks_view().empty());
    const auto before = world.renderable_view_work();
    // The flat three-chunk vertical band over radius four exceeds the synchronous
    // builder's 128-job threshold, exercising its joined worker batches.
    ASSERT_TRUE(world.EnsureSurfaceReadyNear(Vec3{8, 35, 8}, &physics, 4, 0));
    const auto& view = world.renderable_chunks_view();
    ASSERT_FALSE(view.empty());
    EXPECT_EQ(view, ReferenceRenderableScan(world));
    EXPECT_EQ(world.renderable_view_work().rebuilds, before.rebuilds + 1u);
    const auto settled = world.renderable_view_work();
    EXPECT_EQ(world.renderable_chunks_view(), view);
    EXPECT_EQ(world.renderable_view_work().rebuilds, settled.rebuilds);
    EXPECT_EQ(world.renderable_view_work().chunk_visits, settled.chunk_visits);
    EXPECT_EQ(world.renderable_view_work().allocations, settled.allocations);
}

TEST(DeterministicWorkBudget, ReadyPendingLodKeepsBacklogUntilRemeshPublication) {
    for (const bool needs_promotion : {false, true}) {
        SCOPED_TRACE(needs_promotion);
        const auto params = FlatWorkBudgetTerrain();
        JobSystem jobs;
        jobs.startup(1);
        Systems::SHIELD_WorldSystem world(&jobs, nullptr, params, 1337);
        world.debug_set_streaming_radius_cap(1);
        entt::registry registry;
        const Vec3 anchor{8, 35, 8};
        auto chunk =
            std::make_shared<Chunk>(Systems::SHIELD_WorldSystem::world_to_chunk_coords(anchor));
        world.GenerateChunkData(*chunk, needs_promotion ? 2 : 1);
        World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, 2);
        ASSERT_FALSE(chunk->mesh_vertices.empty());
        ASSERT_FALSE(chunk->mesh_indices.empty());
        chunk->current_lod = 1;
        chunk->set_state(ChunkState::Ready);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        const auto old_version = chunk->mesh_version.load();
        const auto& view = world.renderable_chunks_view();
        ASSERT_EQ(view, std::vector<Chunk*>{chunk.get()});
        const auto view_before_dispatch = world.renderable_view_work();

        world.begin_tick(1);
        world.update(registry, anchor, nullptr);
        ASSERT_EQ(world.get_last_streaming_budget_stats().scheduled_meshing, 1u);
        ASSERT_EQ(chunk->get_state(), ChunkState::Ready);
        ASSERT_EQ(chunk->pending_lod.load(), 0);
        EXPECT_EQ(StreamingBacklog(world), 1u);
        EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
        EXPECT_EQ(world.renderable_view_work().rebuilds, view_before_dispatch.rebuilds);

        // Worker completion cannot settle an unpublished remesh. The next
        // candidate scan sees no work because pending_lod already owns it.
        world.quiesce_streaming_jobs_for_save();
        world.begin_tick(2);
        world.update(registry, std::vector<Vec3>{anchor}, nullptr);
        const auto& streaming = world.get_last_streaming_budget_stats();
        EXPECT_EQ(streaming.generation_candidates, 0u);
        EXPECT_EQ(streaming.meshing_candidates, 0u);
        EXPECT_EQ(streaming.scheduled_meshing, 0u);
        EXPECT_EQ(StreamingBacklog(world), 1u);
        EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 1u);

        // Both promotion stages retain the original eight-tick due date.
        world.begin_tick(8);
        world.activate_due(8);
        EXPECT_EQ(StreamingBacklog(world), 1u);
        EXPECT_EQ(chunk->current_lod.load(), 1);
        EXPECT_EQ(chunk->mesh_version.load(), old_version);
        if (needs_promotion) {
            EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
            EXPECT_EQ(chunk->pending_lod.load(), 0);
            EXPECT_EQ(chunk->current_lod.load(), 1);
            EXPECT_EQ(StreamingBacklog(world), 1u);
        }
        world.begin_tick(9);
        world.activate_due(9);
        if (needs_promotion) {
            ASSERT_FALSE(chunk->sdf_data.empty());
            EXPECT_EQ(world.pending_publication_chunks(), 0u);
        }
        EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
        EXPECT_EQ(chunk->pending_lod.load(), -1);
        EXPECT_EQ(chunk->current_lod.load(), 0);
        EXPECT_EQ(chunk->mesh_version.load(), old_version + 1u);
        EXPECT_EQ(StreamingBacklog(world), 0u);
        EXPECT_EQ(world.renderable_chunks_view(), ReferenceRenderableScan(world));
        EXPECT_EQ(world.renderable_view_work().rebuilds, view_before_dispatch.rebuilds + 1u);
    }
}

void RememberBudgetRestorations(Systems::SHIELD_WorldSystem& world,
                                bool disk_only = true,
                                int center_x = 0) {
    std::vector<IVec3> inventory;
    for (int x = -8; x <= 8; ++x)
        for (int z = -8; z <= 8; ++z)
            for (int y = -16; y <= 16; ++y)
                if (disk_only || x % 2 == 0)
                    inventory.emplace_back(x + center_x, y, z);
    world.remember_durable_chunks(inventory);
}

std::shared_ptr<Chunk> BudgetRestoredChunk(const IVec3& coords) {
    auto chunk = std::make_shared<Chunk>(coords);
    constexpr std::size_t lattice_size =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    chunk->sdf_data.assign(lattice_size, -1.0f);
    chunk->mark_sdf_loaded_or_edited();
    return chunk;
}

void FillRestorationActiveCap(Systems::SHIELD_WorldSystem& world) {
    // Shipping resident admission limit; checked against public diagnostics after update 1.
    constexpr std::size_t cap = 8192;
    for (std::size_t index = 0; index < cap; ++index) {
        auto chunk = std::make_shared<Chunk>(IVec3(100 + static_cast<int>(index), 0, 0));
        chunk->set_state(ChunkState::Ready);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    }
}

void CheckRestorationBudget(const Systems::SHIELD_WorldSystem& world,
                            std::size_t reads,
                            bool at_active_cap,
                            bool disk_only,
                            bool restorations_only) {
    const auto& stats = world.get_last_streaming_budget_stats();
    ASSERT_GT(stats.generation_budget, 0);
    const auto budget = static_cast<std::size_t>(stats.generation_budget);
    EXPECT_GT(stats.generation_candidates, budget);
    EXPECT_EQ(stats.scheduled_generation, at_active_cap ? 0u : restorations_only ? reads : budget);
    EXPECT_EQ(stats.deferred_generation, stats.generation_candidates - stats.scheduled_generation);
    EXPECT_GT(stats.deferred_generation, 0u);
    EXPECT_EQ(stats.surface_generation_scheduled + stats.vertical_generation_scheduled,
              stats.scheduled_generation);
    EXPECT_LE(reads, stats.scheduled_generation);
    if (disk_only || at_active_cap || restorations_only) {
        EXPECT_EQ(reads, stats.scheduled_generation);
    } else {
        EXPECT_GT(reads, 0u);
        EXPECT_LT(reads, stats.scheduled_generation);
    }
    // New terrain is still Loading until its due tick, even if its worker finished.
    EXPECT_EQ(world.get_runtime_chunk_stats().loading_chunks, stats.scheduled_generation - reads);
    if (restorations_only) {
        EXPECT_FALSE(stats.generation_job_active);
    }
    if (restorations_only && !at_active_cap) {
        EXPECT_GT(reads, 0u);
        if (disk_only) {
            EXPECT_EQ(reads, budget);
        } else {
            EXPECT_LT(reads, budget);
        }
    }
}

void CheckRestorationAdmission(bool at_active_cap, bool disk_only) {
    JobSystem jobs;
    jobs.startup(1);
    std::size_t reads = 0, faults = 0;
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    world.debug_set_streaming_radius_cap(8);
    world.set_durable_residency(true);
    RememberBudgetRestorations(world, disk_only);
    // A disjoint disc keeps update 4 backlogged after the initial restoration budget.
    RememberBudgetRestorations(world, disk_only, 32);
    world.set_durable_chunk_loader(
        [&reads](const IVec3& coords) {
            ++reads;
            return BudgetRestoredChunk(coords);
        },
        [&faults](const std::string&) { ++faults; });
    entt::registry registry;
    if (at_active_cap) {
        ASSERT_NO_FATAL_FAILURE(FillRestorationActiveCap(world));
    }
    world.begin_tick(1);
    world.update(registry, Vec3{8, 35, 8}, nullptr);
    CheckRestorationBudget(world, reads, at_active_cap, disk_only, true);
    EXPECT_EQ(world.get_last_streaming_budget_stats().unloaded_chunks, 0u);
    const auto initial_reads = reads;
    const auto initial_deferred = world.get_last_streaming_budget_stats().deferred_generation;
    for (std::int64_t tick = 2; tick <= 3; ++tick) {
        world.begin_tick(tick);
        world.update(registry, Vec3{8, 35, 8}, nullptr);
        EXPECT_EQ(reads, initial_reads);
        EXPECT_EQ(world.get_last_streaming_budget_stats().scheduled_generation, 0u);
        EXPECT_EQ(world.get_last_streaming_budget_stats().deferred_generation, initial_deferred);
    }
    if (at_active_cap) {
        EXPECT_EQ(world.get_runtime_chunk_stats().total_chunks,
                  world.get_last_streaming_budget_stats().max_active_chunks_budget);
    }
    world.begin_tick(4);
    world.update(registry, std::vector<Vec3>{Vec3{520, 35, 8}}, nullptr);
    CheckRestorationBudget(world, reads - initial_reads, at_active_cap, disk_only, false);
    EXPECT_EQ(faults, 0u);
    const auto admitted_reads = reads;
    const auto deferred = world.get_last_streaming_budget_stats().deferred_generation;
    world.quiesce_streaming_jobs_for_save();
    world.begin_tick(5);
    world.update(registry, Vec3{8, 35, 8}, nullptr);
    EXPECT_EQ(reads, admitted_reads);
    EXPECT_EQ(faults, 0u);
    EXPECT_EQ(world.get_last_streaming_budget_stats().scheduled_generation, 0u);
    EXPECT_EQ(world.get_last_streaming_budget_stats().deferred_generation, deferred);
}

TEST(DeterministicWorkBudget, DiskOnlyRestorationSharesTheActivationGenerationBudget) {
    for (const bool disk_only : {true, false}) {
        for (const bool at_active_cap : {false, true}) {
            SCOPED_TRACE(disk_only);
            SCOPED_TRACE(at_active_cap);
            CheckRestorationAdmission(at_active_cap, disk_only);
        }
    }
}

void CheckResidentsAfterRestorationFailure(const Systems::SHIELD_WorldSystem& world,
                                           const std::array<std::shared_ptr<Chunk>, 2>& residents,
                                           std::size_t successful_reads) {
    for (const auto& resident : residents) {
        EXPECT_EQ(world.find_streamed_chunk(resident->get_coords()), resident);
        EXPECT_EQ(resident->get_state(), ChunkState::Ready);
    }
    EXPECT_TRUE(residents.front()->is_voxel_data_dirty());
    EXPECT_EQ(residents.front()->sdf_data.front(), -1.0f);
    EXPECT_EQ(world.get_runtime_chunk_stats().total_chunks, residents.size() + successful_reads);
    EXPECT_EQ(world.get_last_streaming_budget_stats().unloaded_chunks, 0u);
    EXPECT_EQ(world.parking_status().parked_count, 0u);
    EXPECT_EQ(world.pending_publication_chunks(), 0u);
}

void CheckRestorationFailure(std::size_t fail_on_read) {
    JobSystem jobs;
    jobs.startup(1);
    std::size_t reads = 0, faults = 0;
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    world.debug_set_streaming_radius_cap(8);
    world.set_durable_residency(true);
    RememberBudgetRestorations(world);
    world.set_durable_chunk_loader(
        [&reads, fail_on_read](const IVec3& coords) -> std::shared_ptr<Chunk> {
            ++reads;
            return reads == fail_on_read ? nullptr : BudgetRestoredChunk(coords);
        },
        [&faults](const std::string&) { ++faults; });
    entt::registry registry;
    const std::array residents{BudgetRestoredChunk({100, 0, 0}),
                               std::make_shared<Chunk>(IVec3{101, 0, 0})};
    residents.front()->mark_voxel_data_dirty();
    for (const auto& resident : residents) {
        resident->set_state(ChunkState::Ready);
        ASSERT_TRUE(world.adopt_streamed_chunk(resident));
    }
    world.begin_tick(1);
    world.update(registry, Vec3{8, 35, 8}, nullptr);
    EXPECT_EQ(reads, fail_on_read);
    EXPECT_EQ(faults, 1u);
    CheckResidentsAfterRestorationFailure(world, residents, fail_on_read - 1u);
    // A failed loader also prevents later updates from evicting resident authority.
    for (std::int64_t tick = 2; tick <= 4; ++tick) {
        world.begin_tick(tick);
        world.update(registry, std::vector<Vec3>{Vec3{8, 35, 8}}, nullptr);
        EXPECT_EQ(reads, fail_on_read);
        EXPECT_EQ(faults, 1u);
        CheckResidentsAfterRestorationFailure(world, residents, fail_on_read - 1u);
    }
}

TEST(DeterministicWorkBudget, DiskRestorationFailureStopsActivationBeforeUnloading) {
    for (const std::size_t fail_on_read : {1u, 3u}) {
        SCOPED_TRACE(fail_on_read);
        CheckRestorationFailure(fail_on_read);
    }
}

TEST(DeterministicWorkBudget, DurableRestorationRunsOnFirstUpdateAndExistingIntervalPoints) {
    for (const bool empty_first_anchors : {false, true}) {
        SCOPED_TRACE(empty_first_anchors);
        JobSystem jobs;
        jobs.startup(1);
        Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
        world.debug_set_streaming_radius_cap(8);
        world.set_durable_residency(true);
        // Four disjoint wanted discs keep each scheduled pass backlogged.
        for (int center_x : {0, 32, 64, 96})
            RememberBudgetRestorations(world, true, center_x);
        std::size_t reads = 0;
        world.set_durable_chunk_loader(
            [&reads](const IVec3& coords) {
                ++reads;
                return BudgetRestoredChunk(coords);
            },
            [](const std::string&) { ADD_FAILURE() << "unexpected durable read failure"; });
        entt::registry registry;
        std::vector<int> restoration_updates;
        for (int update_index = 1; update_index <= 12; ++update_index) {
            world.begin_tick(update_index);
            const auto previous_reads = reads;
            const int center_x = (update_index / 4) * 32;
            const Vec3 anchor{static_cast<float>(center_x * CHUNK_SIZE_X) + 8.0f, 35, 8};
            if (update_index == 1 && empty_first_anchors) {
                world.update(registry, std::vector<Vec3>{}, nullptr, false);
            } else if (update_index % 2 == 0) {
                world.update(registry, anchor, nullptr, false);
            } else {
                world.update(registry, std::vector<Vec3>{anchor}, nullptr, false);
            }
            if (reads != previous_reads)
                restoration_updates.push_back(update_index);
            world.quiesce_streaming_jobs_for_save();
        }
        // An empty first update restores nothing; the first anchored update restores instead.
        const std::vector<int> expected =
            empty_first_anchors ? std::vector<int>{2, 4, 8, 12} : std::vector<int>{1, 4, 8, 12};
        EXPECT_EQ(restoration_updates, expected);
    }
}

TEST(DeterministicWorkBudget, FirstUpdateRestoresAuthorityBeforeTheFirstWaterStep) {
    JobSystem jobs;
    jobs.startup(1);
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    world.debug_set_streaming_radius_cap(1);
    world.set_durable_residency(true);
    RememberBudgetRestorations(world);
    std::vector<std::shared_ptr<Chunk>> restored;
    world.set_durable_chunk_loader(
        [&restored](const IVec3& coords) {
            auto chunk = BudgetRestoredChunk(coords);
            // One 8x8 awake tile per restored chunk, bounded by the admission budget.
            chunk->has_water_sim = true;
            chunk->current_water_resolution = 8;
            chunk->water_depth_mm.assign(64, 1000);
            chunk->water_bed_mm.assign(64, 1000);
            chunk->water_src_mm.assign(64, 0);
            chunk->water_edge_flux.assign(128, 0);
            chunk->water_level_data.assign(64, 2.0f);
            chunk->water_flow_data.assign(64, Vec2(0.0f));
            chunk->water_sim_terrain_height.assign(64, 1.0f);
            chunk->water_rest_level.assign(64, 2.0f);
            restored.push_back(chunk);
            return chunk;
        },
        [](const std::string&) { ADD_FAILURE() << "unexpected durable read failure"; });
    entt::registry registry;
    Systems::WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    water.SetHydrology(false, 0, 0);
    world.SetWaterSystem(&water);
    world.begin_tick(1);
    // Use the public streaming-only update, then assert residency before any water step.
    world.update(registry, Vec3{8, 35, 8}, nullptr, false);
    ASSERT_FALSE(restored.empty());
    EXPECT_EQ(water.cells_stepped_last_update(), 0u);
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> water_chunks;
    for (const auto& chunk : restored) {
        EXPECT_EQ(world.find_streamed_chunk(chunk->get_coords()), chunk);
        water_chunks.emplace(chunk->get_id(), chunk);
    }
    water.update(registry, water_chunks);
    EXPECT_GT(water.dbg_awake_water_chunks(), 0u);
    EXPECT_GT(water.cells_stepped_last_update(), 0u);
    world.SetWaterSystem(nullptr);
}

TEST(DeterministicWorkBudget, WithoutDurableChunksGenerationKeepsExactIntervalPoints) {
    for (const bool durable_residency : {false, true}) {
        SCOPED_TRACE(durable_residency);
        JobSystem jobs;
        jobs.startup(1);
        Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
        world.debug_set_streaming_radius_cap(8);
        world.set_durable_residency(durable_residency);
        // Also exercise the disabled flag with a nonempty inventory.
        if (!durable_residency)
            RememberBudgetRestorations(world);
        entt::registry registry;
        std::vector<int> generation_updates;
        for (int update_index = 1; update_index <= 12; ++update_index) {
            world.begin_tick(update_index);
            const int center_x = (update_index / 4) * 32;
            const Vec3 anchor{static_cast<float>(center_x * CHUNK_SIZE_X) + 8.0f, 35, 8};
            world.update(registry, anchor, nullptr, false);
            if (world.get_last_streaming_budget_stats().scheduled_generation != 0)
                generation_updates.push_back(update_index);
            world.quiesce_streaming_jobs_for_save();
        }
        EXPECT_EQ(generation_updates, (std::vector<int>{4, 8, 12}));
    }
}

TEST(DeterministicWorkBudget, DeferredGenerationKeepsTelemetryBackloggedBetweenActivationPasses) {
    for (const bool at_active_cap : {false, true}) {
        SCOPED_TRACE(at_active_cap);
        JobSystem jobs;
        jobs.startup(1);
        Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
        world.debug_set_streaming_radius_cap(8);
        entt::registry registry;
        const Vec3 anchor{8, 35, 8};
        // Activation runs every fourth update; both public update overloads
        // must report the same outstanding generation contract.
        for (std::int64_t tick = 1; tick <= 3; ++tick) {
            world.begin_tick(tick);
            world.update(registry, anchor, nullptr);
            EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 0u);
        }
        if (at_active_cap) {
            const auto cap = world.get_last_streaming_budget_stats().max_active_chunks_budget;
            ASSERT_GT(cap, 0u);
            // Empty resident chunks fill the cap without generating terrain.
            // They are outside the wanted set and evicted after budget selection.
            for (std::size_t index = 0; index < cap; ++index) {
                auto chunk = std::make_shared<Chunk>(IVec3(100 + static_cast<int>(index), 0, 0));
                chunk->set_state(ChunkState::Ready);
                ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
            }
        }
        world.begin_tick(4);
        world.update(registry, std::vector<Vec3>{anchor}, nullptr);
        const auto streaming = world.get_last_streaming_budget_stats();
        ASSERT_GT(streaming.deferred_generation, 0u);
        if (at_active_cap) {
            EXPECT_EQ(streaming.scheduled_generation, 0u);
            EXPECT_EQ(world.pending_publication_chunks(), 0u);
        } else {
            EXPECT_GT(streaming.scheduled_generation, 0u);
            EXPECT_EQ(streaming.scheduled_generation,
                      static_cast<std::size_t>(streaming.generation_budget));
        }
        for (std::int64_t tick = 4; tick <= 7; ++tick) {
            if (tick > 4) {
                world.begin_tick(tick);
                world.update(registry, anchor, nullptr);
                EXPECT_EQ(world.get_last_streaming_budget_stats().generation_candidates, 0u);
            }
            const auto& frame = world.get_last_streaming_budget_stats();
            const auto expected = world.pending_publication_chunks() +
                                  streaming.deferred_generation + frame.meshing_candidates -
                                  frame.submitted_meshing;
            EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, expected);
            EXPECT_GT(world.get_streaming_telemetry_stats().last_queue_depth, 0u);
        }
        // Replace the eight-sample window's initial empty frames as well.
        for (std::int64_t tick = 8; tick <= 11; ++tick) {
            world.begin_tick(tick);
            world.update(registry, anchor, nullptr);
            EXPECT_GT(world.get_streaming_telemetry_stats().last_queue_depth, 0u);
        }
        EXPECT_GT(world.get_streaming_telemetry_stats().settled_queue_depth, 0u);
        world.clear_world(nullptr);
        world.begin_tick(12);
        world.update(registry, std::vector<Vec3>{}, nullptr);
        EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 0u);
    }
}

TEST(DeterministicWorkBudget, InitialGenerationAndMeshingStayInBacklogUntilPublication) {
    JobSystem jobs;
    jobs.startup(1);
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
    entt::registry registry;
    const Vec3 anchor{8, 35, 8};
    const auto coords = Systems::SHIELD_WorldSystem::world_to_chunk_coords(anchor);
    world.begin_tick(1);
    world.dispatch_generation_jobs(std::vector<IVec3>{coords});
    world.quiesce_streaming_jobs_for_save();
    const auto chunk = world.find_streamed_chunk(coords);
    ASSERT_NE(chunk, nullptr);
    EXPECT_EQ(chunk->get_state(), ChunkState::Loading);
    EXPECT_EQ(world.pending_publication_chunks(), 1u);
    EXPECT_EQ(StreamingBacklog(world), 1u);
    world.begin_tick(9);
    world.activate_due(9);
    EXPECT_EQ(chunk->get_state(), ChunkState::Idle);
    EXPECT_EQ(world.pending_publication_chunks(), 0u);
    EXPECT_EQ(StreamingBacklog(world), 1u);

    world.update(registry, anchor, nullptr);
    world.quiesce_streaming_jobs_for_save();
    EXPECT_EQ(chunk->get_state(), ChunkState::Meshing);
    EXPECT_EQ(world.pending_publication_chunks(), 1u);
    EXPECT_EQ(StreamingBacklog(world), 1u);
    EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 1u);
    world.begin_tick(17);
    world.activate_due(17);
    EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
    EXPECT_EQ(world.pending_publication_chunks(), 0u);
    EXPECT_EQ(StreamingBacklog(world), 0u);
}

TEST(DeterministicWorkBudget, OccupiedPromotionLaneKeepsRefusedCandidatesInBacklog) {
    for (const bool include_regular_remesh : {false, true}) {
        SCOPED_TRACE(include_regular_remesh);
        JobSystem jobs;
        jobs.startup(1);
        Systems::SHIELD_WorldSystem world(&jobs, nullptr, FlatWorkBudgetTerrain(), 1337);
        world.debug_set_streaming_radius_cap(1);
        entt::registry registry;
        const Vec3 anchor{8, 35, 8};
        const auto origin = Systems::SHIELD_WorldSystem::world_to_chunk_coords(anchor);
        const std::array<IVec3, 4> offsets{
            IVec3{0, 0, 0}, IVec3{1, 0, 0}, IVec3{0, 0, 1}, IVec3{1, 0, 1}};
        std::array<std::shared_ptr<Chunk>, 4> chunks{};
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            auto& chunk = chunks[i];
            chunk = std::make_shared<Chunk>(origin + offsets[i]);
            world.GenerateChunkData(*chunk, i == 3 ? 1 : 2);
            World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, 2);
            ASSERT_FALSE(chunk->mesh_vertices.empty());
            ASSERT_FALSE(chunk->mesh_indices.empty());
            chunk->current_lod = 1;
            chunk->set_state(ChunkState::Ready);
        }
        ASSERT_TRUE(world.adopt_streamed_chunk(chunks[0]));
        world.begin_tick(1);
        world.update(registry, anchor, nullptr);
        world.quiesce_streaming_jobs_for_save();
        ASSERT_EQ(chunks[0]->pending_lod.load(), 0);
        ASSERT_EQ(world.pending_publication_chunks(), 1u);

        ASSERT_TRUE(world.adopt_streamed_chunk(chunks[1]));
        ASSERT_TRUE(world.adopt_streamed_chunk(chunks[2]));
        if (include_regular_remesh) {
            ASSERT_TRUE(world.adopt_streamed_chunk(chunks[3]));
        }
        world.begin_tick(2);
        world.update(registry, std::vector<Vec3>{anchor}, nullptr);
        const std::size_t regular_remeshes = include_regular_remesh ? 1u : 0u;
        const auto& streaming = world.get_last_streaming_budget_stats();
        EXPECT_EQ(streaming.meshing_candidates, 2u + regular_remeshes);
        EXPECT_EQ(streaming.scheduled_meshing, 0u);
        EXPECT_EQ(streaming.submitted_meshing, 0u);
        EXPECT_EQ(streaming.deferred_meshing, 2u + regular_remeshes);
        for (std::size_t i = 1; i <= 2; ++i) {
            EXPECT_EQ(chunks[i]->get_state(), ChunkState::Ready);
            EXPECT_EQ(chunks[i]->pending_lod.load(), -1);
        }
        // The occupied lane holds the sorted suffix, including an ordinary
        // remesh after the first refused promotion. No request is discarded.
        EXPECT_EQ(world.pending_publication_chunks(), 1u);
        EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 3u + regular_remeshes);
        EXPECT_EQ(StreamingBacklog(world), 3u + regular_remeshes);

        world.quiesce_streaming_jobs_for_save();
        world.begin_tick(9);
        world.activate_due(9);
        world.update(registry, anchor, nullptr);
        EXPECT_EQ(chunks[1]->pending_lod.load(), 0);
        EXPECT_EQ(chunks[2]->pending_lod.load(), 0);
        EXPECT_EQ(world.pending_publication_chunks(), 2u + regular_remeshes);
        EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 2u + regular_remeshes);
        EXPECT_EQ(StreamingBacklog(world), 2u + regular_remeshes);

        // The suffix selected at tick 2 keeps its original due tick 10, even
        // though the occupied promotion lane delayed admission until tick 9.
        world.activate_due(9);
        EXPECT_EQ(StreamingBacklog(world), 2u + regular_remeshes);
        world.begin_tick(10);
        world.activate_due(10);
        EXPECT_EQ(StreamingBacklog(world), 0u);
        world.begin_tick(17);
        world.activate_due(17);
        EXPECT_EQ(StreamingBacklog(world), 0u);
        world.begin_tick(25);
        world.activate_due(25);
        EXPECT_EQ(StreamingBacklog(world), 0u);
        const std::size_t adopted_chunks = 3u + regular_remeshes;
        for (std::size_t i = 0; i < adopted_chunks; ++i) {
            EXPECT_EQ(chunks[i]->get_state(), ChunkState::Ready);
            EXPECT_EQ(chunks[i]->pending_lod.load(), -1);
            EXPECT_EQ(chunks[i]->current_lod.load(), 0);
        }
    }
}

TEST(DeterministicWorkBudget, EveryPinnedLimitRejectsAnInjectedExcess) {
    const auto data = TestSupport::WorkBudgetData();
    ASSERT_EQ(data.size(), 8u);
    for (const auto& [scenario, values] : data.items()) {
        (void)values;
        const auto limits = WorkLimits(scenario);
        for (const auto& [counter, limit] : limits) {
            SCOPED_TRACE(scenario + "/" + counter);
            auto observed = limits;
            std::ostringstream accepted_report;
            EXPECT_TRUE(CompareWork(observed, limits, accepted_report));
            // Every reviewed ceiling is small enough that +1 cannot overflow.
            ASSERT_LT(limit, std::numeric_limits<std::uint64_t>::max());
            observed.at(counter) = limit + 1;
            std::ostringstream rejected_report;
            EXPECT_FALSE(CompareWork(observed, limits, rejected_report));
            EXPECT_NE(rejected_report.str().find(counter +
                                                 ": observed=" + std::to_string(limit + 1) +
                                                 " limit=" + std::to_string(limit)),
                      std::string::npos);
        }
    }
}

TEST(DeterministicWorkBudget, IdleRejectsOneUploadByteAndOneHashByteIndependently) {
    const auto limits = WorkLimits("idle");
    const std::array<std::string, 2> byte_counters{"uploaded_bytes", "hashed_bytes"};
    for (const auto& counter : byte_counters) {
        SCOPED_TRACE(counter);
        ASSERT_EQ(limits.at(counter), 0u);
        auto observed = limits;
        observed.at(counter) = 1;
        std::ostringstream report;
        EXPECT_FALSE(CompareWork(observed, limits, report));
        EXPECT_NE(report.str().find(counter + ": observed=1 limit=0"), std::string::npos);
    }
}

TEST(DeterministicWorkBudget, MissingOrExtraMeasurementsRefuse) {
    const auto limits = WorkLimits("simulation");
    auto observed = limits;
    observed.erase(observed.begin());
    std::ostringstream missing;
    EXPECT_FALSE(CompareWork(observed, limits, missing));
    observed = limits;
    observed.emplace("unknown", 0);
    std::ostringstream extra;
    EXPECT_FALSE(CompareWork(observed, limits, extra));
}

TEST(DeterministicWorkBudget, TerrainAndWaterUploadWorkAndProgressStayPinned) {
    using namespace Rendering;
    struct Upload {
        std::uint64_t id = 0;
        unsigned revision = 0;
    };
    for (const bool water : {false, true}) {
        const std::string scenario = water ? "water_upload" : "terrain_upload";
        SCOPED_TRACE(scenario);
        const auto limits = water ? kWaterUploadLimits : kTerrainUploadLimits;
        const std::size_t payload_bytes = water ? 256 * 1024 : 512 * 1024;
        UploadQueue<Upload> queue;
        // Seventeen metadata-only payloads cross both shipping byte/count caps.
        // Five deterministic drains suffice for both lanes, followed by idle.
        std::vector<Upload> candidates;
        for (std::uint64_t id = 0; id < 17; ++id)
            candidates.push_back({id, 1});
        refresh_uploads(
            queue,
            candidates,
            [](const Upload& item) { return item.id; },
            [](const Upload& item) { return item.id; });
        WorkCounts peak;
        std::uint64_t adopted = 0;
        std::uint64_t next_id = 0;
        std::uint64_t uploaded_bytes = 0;
        std::uint64_t previous_backlog = 0;
        for (std::uint64_t step = 1; step <= 6; ++step) {
            const auto backlog = queue.size();
            const auto growth = backlog > previous_backlog ? backlog - previous_backlog : 0;
            const auto work = drain_uploads(
                queue,
                limits,
                [payload_bytes](const Upload&) { return payload_bytes; },
                [&](const Upload& item) {
                    EXPECT_EQ(item.id, next_id);
                    ++next_id;
                    EXPECT_EQ(item.revision, step == 1 ? 1u : 2u);
                    return true;
                },
                [] { return 0.0; }); // Fixed policy input, no CPU or GPU clock.
            adopted += work.adopted;
            uploaded_bytes += work.bytes;
            const WorkCounts observed{{"uploaded_bytes", work.bytes},
                                      {"uploads", work.attempts},
                                      {"backlog", backlog},
                                      {"backlog_growth", growth},
                                      {"drain_steps", work.attempts == 0 ? 0 : step}};
            EXPECT_TRUE(CheckWork(observed, scenario));
            TestSupport::PeakWork(peak, observed);
            previous_backlog = queue.size();
            // Refresh every retained payload to a new revision. A stale queued
            // descriptor must never replace the current one or restart its FIFO.
            candidates.clear();
            for (std::uint64_t id = adopted; id < 17; ++id)
                candidates.push_back({id, 2});
            refresh_uploads(
                queue,
                candidates,
                [](const Upload& item) { return item.id; },
                [](const Upload& item) { return item.id; });
        }
        EXPECT_EQ(adopted, 17u);
        EXPECT_EQ(uploaded_bytes, 17u * payload_bytes);
        EXPECT_EQ(queue.size(), 0u);
        // These fixtures attain every ceiling; none is an unmeasured allowance.
        EXPECT_EQ(peak, WorkLimits(scenario));
    }
}

TEST(DeterministicWorkBudget, LiveSubsystemMovementEditAndDrainStayBounded) {
    const auto limits = WorkLimits("simulation");
    const auto params = FlatWorkBudgetTerrain();
    JobSystem jobs;
    jobs.startup(1);
    // Destruction order keeps the worker host alive until the world drains.
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, params, 1337);
    world.debug_set_streaming_radius_cap(1);
    Systems::PhysicsSystem physics;
    physics.startup();
    const auto sphere = physics.create_dynamic_sphere({8, 40, 8}, {0, 0, 0}, 0.25f);
    physics.create_player_controller({8, 40, 8});
    physics.create_avatar_character({9, 40, 8});
    entt::registry registry;
    Systems::WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    water.SetHydrology(false, 0, 0);
    auto wet = std::make_shared<Chunk>(IVec3(0, 0, 0));
    wet->has_water_sim = true;
    wet->current_water_resolution = 8;
    // Exactly one 8x8 fixed-point water tile, independent of streaming terrain.
    wet->water_depth_mm.assign(64, 1000);
    wet->water_bed_mm.assign(64, 1000);
    wet->water_src_mm.assign(64, 0);
    wet->water_level_data.assign(64, 2.0f);
    wet->water_flow_data.assign(64, Vec2(0.0f));
    wet->water_sim_terrain_height.assign(64, 1.0f);
    wet->water_rest_level.assign(64, 2.0f);
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> water_chunks{{wet->get_id(), wet}};
    ::Luminumbra::world::ActiveRegionLedger ledger;
    ::Luminumbra::world::WorldClock clock;
    SimBudgetTelemetry telemetry;
    telemetry.SetEnabled(true);
    Server::ServerStreamingBudget<> observer(telemetry);
    std::uint64_t previous_backlog = 0;
    std::uint64_t generated = 0, meshed = 0, queries = 0, copies = 0;
    bool drained = false;
    std::uint64_t zero_backlog_step = 0;
    WorkCounts peak;
    for (std::uint64_t step = 1; step <= limits.at("drain_steps"); ++step) {
        SCOPED_TRACE(step);
        // Move one streaming column at step 8; edit loaded support at step 24.
        const Vec3 anchor{step < 8 ? 8.0f : 24.0f, 35, 8};
        if (step == 24) {
            ASSERT_GT(world.EditTerrainVoxel({24, 32.5f, 8}, 1.5f, false, nullptr), 0);
        }
        physics.update(1.0f / 30.0f);
        physics.update_player({0, 0, 0}, false, 0, 1.0f / 30.0f);
        physics.update_avatars(1.0f / 30.0f);
        wet->is_water_sleeping = false;
        water.update(registry, water_chunks);
        clock.set_tick(step);
        ledger.set_local_anchor(step < 8 ? Vec3{8, 0, 8} : Vec3{520, 0, 8});
        const auto schedule = ledger.schedule(clock);
        const auto snapshot_before = world.snapshot_copies();
        world.begin_tick(static_cast<std::int64_t>(step));
        // Both public overloads share the same work contract.
        if (step % 2 == 0)
            world.update(registry, std::vector<Vec3>{anchor}, nullptr);
        else
            world.update(registry, anchor, nullptr);
        world.activate_due(static_cast<std::int64_t>(step));
        const auto snapshot = world.snapshot_streamed_chunks();
        const auto copies_before_view = world.snapshot_copies();
        const auto view_before = world.renderable_view_work();
        const auto& renderable = world.renderable_chunks_view();
        const auto view_after = world.renderable_view_work();
        const auto rebuilt = view_after.rebuilds - view_before.rebuilds;
        EXPECT_LE(rebuilt, 1u);
        EXPECT_EQ(world.snapshot_copies() - copies_before_view, rebuilt * renderable.size());
        const auto snapshot_work = world.snapshot_copies() - snapshot_before;
        EXPECT_EQ(snapshot_work, snapshot.size() + rebuilt * renderable.size());
        const auto& streaming = world.get_last_streaming_budget_stats();
        const auto physics_work = physics.work_items();
        const auto backlog = StreamingBacklog(world);
        const auto growth = backlog > previous_backlog ? backlog - previous_backlog : 0;
        previous_backlog = backlog;
        const WorkCounts observed{{"water_cells", water.cells_stepped_last_update()},
                                  {"streaming_generation", streaming.scheduled_generation},
                                  {"streaming_meshing", streaming.scheduled_meshing},
                                  {"physics_bodies", physics_work.bodies},
                                  {"physics_characters", physics_work.characters},
                                  {"active_region_records", schedule.ledger_records},
                                  {"active_region_due", schedule.due.size()},
                                  {"snapshot_copies", snapshot_work},
                                  {"activation_queries", streaming.target_surface_columns},
                                  {"backlog", backlog},
                                  {"backlog_growth", growth},
                                  {"drain_steps", step}};
        EXPECT_TRUE(CheckWork(observed, "simulation"));
        TestSupport::PeakWork(peak, observed);
        EXPECT_EQ(water.cells_stepped_last_update(), 64u);
        EXPECT_EQ(physics_work.bodies, 1u);
        EXPECT_EQ(physics_work.characters, 2u);
        EXPECT_FALSE(schedule.due.empty());
        generated += streaming.scheduled_generation;
        meshed += streaming.scheduled_meshing;
        queries += streaming.target_surface_columns;
        copies += snapshot_work;
        observer.RecordWorkItems(
            step, streaming, physics_work, water.cells_stepped_last_update(), snapshot_work);
        for (std::size_t i = 0; i < luminumbra::simulation::kSimWorkNames.size(); ++i) {
            if (i == static_cast<std::size_t>(SimWork::ActiveRegionRecords) ||
                i == static_cast<std::size_t>(SimWork::ActiveRegionDue))
                continue; // Session-owned counters are tested through TickSimulation below.
            const auto& samples = telemetry.WorkItems()[i];
            ASSERT_EQ(samples.size(), step);
            EXPECT_EQ(samples.back().tick, step);
            EXPECT_EQ(samples.back().work,
                      observed.at(std::string(luminumbra::simulation::kSimWorkNames[i])));
        }
        if (step >= 32 && backlog == 0) {
            if (zero_backlog_step == 0)
                zero_backlog_step = step;
            // Drive a full activation interval after zero backlog so another
            // activation scan can reveal work hidden by the previous scan.
            // These confirmation updates use the same per-step work budgets.
            if (step - zero_backlog_step >=
                static_cast<std::uint64_t>(streaming.update_interval_frames)) {
                EXPECT_EQ(streaming.scheduled_generation, 0u);
                EXPECT_EQ(streaming.scheduled_meshing, 0u);
                EXPECT_EQ(world.get_streaming_telemetry_stats().last_queue_depth, 0u);
                drained = streaming.scheduled_generation == 0 && streaming.scheduled_meshing == 0;
                break;
            }
        } else {
            zero_backlog_step = 0;
        }
    }
    EXPECT_TRUE(drained) << "streaming backlog failed to reach zero within the pinned step bound";
    EXPECT_GT(generated, 0u);
    EXPECT_GT(meshed, 0u);
    EXPECT_GT(queries, 0u);
    EXPECT_GT(copies, 0u);
    EXPECT_TRUE(CheckWork(peak, "simulation"));
    physics.destroy_body(sphere);
}

TEST(DeterministicWorkBudget, SessionRegionCountersLeaveCanonicalIdentityUnchanged) {
    ::Luminumbra::world::GameSession unobserved;
    ::Luminumbra::world::GameSession observed;
    unobserved.SetActiveRegionsEnabled(true);
    observed.SetActiveRegionsEnabled(true);
    observed.SetSimBudgetTelemetryEnabled(true);
    for (std::uint64_t step = 1; step <= 2; ++step) {
        const Vec3 anchor{step == 1 ? 8.0f : 520.0f, 0, 8};
        for (auto* session : {&unobserved, &observed}) {
            session->SetLocalPlayerSimulationPosition(anchor, true);
            session->NotifyGroundObjectEdit(anchor);
            ASSERT_EQ(session->TickSimulation(1.0 / 30.0), 1u);
            ASSERT_FALSE(session->GetRegionSchedulerFault());
        }
        EXPECT_EQ(unobserved.GetWorldClock().canonical_bytes(),
                  observed.GetWorldClock().canonical_bytes());
        EXPECT_EQ(unobserved.GetActiveRegionLedger().canonical_bytes(),
                  observed.GetActiveRegionLedger().canonical_bytes());
        EXPECT_EQ(unobserved.GetRegionSchedule(), observed.GetRegionSchedule());
        const auto& schedule = observed.GetRegionSchedule();
        ASSERT_GT(schedule.ledger_records, 0u);
        ASSERT_FALSE(schedule.due.empty());
        const auto& trace = observed.GetSimBudgetTelemetry().WorkItems();
        const auto& records = trace[static_cast<std::size_t>(SimWork::ActiveRegionRecords)];
        const auto& due = trace[static_cast<std::size_t>(SimWork::ActiveRegionDue)];
        ASSERT_EQ(records.size(), step);
        ASSERT_EQ(due.size(), step);
        EXPECT_EQ(records.back().tick, step);
        EXPECT_EQ(records.back().work, schedule.ledger_records);
        EXPECT_EQ(due.back().tick, step);
        EXPECT_EQ(due.back().work, schedule.due.size());
        for (const auto& samples : unobserved.GetSimBudgetTelemetry().WorkItems())
            EXPECT_TRUE(samples.empty());
    }
}

void StepRegionOnlyFieldHost(world::GameSession& session, std::uint64_t tick) {
    const world::RegionKey owner{40, -40};
    session.RecordActiveRegionWork({owner, 5, 0, 0, 0});
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault());
    EXPECT_EQ(session.GetWorldSystem(), nullptr);
    EXPECT_TRUE(session.GetFieldPages().empty());
    EXPECT_EQ(session.GetFieldPages().page_count(), 0u);
    EXPECT_TRUE(session.GetGroundObjects().empty());
    EXPECT_TRUE(session.GetActiveRegionLedger().completed_work().empty());
    EXPECT_EQ(session.GetRegionSchedule().work, 5u);
    EXPECT_EQ(session.GetWorldClock().tick(), tick);
    const auto state = session.GetActiveRegionLedger().records().at(owner).state;
    constexpr std::array states{
        world::RegionState::Active, world::RegionState::Reduced, world::RegionState::Frozen};
    EXPECT_EQ(state, states.at(static_cast<std::size_t>(tick - 1)));
}

void CheckRegionOnlyFieldTick(world::GameSession& first,
                              world::GameSession& second,
                              std::uint64_t tick) {
    ASSERT_NO_FATAL_FAILURE(StepRegionOnlyFieldHost(first, tick));
    ASSERT_NO_FATAL_FAILURE(StepRegionOnlyFieldHost(second, tick));
    EXPECT_EQ(first.GetRegionSchedule(), second.GetRegionSchedule());
    EXPECT_EQ(first.GetActiveRegionLedger().canonical_bytes(),
              second.GetActiveRegionLedger().canonical_bytes());
    EXPECT_EQ(first.FoldClockIntoEcologyHash("ecology"),
              second.FoldClockIntoEcologyHash("ecology"));
}

TEST(DeterministicWorkBudget, RegionOnlyHostsFreezeWithoutCreatingOrChargingFields) {
    world::GameSession first, second;
    for (auto* session : {&first, &second}) {
        session->SetActiveRegionsEnabled(true);
        session->SetRegionSchedulerConfig({1, 1, 1});
        session->PinActiveRegion({40, -40}, true);
        session->SetReplicatedSimulationAnchors({});
    }
    second.SetSimBudgetTelemetryEnabled(true);
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        ASSERT_NO_FATAL_FAILURE(CheckRegionOnlyFieldTick(first, second, tick));
    }
}

TEST(DeterministicWorkBudget, WorkTraceIsDiagnosticAndRejectsCounterOrTickDrift) {
    SimBudgetTelemetry first;
    SimBudgetTelemetry replay;
    first.SetEnabled(true);
    replay.SetEnabled(true);
    for (std::size_t i = 0; i < luminumbra::simulation::kSimWorkNames.size(); ++i) {
        const auto counter = static_cast<SimWork>(i);
        first.RecordWork(counter, 1, i);
        replay.RecordWork(counter, 1, i);
        EXPECT_TRUE(first.WorkMatches(replay));
    }
    nlohmann::json artifact;
    Server::AppendSimBudgetArtifact(artifact, first, replay);
    const auto& work = artifact.at("sim_budget").at("work_items");
    EXPECT_EQ(work.at("schema").get<std::string>(), "luminumbra.sim_work.v1");
    ASSERT_EQ(work.at("counters").size(), luminumbra::simulation::kSimWorkNames.size());
    for (std::size_t i = 0; i < luminumbra::simulation::kSimWorkNames.size(); ++i) {
        const auto& counter = work.at("counters").at(i);
        EXPECT_EQ(counter.at("name").get<std::string>(), luminumbra::simulation::kSimWorkNames[i]);
        EXPECT_EQ(counter.at("work_trace"), nlohmann::json::array({{{"tick", 1}, {"work", i}}}));
    }
    // Every supplemental counter participates in deterministic replay refusal.
    for (std::size_t changed = 0; changed < luminumbra::simulation::kSimWorkNames.size();
         ++changed) {
        for (const bool change_tick : {false, true}) {
            replay.Clear();
            for (std::size_t i = 0; i < luminumbra::simulation::kSimWorkNames.size(); ++i)
                replay.RecordWork(static_cast<SimWork>(i),
                                  change_tick && i == changed ? 2 : 1,
                                  !change_tick && i == changed ? i + 1 : i);
            EXPECT_FALSE(first.WorkMatches(replay));
        }
    }
    replay = first;
    replay.RecordWork(SimWork::WaterCells, 2, 0);
    EXPECT_FALSE(first.WorkMatches(replay));
    first.RecordWork(SimWork::WaterCells, 2, 1);
    EXPECT_FALSE(first.WorkMatches(replay));
    replay.SetEnabled(false);
    replay.RecordWork(SimWork::WaterCells, 1, 1);
    for (const auto& samples : replay.WorkItems())
        EXPECT_TRUE(samples.empty());
    first.Clear();
    EXPECT_TRUE(first.WorkMatches(replay));
}

// Water seed inputs: a chunk column's 16 x 16 cell centres do not depend on the chunk's y, so the
// work must follow the number of columns, not the number of chunks. Eight vertical chunks of each
// of four columns, asked for in an interleaved order, take 4 x 256 height and water-level samples.
// Sampling every chunk afresh would take eight times that. No clock enters the comparison.
WorkCounts MeasureWaterSeedColumnWork() {
    using Systems::SHIELD_WorldSystem;
    auto params = Test::SyntheticTerrainParams();
    params.lakes_enabled = true;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    const std::array<IVec2, 4> columns{IVec2(0, 0), IVec2(-1, 3), IVec2(-6, -2), IVec2(4, -5)};
    constexpr int kBottom = -3;
    constexpr int kChunksPerColumn = 8;
    const auto scope = world.acquire_worldgen_sample_scope();
    for (int level = 0; level < kChunksPerColumn; ++level) {
        for (const IVec2& column : columns) {
            HighWaterSeedInputs inputs;
            world.ComputeHighWaterSeedColumn(inputs,
                                             IVec3(column.x, kBottom + level, column.y),
                                             SHIELD_WorldSystem::WaterSeedSite::GenerationJob);
        }
    }
    const auto work = world.water_seed_work();
    EXPECT_EQ(work.total_requested(), columns.size() * kChunksPerColumn);
    return {{"columns_computed", work.total_computed()},
            {"height_samples", work.height_samples()},
            {"water_level_samples", work.height_samples()},
            {"cache_resident_bytes", world.water_seed_cache_resident_bytes()}};
}

TEST(DeterministicWorkBudget, WaterSeedInputsSampleOncePerColumnNotOncePerChunk) {
    const auto observed = MeasureWaterSeedColumnWork();
    EXPECT_TRUE(CheckWork(observed, "worldgen_sampling"));
    EXPECT_GT(observed.at("columns_computed"), 0u);
    // The limit is attained, not merely respected: a missing cache and a cache that never fills
    // would both be wrong.
    EXPECT_EQ(observed.at("columns_computed"), 4u);
    const auto limits = WorkLimits("worldgen_sampling");
    for (const auto& [name, limit] : limits) {
        (void)limit;
        auto plus_one = observed;
        plus_one[name] = limits.at(name) + 1;
        std::ostringstream report;
        EXPECT_FALSE(CompareWork(plus_one, limits, report)) << name;
    }
}

// Regional scheduling owns water in every shipped session and never reads a staged water-seed
// payload, so generating chunks there must request, sample and stage none. The same scene without
// regional scheduling is the control: it must still do the work, so a counter that never moves
// cannot pass this by itself. Counts only, no clock.
WorkCounts MeasureRegionalSeedStaging(bool regional, std::uint64_t& staged_payloads) {
    JobSystem jobs;
    jobs.startup(2);
    auto params = Test::SyntheticTerrainParams();
    params.lakes_enabled = true;
    Systems::SHIELD_WorldSystem world(&jobs, nullptr, params, 1337);
    Systems::WaterSystem water(&jobs, &world);
    water.SetSimResolution(HighWaterSeedInputs::kResolution);
    water.SetRegionalScheduling(regional);
    world.SetWaterSystem(&water);
    std::vector<IVec3> coords;
    for (int z = -1; z <= 1; ++z) {
        for (int x = -1; x <= 1; ++x) {
            for (int y = -1; y <= 0; ++y)
                coords.emplace_back(x, y, z);
        }
    }
    world.dispatch_generation_jobs(coords);
    world.wait_for_streaming_jobs();
    staged_payloads = 0;
    for (const auto& chunk : world.snapshot_streamed_chunks()) {
        if (chunk && chunk->water_seed_inputs())
            ++staged_payloads;
    }
    const auto work = world.water_seed_work();
    jobs.shutdown();
    return {{"seed_requests", work.total_requested()},
            {"seed_height_samples", work.height_samples()},
            {"staged_payloads", staged_payloads}};
}

TEST(DeterministicWorkBudget, RegionalSchedulingDoesNoWaterSeedWork) {
    std::uint64_t staged = 0;
    const auto observed = MeasureRegionalSeedStaging(true, staged);
    EXPECT_TRUE(CheckWork(observed, "regional_seed_staging"));
    EXPECT_EQ(observed.at("seed_requests"), 0u);
    std::uint64_t control_staged = 0;
    const auto control = MeasureRegionalSeedStaging(false, control_staged);
    EXPECT_GT(control.at("seed_requests"), 0u);
    EXPECT_GT(control.at("seed_height_samples"), 0u);
    EXPECT_GT(control.at("staged_payloads"), 0u);
    const auto limits = WorkLimits("regional_seed_staging");
    for (const auto& [name, limit] : limits) {
        (void)limit;
        auto plus_one = observed;
        plus_one[name] = limits.at(name) + 1;
        std::ostringstream report;
        EXPECT_FALSE(CompareWork(plus_one, limits, report)) << name;
    }
    // The control would break the limits, which is what the old behaviour looked like.
    std::ostringstream report;
    EXPECT_FALSE(CompareWork(control, limits, report));
}
} // namespace
