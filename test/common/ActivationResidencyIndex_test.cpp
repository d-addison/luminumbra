#include "../fixtures/TerrainFixtureParams.h"
#include "../support/ScopedAllocationObserver.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/ActivationResidencyIndex.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace {
using namespace Luminumbra;
using Systems::SHIELD_WorldSystem;
using Index = World::ActivationResidencyIndex;
using Candidate = Index::Candidate;

// Independent transcription of the full-scan priority contract: do not use the
// index comparator here, so ordering regressions cannot change both sides.
auto PriorityKey(const Candidate& candidate) {
    return std::tuple(!candidate.interior_focus,
                      !candidate.surface,
                      candidate.ring_distance,
                      candidate.horizontal_distance_sq,
                      candidate.vertical_rank,
                      candidate.coords.y,
                      candidate.coords.x,
                      candidate.coords.z);
}

void ExpectPending(const Index& index,
                   const std::vector<Candidate>& wanted,
                   const std::set<ChunkID>& resident) {
    std::vector<Candidate> expected;
    for (const auto& candidate : wanted) {
        if (!resident.contains(Chunk::calculate_id(candidate.coords)))
            expected.push_back(candidate);
    }
    std::sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) {
        return PriorityKey(a) < PriorityKey(b);
    });
    ASSERT_EQ(index.pending().size(), expected.size());
    auto actual = index.pending().begin();
    std::size_t surface_count = 0;
    for (const auto& candidate : expected) {
        EXPECT_EQ(actual->coords, candidate.coords);
        EXPECT_EQ(PriorityKey(*actual), PriorityKey(candidate));
        surface_count += candidate.surface ? 1u : 0u;
        ++actual;
    }
    EXPECT_EQ(index.surface_pending(), surface_count);
}

TEST(ActivationResidencyIndex, ResidencyDeltasPreserveFullScanOrder) {
    Index index;
    std::mt19937 random(0x401b7u);
    std::map<ChunkID, std::shared_ptr<Chunk>> chunks;
    std::set<ChunkID> resident;
    std::vector<Candidate> wanted;
    // Fixture bound: 147 candidates, 400 transitions; no world jobs or timing.
    for (int z = -3; z <= 3; ++z) {
        for (int x = -3; x <= 3; ++x) {
            for (int y = -1; y <= 1; ++y) {
                Candidate candidate{.coords = IVec3(x, y, z),
                                    .surface = y == 0,
                                    .ring_distance = std::max(std::abs(x), std::abs(z)),
                                    .horizontal_distance_sq = x * x + z * z,
                                    .vertical_rank = std::abs(y),
                                    .interior_focus = random() % 7u == 0u};
                wanted.push_back(candidate);
                chunks.emplace(Chunk::calculate_id(candidate.coords),
                               std::make_shared<Chunk>(candidate.coords));
            }
        }
    }
    index.replace_wanted(wanted);
    for (unsigned iteration = 0; iteration < 400; ++iteration) {
        const auto& candidate = wanted[random() % wanted.size()];
        const auto id = Chunk::calculate_id(candidate.coords);
        if (resident.erase(id) != 0) {
            index.erase(*chunks.at(id));
        } else {
            resident.insert(id);
            index.insert(chunks.at(id));
            // Replacement at an existing id must not decrement counts twice.
            index.insert(chunks.at(id));
        }
        if (iteration % 11u == 0u) {
            index.content_changed(candidate.coords);
            EXPECT_TRUE(index.dirty_columns().contains(
                Index::column_key(candidate.coords.x, candidate.coords.z)));
        }
        if (iteration % 31u == 0u) {
            for (auto& entry : wanted) {
                entry.ring_distance = static_cast<int>(random() % 5u);
                entry.horizontal_distance_sq = static_cast<int>(random() % 25u);
            }
            index.replace_wanted(wanted);
        }
        ExpectPending(index, wanted, resident);
        index.clear_dirty_columns();
    }
    for (const auto id : resident)
        index.erase(*chunks.at(id));
    EXPECT_TRUE(index.resident_columns().empty());
    ExpectPending(index, wanted, {});
    index.clear();
    EXPECT_TRUE(index.pending().empty());
    EXPECT_TRUE(index.columns().empty());
    EXPECT_TRUE(index.dirty_columns().empty());
}

// Independent copy of the historical census predicates, also used with
// release builds where the production debug cross-check is compiled out.
Index::LifecycleCounts FullLifecycleCensus(const std::vector<std::shared_ptr<Chunk>>& chunks) {
    Index::LifecycleCounts counts;
    for (const auto& chunk : chunks) {
        if (!chunk)
            continue;
        switch (chunk->get_state()) {
            case ChunkState::Ready:
                ++counts.ready_chunks;
                if (!chunk->mesh_vertices.empty() && !chunk->mesh_indices.empty())
                    ++counts.renderable_chunks;
                break;
            case ChunkState::Idle:
                ++counts.idle_chunks;
                break;
            case ChunkState::Loading:
                ++counts.loading_chunks;
                break;
            case ChunkState::Meshing:
                ++counts.meshing_chunks;
                break;
            default:
                break;
        }
        if (chunk->pending_lod.load(std::memory_order_acquire) >= 0)
            ++counts.pending_lod_chunks;
    }
    return counts;
}

void ExpectLifecycleStats(const SHIELD_WorldSystem& world) {
    const auto expected = FullLifecycleCensus(world.snapshot_streamed_chunks());
    const auto& stats = world.get_last_streaming_budget_stats();
    EXPECT_EQ(stats.ready_chunks, expected.ready_chunks);
    EXPECT_EQ(stats.renderable_chunks, expected.renderable_chunks);
    EXPECT_EQ(stats.idle_chunks, expected.idle_chunks);
    EXPECT_EQ(stats.loading_chunks, expected.loading_chunks);
    EXPECT_EQ(stats.meshing_chunks, expected.meshing_chunks);
    EXPECT_EQ(world.get_streaming_telemetry_stats().pending_lod_chunks,
              expected.pending_lod_chunks);
}

struct NotificationGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;

    static void BlockAllocation(void* context) {
        auto& gate = *static_cast<NotificationGate*>(context);
        std::unique_lock lock(gate.mutex);
        gate.entered = true;
        gate.changed.notify_all();
        gate.changed.wait(lock, [&gate] { return gate.released; });
    }

    bool wait_for_entry() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(1), [this] { return entered; });
    }

    void release() {
        const std::lock_guard lock(mutex);
        released = true;
        changed.notify_all();
    }
};

TEST(ActivationResidencyIndex, DifferentOwnersTransitionWhileNotificationIsBlocked) {
    // Cover different chunk IDs and identical coordinates in different worlds.
    // Two cases, each with a one-second failure deadline; no scheduling sleeps.
    for (const bool same_coords : {false, true}) {
        SCOPED_TRACE(same_coords);
        Chunk first(IVec3(0));
        Chunk second(same_coords ? IVec3(0) : IVec3(1, 0, 0));
        auto first_changes = std::make_shared<ChunkLifecycleChanges>();
        auto second_changes = std::make_shared<ChunkLifecycleChanges>();
        first.bind_lifecycle_changes(first_changes);
        second.bind_lifecycle_changes(second_changes);
        NotificationGate gate;
        bool second_completed = false;
        bool transitioned = false;
        std::jthread first_worker([&] {
            // The first queue insertion allocates while holding its notification
            // locks. Intercept that allocation without a production test seam.
            const Luminumbra::Test::ScopedAllocationObserver observer(
                NotificationGate::BlockAllocation, &gate);
            first.set_state(ChunkState::Loading);
        });
        const bool entered = gate.wait_for_entry();
        if (!entered) {
            gate.release();
            FAIL() << "State notification did not reach the allocation gate";
        }
        std::jthread second_worker([&] {
            transitioned = second.try_set_state(ChunkState::Unloaded, ChunkState::Loading);
            const std::lock_guard lock(gate.mutex);
            second_completed = true;
            gate.changed.notify_all();
        });
        bool independent = false;
        {
            std::unique_lock lock(gate.mutex);
            independent = gate.changed.wait_for(
                lock, std::chrono::seconds(1), [&] { return second_completed; });
        }
        // Always release before joining or asserting, including on the old
        // process-wide lock, where the second notification cannot complete.
        gate.release();
        first_worker.join();
        second_worker.join();
        EXPECT_TRUE(independent);
        EXPECT_TRUE(transitioned);
        std::unordered_set<ChunkID> pending;
        first_changes->take(pending);
        EXPECT_EQ(pending, std::unordered_set<ChunkID>{first.get_id()});
        second_changes->take(pending);
        EXPECT_EQ(pending, std::unordered_set<ChunkID>{second.get_id()});
    }
}

TEST(ActivationResidencyIndex, StatePublicationReachesJobWaiterWithBoundedDeadline) {
    // Chunk readiness waits on JobSystem completion, not the diagnostic queue.
    // Cover completed jobs and a waiter started while notification is held.
    for (const bool complete_first : {false, true}) {
        SCOPED_TRACE(complete_first);
        auto jobs = std::make_shared<JobSystem>();
        jobs->startup(1);
        auto chunk = std::make_shared<Chunk>(IVec3(0));
        auto changes = std::make_shared<ChunkLifecycleChanges>();
        chunk->bind_lifecycle_changes(changes);
        auto gate = std::make_shared<NotificationGate>();
        const auto handle = jobs->dispatch_batch({[chunk, gate] {
            chunk->sdf_data = {42.0f};
            const Luminumbra::Test::ScopedAllocationObserver observer(
                NotificationGate::BlockAllocation, gate.get());
            chunk->set_state(ChunkState::Ready);
        }});
        const bool entered = gate->wait_for_entry();
        if (!entered) {
            gate->release();
            FAIL() << "State notification did not reach the allocation gate";
        }
        if (complete_first) {
            gate->release();
            // Shutdown drains the job without using the readiness wait under test.
            jobs->shutdown();
        }
        struct WaitResult {
            std::mutex mutex;
            std::condition_variable changed;
            bool started = false;
            bool completed = false;
            bool published = false;
        };
        auto result = std::make_shared<WaitResult>();
        std::thread waiter([jobs, chunk, handle, result] {
            {
                const std::lock_guard lock(result->mutex);
                result->started = true;
                result->changed.notify_all();
            }
            jobs->wait(handle);
            const bool published = chunk->get_state() == ChunkState::Ready &&
                                   chunk->sdf_data == std::vector<float>{42.0f};
            const std::lock_guard lock(result->mutex);
            result->published = published;
            result->completed = true;
            result->changed.notify_all();
        });
        bool started = false;
        {
            std::unique_lock lock(result->mutex);
            started = result->changed.wait_for(
                lock, std::chrono::seconds(1), [&] { return result->started; });
        }
        gate->release();
        bool completed = false;
        bool published = false;
        {
            std::unique_lock lock(result->mutex);
            completed = result->changed.wait_for(
                lock, std::chrono::seconds(1), [&] { return result->completed; });
            published = result->published;
        }
        if (completed) {
            waiter.join();
            jobs->shutdown();
        } else {
            // A lost wakeup fails within the deadline. Retained shared owners
            // keep the blocked waiter and its pool valid until process exit.
            waiter.detach();
        }
        ASSERT_TRUE(started);
        ASSERT_TRUE(completed);
        EXPECT_TRUE(published);
        std::unordered_set<ChunkID> pending;
        changes->take(pending);
        EXPECT_EQ(pending, std::unordered_set<ChunkID>{chunk->get_id()});
    }
}

TEST(ActivationResidencyIndex, UnbindingFencesInflightNotificationsAndAllowsOwnerExpiry) {
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    auto changes = std::make_shared<ChunkLifecycleChanges>();
    chunk->bind_lifecycle_changes(changes);
    NotificationGate gate;
    std::jthread writer([&] {
        const Luminumbra::Test::ScopedAllocationObserver observer(NotificationGate::BlockAllocation,
                                                                  &gate);
        chunk->set_state(ChunkState::Ready);
    });
    const bool entered = gate.wait_for_entry();
    if (!entered) {
        gate.release();
        FAIL() << "State notification did not reach the allocation gate";
    }
    std::unordered_set<ChunkID> pending;
    std::jthread retiring([&] {
        chunk->bind_lifecycle_changes(nullptr);
        changes->take(pending);
    });
    gate.release();
    writer.join();
    retiring.join();
    EXPECT_EQ(pending, std::unordered_set<ChunkID>{chunk->get_id()});
    chunk->set_state(ChunkState::Idle);
    changes->take(pending);
    EXPECT_TRUE(pending.empty());
    auto replacement = std::make_shared<ChunkLifecycleChanges>();
    chunk->bind_lifecycle_changes(replacement);
    chunk->set_state(ChunkState::Meshing);
    replacement->take(pending);
    EXPECT_EQ(pending, std::unordered_set<ChunkID>{chunk->get_id()});
    const std::weak_ptr<ChunkLifecycleChanges> retired = replacement;
    replacement.reset();
    EXPECT_TRUE(retired.expired());
    // A retained chunk may outlive its index, including after an explicit unbind.
    chunk->set_state(ChunkState::Unloading);
    chunk->bind_lifecycle_changes(nullptr);
    EXPECT_EQ(chunk->get_state(), ChunkState::Unloading);
}

TEST(ActivationResidencyIndex, LifecycleTransitionsMatchCensusIncludingReplacementAndStaleWork) {
    Index index;
    auto chunk = std::make_shared<Chunk>(IVec3(1, 0, 0));
    // Empty, unadopted and orphan observations must not create membership.
    EXPECT_EQ(index.lifecycle_counts(), Index::LifecycleCounts{});
    index.observe_lifecycle(*chunk);
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, 0u);
    index.insert(chunk);
    // Six states, both reservation states and all four mesh-presence cases.
    // Bound: 48 cases, two observations each, independent of world size.
    for (const auto state : {ChunkState::Unloaded,
                             ChunkState::Loading,
                             ChunkState::Idle,
                             ChunkState::Meshing,
                             ChunkState::Ready,
                             ChunkState::Unloading}) {
        for (const int pending : {-1, 0}) {
            for (unsigned geometry = 0; geometry < 4; ++geometry) {
                chunk->set_state(state);
                chunk->pending_lod.store(pending, std::memory_order_release);
                chunk->mesh_vertices.resize((geometry & 1u) != 0u ? 1u : 0u);
                chunk->mesh_indices.resize((geometry & 2u) != 0u ? 1u : 0u);
                const auto before = index.counters().lifecycle_chunk_visits;
                index.observe_lifecycle(*chunk);
                EXPECT_EQ(index.counters().lifecycle_chunk_visits - before, 1u);
                EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
                index.insert(chunk); // repeated insertion cannot double-count
                EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
            }
        }
    }
    auto replacement = std::make_shared<Chunk>(chunk->get_coords());
    replacement->set_state(ChunkState::Idle);
    index.insert(replacement);
    const auto visits = index.counters().lifecycle_chunk_visits;
    index.observe_lifecycle(*chunk); // completion from the replaced owner
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, visits);
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({replacement}));
    index.erase(*replacement);
    index.erase(*replacement); // repeated retirement is harmless
    index.observe_lifecycle(*replacement);
    EXPECT_EQ(index.lifecycle_counts(), Index::LifecycleCounts{});
    index.insert(chunk); // unpark/adopt retains the new contribution
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
    index.clear();
    EXPECT_EQ(index.lifecycle_counts(), Index::LifecycleCounts{});
    index.insert(replacement);
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({replacement}));
}

TEST(ActivationResidencyIndex, ConcurrentChunkTransitionsMatchTableAndNotifyOnlyOnSuccess) {
    constexpr std::array states{ChunkState::Unloaded,
                                ChunkState::Loading,
                                ChunkState::Idle,
                                ChunkState::Meshing,
                                ChunkState::Ready,
                                ChunkState::Unloading,
                                static_cast<ChunkState>(255)};
    constexpr std::array<std::array<bool, 7>, 7> allowed{{
        {true, true, false, false, false, false, false},
        {false, true, true, false, false, true, false},
        {false, false, true, true, false, true, false},
        {false, false, false, true, true, true, false},
        {false, false, false, true, true, true, false},
        {true, false, false, false, false, true, false},
        {false, false, false, false, false, false, true},
    }};
    for (std::size_t from = 0; from < states.size(); ++from) {
        for (std::size_t to = 0; to < states.size(); ++to) {
            SCOPED_TRACE(::testing::Message() << from << " -> " << to);
            Chunk chunk(IVec3(0));
            chunk.set_state(states[from]);
            auto changes = std::make_shared<ChunkLifecycleChanges>();
            chunk.bind_lifecycle_changes(changes);
            std::array<bool, 4> results{};
            std::barrier start(5);
            {
                std::array<std::jthread, 4> workers;
                for (std::size_t worker = 0; worker < workers.size(); ++worker) {
                    workers[worker] = std::jthread([&, worker]() {
                        start.arrive_and_wait();
                        results[worker] = chunk.try_set_state(states[from], states[to]);
                    });
                }
                start.arrive_and_wait();
            }
            const auto winners = std::count(results.begin(), results.end(), true);
            const auto expected_winners = allowed[from][to] ? (from == to ? 4 : 1) : 0;
            EXPECT_EQ(winners, expected_winners);
            EXPECT_EQ(Chunk::is_valid_state_transition(states[from], states[to]),
                      allowed[from][to]);
            EXPECT_EQ(chunk.get_state(), allowed[from][to] ? states[to] : states[from]);
            std::unordered_set<ChunkID> pending;
            changes->take(pending);
            EXPECT_EQ(pending.size(), allowed[from][to] ? 1u : 0u);
            if (allowed[from][to]) {
                EXPECT_TRUE(pending.contains(chunk.get_id()));
            }
            // Unconditional setters notify even when writing the current state.
            chunk.set_state(chunk.get_state());
            changes->take(pending);
            EXPECT_EQ(pending, std::unordered_set<ChunkID>{chunk.get_id()});
            chunk.bind_lifecycle_changes(nullptr);
        }
    }
}

TEST(ActivationResidencyIndex, MismatchedChunkTransitionsLeaveStateAndNotificationsUnchanged) {
    constexpr std::array states{ChunkState::Unloaded,
                                ChunkState::Loading,
                                ChunkState::Idle,
                                ChunkState::Meshing,
                                ChunkState::Ready,
                                ChunkState::Unloading,
                                static_cast<ChunkState>(255)};
    Chunk chunk(IVec3(0));
    auto changes = std::make_shared<ChunkLifecycleChanges>();
    chunk.bind_lifecycle_changes(changes);
    std::unordered_set<ChunkID> pending;
    for (const auto current : states) {
        chunk.set_state(current);
        changes->take(pending);
        for (const auto expected : states) {
            if (expected == current) {
                continue;
            }
            for (const auto next : states) {
                EXPECT_FALSE(chunk.try_set_state(expected, next));
                EXPECT_EQ(chunk.get_state(), current);
                changes->take(pending);
                EXPECT_TRUE(pending.empty());
            }
        }
    }
    chunk.bind_lifecycle_changes(nullptr);
}

TEST(ActivationResidencyIndex, DirectStateWritersCoalesceAndRefusalsLeaveCensusUnchanged) {
    Index index;
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    index.insert(chunk);
    const auto before = index.counters().lifecycle_chunk_visits;
    EXPECT_FALSE(chunk->try_set_state(ChunkState::Ready, ChunkState::Meshing));
    EXPECT_FALSE(chunk->try_set_state(ChunkState::Unloaded, ChunkState::Ready));
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, before);
    ASSERT_TRUE(chunk->try_set_state(ChunkState::Unloaded, ChunkState::Loading));
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
    EXPECT_EQ(index.counters().lifecycle_chunk_visits - before, 1u);
    const auto coalesced_before = index.counters().lifecycle_chunk_visits;
    // 4096 transitions of one participant must still drain one changed ID.
    for (int step = 0; step < 4096; ++step)
        chunk->set_state(step % 2 == 0 ? ChunkState::Ready : ChunkState::Idle);
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
    EXPECT_EQ(index.counters().lifecycle_chunk_visits - coalesced_before, 1u);
    // Identical IDs in different worlds retain independent bindings and counts.
    auto other = std::make_shared<Chunk>(chunk->get_coords());
    {
        Index second;
        second.insert(other);
        chunk->set_state(ChunkState::Loading);
        other->set_state(ChunkState::Meshing);
        EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus({chunk}));
        EXPECT_EQ(second.lifecycle_counts(), FullLifecycleCensus({other}));
    }
    other->set_state(ChunkState::Ready); // destruction unregisters borrowed pointers
    chunk->set_state(ChunkState::Ready); // queued before retirement
    index.erase(*chunk);
    chunk->set_state(ChunkState::Idle); // stale writer after retirement
    EXPECT_EQ(index.lifecycle_counts(), Index::LifecycleCounts{});
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, coalesced_before + 2u);
}

TEST(ActivationResidencyIndex, SettledLifecycleReadsVisitOnlyChangedResidents) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    // Real owner update path, two resident counts, eight settled frames each.
    for (const int radius : {1, 2}) {
        SHIELD_WorldSystem world(nullptr, nullptr, params, 12345);
        world.debug_set_streaming_radius_cap(radius);
        entt::registry registry;
        const Vec3 anchor(0.25f, 7.0f, 0.25f);
        int quiet_frames = 0;
        for (int frame = 0; frame < 128 && quiet_frames < 8; ++frame) {
            const auto before = world.activation_index_counters();
            world.update(registry, {anchor}, nullptr, false);
            ExpectLifecycleStats(world);
            world.wait_for_streaming_jobs();
            const auto after = world.activation_index_counters();
            if (after.lifecycle_chunk_visits == before.lifecycle_chunk_visits)
                ++quiet_frames;
            else
                quiet_frames = 0;
        }
        ASSERT_EQ(quiet_frames, 8);
        ASSERT_GE(world.snapshot_streamed_chunks().size(), 15u);
        for (int frame = 0; frame < 8; ++frame) {
            const auto before = world.activation_index_counters();
            world.update(registry, {anchor}, nullptr, false);
            const auto after = world.activation_index_counters();
            EXPECT_EQ(after.lifecycle_snapshots - before.lifecycle_snapshots, 2u);
            EXPECT_EQ(after.lifecycle_chunk_visits, before.lifecycle_chunk_visits);
            ExpectLifecycleStats(world);
        }
        world.clear_world(nullptr);
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        ExpectLifecycleStats(world);
    }
}

TEST(ActivationResidencyIndex, LifecycleCensusWorkAtResidentLimitIsDeltaBounded) {
    Index index;
    std::vector<std::shared_ptr<Chunk>> chunks;
    constexpr int resident_limit = 8192;
    chunks.reserve(resident_limit);
    for (int x = 0; x < resident_limit; ++x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->set_state(ChunkState::Loading);
        index.insert(chunk);
        chunks.push_back(std::move(chunk));
    }
    const auto before = index.counters().lifecycle_chunk_visits;
    for (int frame = 0; frame < 8; ++frame) {
        EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus(chunks));
        EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus(chunks));
    }
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, before);
    chunks.front()->set_state(ChunkState::Ready);
    chunks.back()->set_state(ChunkState::Idle);
    EXPECT_EQ(index.lifecycle_counts(), FullLifecycleCensus(chunks));
    EXPECT_EQ(index.counters().lifecycle_chunk_visits - before, 2u);
}

TEST(ActivationResidencyIndex, CollisionCandidatesTrackOnlyCurrentEligibleResidentsInIdOrder) {
    Index index;
    EXPECT_TRUE(index.collision_candidates().empty());
    std::vector<std::shared_ptr<Chunk>> chunks;
    // Reverse insertion must not determine body allocation order. Include every
    // mesh-presence, LOD, state and installed-body eligibility combination.
    for (int x = 31; x >= 0; --x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->set_state(ChunkState::Ready);
        chunk->current_lod.store(0);
        chunk->mesh_vertices.resize(1);
        chunk->mesh_indices.resize(1);
        index.insert(chunk);
        chunks.push_back(chunk);
    }
    ASSERT_EQ(index.collision_candidates().size(), chunks.size());
    EXPECT_TRUE(
        std::is_sorted(index.collision_candidates().begin(), index.collision_candidates().end()));
    const auto before = index.counters().lifecycle_chunk_visits;
    for (int frame = 0; frame < 8; ++frame) {
        (void)index.lifecycle_counts();
        EXPECT_EQ(index.collision_candidates().size(), chunks.size());
    }
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, before);
    for (const auto& chunk : chunks) {
        for (const auto state : {ChunkState::Ready, ChunkState::Idle}) {
            for (const int lod : {-1, 0, 1}) {
                for (unsigned geometry = 0; geometry < 4; ++geometry) {
                    for (const bool installed : {false, true}) {
                        chunk->set_state(state);
                        chunk->current_lod.store(lod);
                        chunk->mesh_vertices.resize((geometry & 1u) != 0u ? 1u : 0u);
                        chunk->mesh_indices.resize((geometry & 2u) != 0u ? 1u : 0u);
                        chunk->has_collision.store(installed);
                        index.observe_lifecycle(*chunk);
                        EXPECT_EQ(index.collision_candidates().contains(chunk->get_id()),
                                  state == ChunkState::Ready && lod == 0 && geometry == 3u &&
                                      !installed);
                    }
                }
            }
        }
    }
    auto replacement = std::make_shared<Chunk>(chunks.front()->get_coords());
    index.insert(replacement);
    chunks.front()->set_state(ChunkState::Ready);
    chunks.front()->current_lod.store(0);
    chunks.front()->has_collision.store(false);
    index.observe_lifecycle(*chunks.front()); // stale producer cannot enqueue work
    EXPECT_TRUE(index.collision_candidates().empty());
    for (const auto& chunk : chunks)
        index.erase(*chunk);
    index.clear();
    EXPECT_TRUE(index.collision_candidates().empty());
}

TEST(ActivationResidencyIndex, CollisionBodyIdsDoNotDependOnResidentInsertionOrder) {
    std::vector<std::pair<ChunkID, JPH::BodyID>> expected;
    std::vector<std::pair<ChunkID, JPH::BodyID>> expected_reused;
    // Two batches exercise the 16-attempt tick bound without generation jobs.
    for (const bool reverse : {false, true}) {
        Systems::PhysicsSystem physics;
        physics.startup();
        SHIELD_WorldSystem world(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 42);
        entt::registry registry;
        for (int item = 0; item < 18; ++item) {
            const int x = reverse ? 17 - item : item;
            auto chunk = std::make_shared<Chunk>(IVec3(x % 6, 0, x / 6));
            chunk->set_state(ChunkState::Ready);
            chunk->current_lod.store(0);
            chunk->mesh_vertices.resize(1);
            chunk->mesh_indices.resize(1);
            chunk->heightmap_data.assign((CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1), 5.0f);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        }
        std::vector<std::pair<ChunkID, JPH::BodyID>> actual;
        const auto census_visits = world.activation_index_counters().lifecycle_chunk_visits;
        world.update(registry, std::vector<Vec3>{}, &physics, false);
        ASSERT_TRUE(physics.capture_chunk_collision_owners(actual));
        ASSERT_EQ(actual.size(), 16u);
        EXPECT_EQ(world.activation_index_counters().lifecycle_chunk_visits, census_visits);
        world.update(registry, std::vector<Vec3>{}, &physics, false);
        ASSERT_TRUE(physics.capture_chunk_collision_owners(actual));
        ASSERT_EQ(actual.size(), 18u);
        EXPECT_EQ(world.activation_index_counters().lifecycle_chunk_visits, census_visits);
        if (reverse)
            EXPECT_EQ(actual, expected);
        else
            expected = actual;

        world.clear_world(&physics);
        ASSERT_TRUE(physics.capture_chunk_collision_owners(actual));
        ASSERT_TRUE(actual.empty());
        // Reuse also observes retirement order and an already drained dirty flag.
        auto next = std::make_shared<Chunk>(IVec3(0, 0, 0));
        next->set_state(ChunkState::Ready);
        next->current_lod.store(0);
        next->mesh_vertices.resize(1);
        next->mesh_indices.resize(1);
        ASSERT_TRUE(world.adopt_streamed_chunk(next));
        // Incomplete collision data must retain eligible work across updates.
        world.update(registry, std::vector<Vec3>{}, &physics, false);
        EXPECT_FALSE(next->has_collision.load());
        ASSERT_TRUE(physics.capture_chunk_collision_owners(actual));
        EXPECT_TRUE(actual.empty());
        next->heightmap_data.assign((CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1), 5.0f);
        world.update(registry, std::vector<Vec3>{}, &physics, false);
        ASSERT_TRUE(physics.capture_chunk_collision_owners(actual));
        ASSERT_EQ(actual.size(), 1u);
        if (reverse)
            EXPECT_EQ(actual, expected_reused);
        else
            expected_reused = actual;
    }
}

TEST(ActivationResidencyIndex, CollisionRefreshPreservesPendingLifecycleCensus) {
    Index index;
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    chunk->current_lod.store(0);
    chunk->mesh_vertices.resize(1);
    chunk->mesh_indices.resize(1);
    index.insert(chunk);
    const auto visits = index.counters().lifecycle_chunk_visits;
    for (const bool installed : {true, false, false}) {
        chunk->has_collision.store(installed);
        index.observe_collision(*chunk);
        EXPECT_EQ(index.collision_candidates().contains(chunk->get_id()), !installed);
        EXPECT_EQ(index.counters().lifecycle_chunk_visits, visits);
    }
    // A collision refresh must leave an already queued state change for the census.
    chunk->set_state(ChunkState::Idle);
    index.observe_collision(*chunk);
    EXPECT_TRUE(index.collision_candidates().empty());
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, visits);
    EXPECT_EQ(index.lifecycle_counts().idle_chunks, 1u);
    EXPECT_EQ(index.counters().lifecycle_chunk_visits, visits + 1u);
    auto replacement = std::make_shared<Chunk>(chunk->get_coords());
    index.insert(replacement);
    chunk->set_state(ChunkState::Ready);
    index.observe_collision(*chunk); // A stale producer cannot enqueue the replacement.
    EXPECT_TRUE(index.collision_candidates().empty());
    index.clear();
    index.observe_collision(*chunk); // An absent resident cannot enqueue work either.
    EXPECT_TRUE(index.collision_candidates().empty());
}

TEST(ActivationResidencyIndex, EveryContentVersionInvalidatesItsSpan) {
    Index index;
    int samples = 0;
    int height = 2;
    auto sampler = [&](int, int) {
        ++samples;
        return Index::SurfaceSpan{
            .min_y = height, .max_y = height + 2, .center_y = height + 1, .biome_id = 7};
    };
    EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, 2);
    EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, 2);
    EXPECT_EQ(samples, 1);
    for (int version = 1; version <= 40; ++version) {
        height += 3;
        index.content_changed(IVec3(-32, version % 3, 31));
        EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, height);
        EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, height);
        const auto& column = index.columns().at(Index::column_key(-32, 31));
        EXPECT_EQ(column.content_version, static_cast<std::uint64_t>(version));
        EXPECT_EQ(column.span_version, column.content_version);
    }
    EXPECT_EQ(samples, 41);
    // Another column's content never invalidates this one.
    index.content_changed(IVec3(32, 0, -31));
    EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, height);
    EXPECT_EQ(samples, 41);
    index.invalidate_spans();
    EXPECT_EQ(index.surface_span(-32, 31, sampler).min_y, height);
    EXPECT_EQ(samples, 42);
    EXPECT_EQ(index.counters().span_cache_misses, 42u);
    EXPECT_EQ(index.counters().span_cache_hits, 42u);
}

TEST(ActivationResidencyIndex, TravelReclaimsColumnsAfterResidencyAndWantedRemoval) {
    Index index;
    const auto sampler = [](int, int) {
        return Index::SurfaceSpan{};
    };
    // Fixture bound: 128 columns, two residents and two wanted entries per stop.
    // Exercise both removal orders, including a cache-only sampled column.
    for (int x = 0; x < 128; ++x) {
        SCOPED_TRACE(x);
        const auto lower = std::make_shared<Chunk>(IVec3(x, 0, 0));
        const auto upper = std::make_shared<Chunk>(IVec3(x, 1, 0));
        const std::vector<Candidate> wanted{
            Candidate{.coords = lower->get_coords(), .surface = true},
            Candidate{.coords = upper->get_coords(), .surface = true}};
        (void)index.surface_span(x, 0, sampler);
        (void)index.surface_span(x, 1, sampler);
        index.replace_wanted(wanted);
        ASSERT_EQ(index.columns().size(), 1u);
        index.insert(lower);
        index.insert(upper);
        index.erase(*lower);
        EXPECT_EQ(index.columns().size(), 1u);
        EXPECT_EQ(index.resident_columns().size(), 1u);
        ExpectPending(index, wanted, {upper->get_id()});
        if (x % 2 == 0) {
            index.erase(*upper);
            EXPECT_EQ(index.columns().size(), 1u);
            EXPECT_TRUE(index.resident_columns().empty());
            ExpectPending(index, wanted, {});
            index.replace_wanted({});
        } else {
            index.replace_wanted({});
            EXPECT_EQ(index.columns().size(), 1u);
            index.erase(*upper);
        }
        EXPECT_TRUE(index.columns().empty());
        EXPECT_TRUE(index.resident_columns().empty());
        EXPECT_TRUE(index.pending().empty());
        EXPECT_EQ(index.surface_pending(), 0u);
        // A repeated removal must not recreate a column or stale cache key.
        index.erase(*upper);
        index.replace_wanted({});
        EXPECT_TRUE(index.columns().empty());
        index.clear_dirty_columns();
    }
    // Reset/replacement must forget both resident and cache-only bookkeeping.
    const auto adopted = std::make_shared<Chunk>(IVec3(-1, 0, 0));
    index.insert(adopted);
    index.content_changed(adopted->get_coords());
    (void)index.surface_span(-2, 0, sampler);
    index.replace_wanted({Candidate{.coords = IVec3(-2, 0, 0)}});
    index.clear();
    EXPECT_TRUE(index.columns().empty());
    EXPECT_TRUE(index.resident_columns().empty());
    EXPECT_TRUE(index.pending().empty());
    EXPECT_TRUE(index.dirty_columns().empty());
    index.insert(adopted);
    index.replace_wanted({});
    ASSERT_EQ(index.columns().size(), 1u);
    index.erase(*adopted);
    EXPECT_TRUE(index.columns().empty());
}

Index::SurfaceSpan FullScanSpan(const SHIELD_WorldSystem& world, int x, int z) {
    const float base_x = static_cast<float>(x * CHUNK_SIZE_X);
    const float base_z = static_cast<float>(z * CHUNK_SIZE_Z);
    const std::array<Vec3, 5> positions{
        Vec3(base_x + CHUNK_SIZE_X * 0.5f, 0, base_z + CHUNK_SIZE_Z * 0.5f),
        Vec3(base_x, 0, base_z),
        Vec3(base_x + CHUNK_SIZE_X, 0, base_z),
        Vec3(base_x, 0, base_z + CHUNK_SIZE_Z),
        Vec3(base_x + CHUNK_SIZE_X, 0, base_z + CHUNK_SIZE_Z)};
    std::array<float, 5> xs{};
    std::array<float, 5> zs{};
    std::array<float, 5> heights{};
    for (std::size_t sample = 0; sample < positions.size(); ++sample) {
        xs[sample] = positions[sample].x;
        zs[sample] = positions[sample].z;
    }
    // The public position sampler always applies complete shaping. Legacy
    // activation omits four optional features, so build an independent sampler
    // with those features disabled instead of consulting the production span cache.
    // Only the legacy shaped fixture needs this fallback; each call samples five points.
    const auto& params = world.get_params();
    std::unique_ptr<SHIELD_WorldSystem> legacy_sampler;
    if (params.surface_sampling_revision < Systems::kSurfaceSamplingRevision &&
        (params.biome_relief_enabled || params.cliffs_enabled || params.lakes_enabled ||
         params.surface_breaks_enabled)) {
        auto legacy_params = params;
        legacy_params.biome_relief_enabled = false;
        legacy_params.cliffs_enabled = false;
        legacy_params.lakes_enabled = false;
        legacy_params.surface_breaks_enabled = false;
        legacy_sampler =
            std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, legacy_params, world.get_seed());
    }
    const auto& sampler = legacy_sampler ? *legacy_sampler : world;
    sampler.ComputeShapedHeightsAtPositions(xs.data(), zs.data(), heights.size(), heights.data());
    Index::SurfaceSpan span;
    for (std::size_t sample = 0; sample < positions.size(); ++sample) {
        const int y =
            static_cast<int>(std::floor(heights[sample] / static_cast<float>(CHUNK_SIZE_Y)));
        if (sample == 0) {
            span.min_y = y;
            span.max_y = y;
            span.center_y = y;
        } else {
            span.min_y = std::min(span.min_y, y);
            span.max_y = std::max(span.max_y, y);
        }
    }
    return span;
}

// The full-scan oracle has no access to the production cache or residency index.
std::vector<Candidate>
FullScan(const SHIELD_WorldSystem& world, const std::vector<Vec3>& anchors, int radius) {
    std::map<ChunkID, Candidate> candidates;
    const auto add = [&](const IVec3& coords, bool surface, int dx, int dz, int rank, bool cave) {
        const Candidate candidate{.coords = coords,
                                  .surface = surface,
                                  .ring_distance = std::max(std::abs(dx), std::abs(dz)),
                                  .horizontal_distance_sq = dx * dx + dz * dz,
                                  .vertical_rank = rank,
                                  .interior_focus = cave};
        const auto [it, inserted] = candidates.emplace(Chunk::calculate_id(coords), candidate);
        if (!inserted) {
            it->second.ring_distance = std::min(it->second.ring_distance, candidate.ring_distance);
            it->second.horizontal_distance_sq =
                std::min(it->second.horizontal_distance_sq, candidate.horizontal_distance_sq);
            it->second.vertical_rank = std::min(it->second.vertical_rank, rank);
            it->second.interior_focus = it->second.interior_focus || cave;
        }
    };
    for (const auto& anchor : anchors) {
        const IVec3 center(static_cast<int>(std::floor(anchor.x / CHUNK_SIZE_X)),
                           static_cast<int>(std::floor(anchor.y / CHUNK_SIZE_Y)),
                           static_cast<int>(std::floor(anchor.z / CHUNK_SIZE_Z)));
        if (center.y < FullScanSpan(world, center.x, center.z).min_y - 1) {
            const int cave_radius = std::min(radius, 8);
            const int cave_height = std::min(cave_radius, 4);
            for (int dz = -cave_radius; dz <= cave_radius; ++dz)
                for (int dx = -cave_radius; dx <= cave_radius; ++dx)
                    for (int dy = -cave_height; dy <= cave_height; ++dy)
                        add(center + IVec3(dx, dy, dz), false, dx, dz, std::abs(dy), true);
        }
        for (int dz = -radius; dz <= radius; ++dz) {
            for (int dx = -radius; dx <= radius; ++dx) {
                if (dx * dx + dz * dz > radius * radius)
                    continue;
                const auto span = FullScanSpan(world, center.x + dx, center.z + dz);
                for (int y = span.min_y; y <= span.max_y; ++y)
                    add(IVec3(center.x + dx, y, center.z + dz),
                        true,
                        dx,
                        dz,
                        std::abs(y - span.center_y),
                        false);
                const int ring = std::max(std::abs(dx), std::abs(dz));
                if (ring <= 12) {
                    const int rank = ring <= 4 ? 1 : 2;
                    add(IVec3(center.x + dx, span.min_y - 1, center.z + dz),
                        false,
                        dx,
                        dz,
                        rank,
                        false);
                    add(IVec3(center.x + dx, span.max_y + 1, center.z + dz),
                        false,
                        dx,
                        dz,
                        rank,
                        false);
                }
            }
        }
    }
    std::vector<Candidate> result;
    for (const auto& [id, candidate] : candidates) {
        (void)id;
        if (!world.find_streamed_chunk(candidate.coords))
            result.push_back(candidate);
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return PriorityKey(a) < PriorityKey(b);
    });
    return result;
}

class ActivationFullScanParity : public testing::TestWithParam<unsigned> {};

bool FullScanRetains(const SHIELD_WorldSystem& world,
                     const IVec3& coords,
                     const std::vector<Vec3>& anchors,
                     int radius) {
    bool horizontal = false;
    for (const auto& anchor : anchors) {
        const IVec3 center(static_cast<int>(std::floor(anchor.x / CHUNK_SIZE_X)),
                           static_cast<int>(std::floor(anchor.y / CHUNK_SIZE_Y)),
                           static_cast<int>(std::floor(anchor.z / CHUNK_SIZE_Z)));
        const auto delta = coords - center;
        if (std::abs(delta.x) > radius + 2 || std::abs(delta.z) > radius + 2)
            continue;
        horizontal = true;
        if (delta.y <= RENDER_DISTANCE_UP + 2 && delta.y >= -RENDER_DISTANCE_DOWN - 2)
            return true;
    }
    if (!horizontal)
        return false;
    const auto span = FullScanSpan(world, coords.x, coords.z);
    return coords.y >= span.min_y - 1 && coords.y <= span.max_y + 1;
}

TEST_P(ActivationFullScanParity, RandomEditsAnchorMotionAndRegionCrossings) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 40.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, static_cast<int>(GetParam()));
    world.debug_set_streaming_radius_cap(2);
    entt::registry registry;
    std::mt19937 random(GetParam());
    std::int64_t tick = 0;
    int dig_changes = 0;
    int fill_changes = 0;
    // Fixture bound: sixteen activation passes at radius two, two anchors at most.
    for (int iteration = 0; iteration < 16; ++iteration) {
        SCOPED_TRACE(iteration);
        // Cross both signs of a 32-column region boundary; retain poses on alternate passes.
        const int offset = (iteration / 4) % 2 == 0 ? 31 : -33;
        const float x = static_cast<float>(offset * CHUNK_SIZE_X) + 0.25f;
        const float z =
            static_cast<float>((offset + static_cast<int>(random() % 3u)) * CHUNK_SIZE_Z) + 0.25f;
        const float height = world.GetTerrainHeightAt(x, z);
        std::vector<Vec3> anchors{Vec3(x, height + (iteration % 5 == 0 ? -80.0f : 2.0f), z)};
        if (iteration % 3 != 0)
            anchors.emplace_back(x + CHUNK_SIZE_X, height + 2.0f, z);
        if (iteration > 0) {
            auto editable = world.snapshot_streamed_chunks();
            std::sort(editable.begin(), editable.end(), [](const auto& a, const auto& b) {
                return a->get_id() < b->get_id();
            });
            for (const auto& chunk : editable) {
                if (chunk->sdf_data.empty())
                    continue;
                const Vec3 position = (Vec3(chunk->get_coords()) + 0.5f) *
                                      Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                const bool fill = iteration % 2 == 0;
                const int edited = world.EditTerrainVoxel(position, 1.5f, fill, nullptr);
                if (edited != 0) {
                    if (fill)
                        fill_changes += edited;
                    else
                        dig_changes += edited;
                    break;
                }
            }
        }
        for (int frame = 0; frame < 3; ++frame) {
            world.begin_tick(tick++);
            world.update(registry, anchors, nullptr);
            world.wait_for_streaming_jobs();
        }
        const auto expected = FullScan(world, anchors, 2);
        std::set<ChunkID> expected_residency;
        for (const auto& chunk : world.snapshot_streamed_chunks()) {
            if (FullScanRetains(world, chunk->get_coords(), anchors, 2))
                expected_residency.insert(chunk->get_id());
        }
        world.begin_tick(tick++);
        world.update(registry, anchors, nullptr);
        const auto stats = world.get_last_streaming_budget_stats();
        EXPECT_EQ(stats.generation_candidates, expected.size());
        const auto actual = world.generation_queue_prefix(1024);
        ASSERT_EQ(actual.size(), stats.scheduled_generation);
        ASSERT_LE(actual.size(), expected.size());
        for (std::size_t index = 0; index < actual.size(); ++index) {
            EXPECT_EQ(actual[index], expected[index].coords);
            if (FullScanRetains(world, expected[index].coords, anchors, 2))
                expected_residency.insert(Chunk::calculate_id(expected[index].coords));
        }
        std::set<ChunkID> actual_residency;
        for (const auto& chunk : world.snapshot_streamed_chunks())
            actual_residency.insert(chunk->get_id());
        EXPECT_EQ(actual_residency, expected_residency);
        const auto updates_before_workers = world.activation_index_counters().index_updates;
        world.quiesce_streaming_jobs_for_save();
        EXPECT_EQ(world.activation_index_counters().index_updates, updates_before_workers);
        EXPECT_EQ(world.generation_queue_prefix(1024), actual);
        world.wait_for_streaming_jobs();
    }
    EXPECT_GT(dig_changes, 0);
    EXPECT_GT(fill_changes, 0);
}

TEST(ActivationResidencyIndex, LifecycleCensusPreservesScriptedSelectionAndOrder) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(2);
    entt::registry registry;
    const Vec3 anchor(0.25f, 7.0f, 0.25f);
    const Vec3 crossed = anchor + Vec3(CHUNK_SIZE_X, 0, 0);
    const std::vector<std::vector<Vec3>> script{{anchor},
                                                {anchor},
                                                {anchor + Vec3(0.125f, 0, 0)},
                                                {crossed},
                                                {crossed, anchor + Vec3(0, 0, CHUNK_SIZE_Z)},
                                                {crossed}};
    std::int64_t tick = 0;
    // Radius two settles in fewer than 32 explicitly drained updates. Keep
    // activation alignment so every script entry ends at the fourth update.
    for (int frame = 0; frame < 32; ++frame) {
        world.begin_tick(tick++);
        world.update(registry, {anchor}, nullptr, false);
        world.wait_for_streaming_jobs();
    }
    ASSERT_TRUE(world.get_streaming_telemetry_stats().quiescent());
    // Six activation intervals: settled, exact sub-chunk motion, crossing,
    // overlapping anchors and anchor removal. All worker results drain explicitly.
    for (const auto& anchors : script) {
        for (int frame = 0; frame < 3; ++frame) {
            world.begin_tick(tick++);
            world.update(registry, anchors, nullptr, false);
            ExpectLifecycleStats(world);
            world.wait_for_streaming_jobs();
        }
        const auto expected = FullScan(world, anchors, 2);
        const auto before = world.activation_index_counters();
        world.begin_tick(tick++);
        world.update(registry, anchors, nullptr, false);
        ExpectLifecycleStats(world);
        EXPECT_EQ(
            world.activation_index_counters().lifecycle_snapshots - before.lifecycle_snapshots, 2u);
        const auto& stats = world.get_last_streaming_budget_stats();
        EXPECT_EQ(stats.generation_candidates, expected.size());
        const auto actual = world.generation_queue_prefix(1024);
        ASSERT_EQ(actual.size(), stats.scheduled_generation);
        ASSERT_LE(actual.size(), expected.size());
        for (std::size_t index = 0; index < actual.size(); ++index) {
            EXPECT_EQ(actual[index], expected[index].coords);
        }
        world.quiesce_streaming_jobs_for_save();
        EXPECT_EQ(world.generation_queue_prefix(1024), actual);
        world.wait_for_streaming_jobs();
    }
    world.update(registry, script.back(), nullptr, false);
    ExpectLifecycleStats(world);
    world.wait_for_streaming_jobs();

    Systems::PhysicsSystem physics;
    physics.startup();
    SHIELD_WorldSystem blocking_world(&jobs, nullptr, params, 12345);
    blocking_world.debug_set_streaming_radius_cap(2);
    ASSERT_TRUE(blocking_world.snapshot_streamed_chunks().empty());
    // Radius four covers 81 flat columns with three chunks each, all unbuilt.
    // The 243 jobs exceed the parallel backend's 128-job threshold even though
    // the asynchronous streaming cap is two. Collision radius zero still
    // requires physics for the center column.
    constexpr std::size_t kSurfaceChunks = 9u * 9u * 3u;
    for (int z = -4; z <= 4; ++z) {
        for (int x = -4; x <= 4; ++x) {
            const auto span = FullScanSpan(blocking_world, x, z);
            ASSERT_EQ(span.min_y, 0);
            ASSERT_EQ(span.max_y, 0);
        }
    }
    EXPECT_FALSE(blocking_world.EnsureSurfaceReadyNear(anchor, nullptr, 4, 0));
    EXPECT_TRUE(blocking_world.snapshot_streamed_chunks().empty());
    EXPECT_EQ(blocking_world.activation_index_counters().lifecycle_chunk_visits, 0u);
    ASSERT_TRUE(blocking_world.EnsureSurfaceReadyNear(anchor, &physics, 4, 0));
    const auto built_chunks = blocking_world.snapshot_streamed_chunks();
    ASSERT_EQ(built_chunks.size(), kSurfaceChunks);
    for (const auto& chunk : built_chunks) {
        EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
        EXPECT_EQ(chunk->pending_lod.load(std::memory_order_acquire), -1);
    }
    const auto center = blocking_world.find_streamed_chunk(IVec3(0));
    ASSERT_TRUE(center);
    EXPECT_TRUE(center->has_collision.load());
    // Census containers consume worker notifications only after all joins.
    blocking_world.update(registry, {anchor}, nullptr, false);
    ExpectLifecycleStats(blocking_world);
}

INSTANTIATE_TEST_SUITE_P(FixedSeeds, ActivationFullScanParity, testing::Values(12345u, 424242u));

TEST(ActivationResidencyIndex, GeneratedCliffHeightmapsPreserveFullScanActivationPolicy) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 21.0f;
    params.cliffs_enabled = true;
    params.cliff_threshold = -2.0f;
    params.cliff_step = 64.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    for (int column = 0; column < 3; ++column) {
        const std::vector<Vec3> anchors{
            Vec3(static_cast<float>(column * CHUNK_SIZE_X) + 8.0f, 23.0f, 8.0f)};
        for (int frame = 0; frame < 3; ++frame) {
            world.begin_tick(column * 4 + frame);
            world.update(registry, anchors, nullptr);
            world.wait_for_streaming_jobs();
        }
        const auto expected = FullScan(world, anchors, 1);
        world.begin_tick(column * 4 + 3);
        world.update(registry, anchors, nullptr);
        const auto actual = world.generation_queue_prefix(1024);
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t index = 0; index < actual.size(); ++index)
            EXPECT_EQ(actual[index], expected[index].coords);
        world.wait_for_streaming_jobs();
    }
}

TEST(ActivationResidencyIndex, StackedAnchorsScanOneSurfaceDiscAndKeepCavePriority) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(2);
    entt::registry registry;
    const std::vector<Vec3> anchors{{0.25f, 7, -1}, {1, 9, -2}, {2, -80, -3}, {3, 11, -4}};
    const auto expected = FullScan(world, anchors, 2);
    for (int frame = 0; frame < 4; ++frame) {
        world.begin_tick(0);
        world.update(registry, anchors, nullptr, false);
        world.quiesce_streaming_jobs_for_save();
    }
    // A radius-two disc has 13 columns. Eviction can also visit each
    // resident column in the five-by-five cave footprint once.
    EXPECT_LE(world.activation_index_counters().columns_scanned, 13u + 25u);
    const auto& stats = world.get_last_streaming_budget_stats();
    EXPECT_EQ(stats.target_surface_columns, 13u * anchors.size());
    EXPECT_EQ(stats.generation_candidates, expected.size());
    const auto actual = world.generation_queue_prefix(1024);
    ASSERT_FALSE(actual.empty());
    ASSERT_EQ(actual.size(), stats.scheduled_generation);
    ASSERT_LE(actual.size(), expected.size());
    for (std::size_t index = 0; index < actual.size(); ++index)
        EXPECT_EQ(actual[index], expected[index].coords);
    world.wait_for_streaming_jobs();
}

TEST(ActivationResidencyIndex, UnchangedWorldScansStayBoundedWhileBacklogDrains) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(8);
    entt::registry registry;
    const Vec3 anchor(0.25f, 7.0f, 0.25f);
    for (int frame = 0; frame < 4; ++frame) {
        world.begin_tick(0);
        world.update(registry, {anchor}, nullptr);
        world.quiesce_streaming_jobs_for_save();
    }
    const auto before = world.activation_index_counters();
    ASSERT_GT(before.columns_scanned, 0u);
    ASSERT_GT(before.span_cache_misses, 0u);
    ASSERT_GT(world.get_last_streaming_budget_stats().deferred_generation, 0u);
    for (int frame = 4; frame < 40; ++frame) {
        // Tick stays below publication. Workers may finish, but cannot alter
        // authority or the cache while the missing residency prefix drains.
        world.begin_tick(0);
        // Continuous motion in the same chunk must not enumerate its disc again.
        const Vec3 moving_anchor = anchor + Vec3(static_cast<float>(frame % 4) * 0.125f, 0, 0);
        world.update(registry, {moving_anchor}, nullptr);
        world.quiesce_streaming_jobs_for_save();
    }
    const auto after = world.activation_index_counters();
    // Radius eight has 197 columns. Only newly resident dirty columns need
    // one eviction visit; repeated wanted-disc and resident scans would exceed it.
    EXPECT_LE(after.columns_scanned - before.columns_scanned, 197u);
    EXPECT_EQ(after.span_cache_misses, before.span_cache_misses);
    EXPECT_GT(after.index_updates, before.index_updates);
    const auto resident = world.snapshot_streamed_chunks();
    EXPECT_EQ(resident.size(), 197u * 3u);
    EXPECT_TRUE(FullScan(world, {anchor}, 8).empty());
    for (int frame = 0; frame < 8; ++frame)
        world.update(registry, {anchor}, nullptr);
    EXPECT_EQ(world.activation_index_counters().columns_scanned, after.columns_scanned);
    EXPECT_EQ(world.activation_index_counters().index_updates, after.index_updates);
}

TEST(ActivationResidencyIndex, WorldContentChangesInvalidateSpansAtPublication) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    const Vec3 anchor(8.0f, 7.0f, 8.0f);
    for (int frame = 0; frame < 4; ++frame) {
        world.begin_tick(0);
        world.update(registry, {anchor}, nullptr);
    }
    const auto queued = world.generation_queue_prefix(1024);
    ASSERT_EQ(queued.size(), 15u);
    const auto dispatched = world.activation_index_counters();
    world.quiesce_streaming_jobs_for_save();
    EXPECT_EQ(world.activation_index_counters().index_updates, dispatched.index_updates);
    world.activate_due(7);
    EXPECT_EQ(world.generation_queue_prefix(1024), queued);
    EXPECT_EQ(world.activation_index_counters().index_updates, dispatched.index_updates);
    world.activate_due(8);
    EXPECT_TRUE(world.generation_queue_prefix(1024).empty());
    EXPECT_EQ(world.activation_index_counters().index_updates,
              dispatched.index_updates + queued.size());
    const auto published = world.activation_index_counters();
    EXPECT_GT(published.span_cache_misses, dispatched.span_cache_misses);
    world.begin_tick(8);
    world.update(registry, {anchor}, nullptr);
    world.wait_for_streaming_jobs();
    EXPECT_EQ(world.activation_index_counters().span_cache_misses, published.span_cache_misses);

    const auto generated = world.activation_index_counters();
    ASSERT_GT(world.EditTerrainVoxel(Vec3(8.0f, 5.0f, 8.0f), 1.5f, false, nullptr), 0);
    EXPECT_GT(world.activation_index_counters().index_updates, generated.index_updates);
    world.update(registry, {anchor}, nullptr);
    world.wait_for_streaming_jobs();
    EXPECT_GT(world.activation_index_counters().span_cache_misses, generated.span_cache_misses);

    const auto edited = world.activation_index_counters();
    params.height_offset += 32.0f;
    world.set_params(params);
    EXPECT_GT(world.activation_index_counters().index_updates, edited.index_updates);
    for (int frame = 0; frame < 4; ++frame) {
        world.update(registry, {anchor}, nullptr);
        world.wait_for_streaming_jobs();
    }
    EXPECT_GT(world.activation_index_counters().span_cache_misses, edited.span_cache_misses);
    EXPECT_TRUE(FullScan(world, {anchor}, 1).empty());

    // Loaded authority can carry edited heightmaps. It invalidates the cached
    // procedural span, and duplicate adoption must leave the index unchanged.
    const auto loaded = std::make_shared<Chunk>(IVec3(1, 20, 0));
    world.GenerateChunkData(*loaded);
    std::fill(loaded->heightmap_data.begin(), loaded->heightmap_data.end(), 1000.0f);
    loaded->mark_sdf_loaded_or_edited();
    loaded->set_state(ChunkState::Loading);
    const auto before_adoption = world.activation_index_counters();
    ASSERT_TRUE(world.adopt_streamed_chunk(loaded));
    EXPECT_EQ(world.activation_index_counters().index_updates, before_adoption.index_updates + 2u);
    EXPECT_FALSE(world.adopt_streamed_chunk(loaded));
    EXPECT_EQ(world.activation_index_counters().index_updates, before_adoption.index_updates + 2u);
    world.update(registry, {anchor}, nullptr);
    world.wait_for_streaming_jobs();
    EXPECT_GT(world.activation_index_counters().span_cache_misses,
              before_adoption.span_cache_misses);

    const auto before_seed = world.activation_index_counters();
    world.set_seed(424242);
    for (int frame = 0; frame < 4; ++frame) {
        world.update(registry, {anchor}, nullptr);
        world.wait_for_streaming_jobs();
    }
    EXPECT_GT(world.activation_index_counters().span_cache_misses, before_seed.span_cache_misses);
    EXPECT_TRUE(FullScan(world, {anchor}, 1).empty());
    world.clear_world(nullptr);
    EXPECT_TRUE(world.snapshot_streamed_chunks().empty());
    for (int frame = 0; frame < 4; ++frame) {
        world.update(registry, {anchor}, nullptr);
        world.wait_for_streaming_jobs();
    }
    EXPECT_FALSE(world.snapshot_streamed_chunks().empty());
    EXPECT_TRUE(FullScan(world, {anchor}, 1).empty());
}
TEST(ActivationResidencyIndex, CurrentRevisionPublishesCompleteGeneratedCliffSpans) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.surface_sampling_revision = Systems::kSurfaceSamplingRevision;
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 21.0f;
    params.cliffs_enabled = true;
    params.cliff_threshold = -2.0f;
    params.cliff_step = 64.0f;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    const Vec3 anchor(8.0f, world.GetTerrainHeightAt(8.0f, 8.0f) + 2.0f, 8.0f);
    // One bounded disc: five columns, each with the two vertical margins.
    for (int frame = 0; frame < 4; ++frame) {
        world.begin_tick(0);
        world.update(registry, {anchor}, nullptr);
    }
    const auto queued = world.generation_queue_prefix(1024);
    ASSERT_EQ(queued.size(), 15u);
    const auto dispatched = world.activation_index_counters();
    world.quiesce_streaming_jobs_for_save();
    EXPECT_EQ(world.activation_index_counters().index_updates, dispatched.index_updates);
    world.activate_due(8);
    const auto published = world.activation_index_counters();
    EXPECT_EQ(published.span_cache_misses, dispatched.span_cache_misses + queued.size());
    for (int frame = 0; frame < 4; ++frame) {
        world.begin_tick(8);
        world.update(registry, {anchor}, nullptr);
        world.wait_for_streaming_jobs();
    }
    EXPECT_EQ(world.activation_index_counters().span_cache_misses, published.span_cache_misses);
    EXPECT_TRUE(FullScan(world, {anchor}, 1).empty());
}

TEST(ActivationResidencyIndex, VoxelEditPreparationMaintainsResidencyAndPublication) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0.0f;
    params.height_offset = 5.0f;
    SHIELD_WorldSystem world(nullptr, nullptr, params, 12345);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    const Vec3 anchor(8.0f, 7.0f, 8.0f);
    const auto initial = world.activation_index_counters();
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(anchor, 0.0f));
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(anchor, 17.0f));
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(Vec3(32001.0f), 1.0f));
    EXPECT_TRUE(world.snapshot_streamed_chunks().empty());
    EXPECT_EQ(world.activation_index_counters().index_updates, initial.index_updates);

    // The sphere fits one chunk. Preparation inserts it and publishes its span
    // synchronously; subsequent activation must never leave it in the missing set.
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(anchor, 1.0f));
    ASSERT_EQ(world.snapshot_streamed_chunks().size(), 1u);
    const auto prepared = world.activation_index_counters();
    EXPECT_EQ(prepared.index_updates, initial.index_updates + 2u);
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(anchor, 1.0f));
    EXPECT_EQ(world.activation_index_counters().index_updates, prepared.index_updates);
    // Candidates are measured before generation, while FullScan below observes
    // the published result. Only the prepared chunk is resident at admission.
    const auto missing = FullScan(world, {anchor}, 1);
    ASSERT_EQ(missing.size(), 14u);
    for (int frame = 0; frame < 4; ++frame) {
        world.update(registry, {anchor}, nullptr);
        world.wait_for_streaming_jobs();
    }
    EXPECT_TRUE(FullScan(world, {anchor}, 1).empty());
    EXPECT_EQ(world.get_last_streaming_budget_stats().generation_candidates, missing.size());

    // Preparing a pre-existing authoritative full lattice must preserve both
    // the data and the cached span version.
    const auto loaded = world.find_streamed_chunk(IVec3(0));
    ASSERT_NE(loaded, nullptr);
    loaded->mark_sdf_loaded_or_edited();
    const auto saved_sdf = loaded->sdf_data;
    const auto settled = world.activation_index_counters();
    ASSERT_TRUE(world.PrepareTerrainVoxelEdit(anchor, 1.0f));
    EXPECT_EQ(loaded->sdf_data, saved_sdf);
    EXPECT_EQ(world.activation_index_counters().index_updates, settled.index_updates);
    loaded->sdf_data.resize(1);
    const auto partial_sdf = loaded->sdf_data;
    EXPECT_FALSE(world.PrepareTerrainVoxelEdit(anchor, 1.0f));
    EXPECT_EQ(loaded->sdf_data, partial_sdf);
    EXPECT_EQ(world.activation_index_counters().index_updates, settled.index_updates);
}
} // namespace
