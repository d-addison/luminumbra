#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "core/JobSystem.h"
#include "luminumbra_client/rendering/FarVolumeBuildQueue.h"
#include "luminumbra_client/rendering/FarVolumeHandoff.h"
#include "luminumbra_client/rendering/FarVolumeResidency.h"
#include "luminumbra_client/rendering/FarVolumeUpload.h"
#include "luminumbra_client/rendering/FarWorldDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldHandoffDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldOwnership.h"
#include "luminumbra_client/rendering/FarWorldWaterMesh.h"
#include "world/Chunk.h"
#include "world/FarEditedBake.h"
#include "world/FarFrozenObservation.h"
#include "world/FarTierTable.h"
#include "world/FarVolume.h"
#include "world/FarVolumeMemory.h"
#include "world/FarVolumeRuntime.h"
#include "world/FarVolumeTierMemory.h"
#include "world/FarVolumeTile.h"
#include "world/FarWantedSet.h"
#include "world/WorldStreamingState.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <latch>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
// The common_tests target enables checkpoints in the implementation, without
// exposing a production-header seam or adding production hot-path work.
struct AdmissionInterleave;
AdmissionInterleave*& ActiveAdmissionInterleave() {
    static thread_local AdmissionInterleave* active = nullptr;
    return active;
}
struct AdmissionInterleave {
    AdmissionInterleave(Luminumbra::World::FarVolumeMemoryLease& lease,
                        bool for_build,
                        bool at_rejection,
                        std::uint64_t release_bytes,
                        std::size_t releases,
                        unsigned checkpoint_phase = 0)
        : pressure(lease)
        , build(for_build)
        , rejection(at_rejection)
        , bytes(release_bytes)
        , remaining(releases)
        , phase(checkpoint_phase)
        , previous(std::exchange(ActiveAdmissionInterleave(), this)) {}
    ~AdmissionInterleave() {
        ActiveAdmissionInterleave() = previous;
    }
    Luminumbra::World::FarVolumeMemoryLease& pressure;
    bool build, rejection;
    std::uint64_t bytes;
    std::size_t remaining, calls = 0;
    unsigned phase;
    bool refuse = false;
    AdmissionInterleave* previous;
};
} // namespace

namespace Luminumbra::Rendering {
void FarVolumeResidencyAdmissionCheckpoint(std::size_t tier,
                                           bool build,
                                           bool rejection,
                                           unsigned phase) {
    auto* active = ActiveAdmissionInterleave();
    if (!active || tier != 4 || active->build != build || active->rejection != rejection ||
        active->phase != phase)
        return;
    ++active->calls;
    if (active->remaining != 0) {
        --active->remaining;
        if (active->refuse) {
            auto* pool = const_cast<World::FarVolumeMemoryPool*>(active->pressure.pool());
            if (pool)
                pool->RefuseAttemptsFrom(pool->attempts());
        }
        if (phase == 0) {
            active->pressure.Uncharge(active->bytes);
        } else {
            // A worker release bypasses the owner's temporary reservation bank.
            std::thread worker([&] { active->pressure.Uncharge(active->bytes); });
            worker.join();
        }
    }
}
} // namespace Luminumbra::Rendering

namespace {
Luminumbra::World::FarWorldAuthorityProducer::CaptureClock SourceCaptureClock() {
    return {[](const void*) noexcept -> std::uint64_t { return 0; }, nullptr, 1};
}

using namespace Luminumbra;
using namespace Luminumbra::World;
using namespace Luminumbra::Rendering;

FarVolumeResidencyLimits Limits() {
    FarVolumeResidencyLimits limits;
    limits.entry_slots.fill(6);
    for (auto& queue : limits.queues)
        queue = {8,
                 2,
                 {{131ULL * 131, 20'000'000},
                  {131'072, 16'384},
                  {1'048'576, 3'000'000, 300'000, 1'000'000}},
                 4ULL * 1024 * 1024};
    return limits;
}
FarTierBudgets Budgets() {
    FarTierBudgets budgets;
    budgets.bytes.fill(64ULL * 1024 * 1024);
    return budgets;
}
FarVolumeWantedRequest Wanted(FarTileKey key) {
    FarVolumeTileKey canonical;
    EXPECT_TRUE(ToFarVolumeTileKey(key, canonical));
    return {{1, 42, 0, key, 1, 1},
            {canonical, {}},
            0,
            std::make_shared<const FarWorldConstantWaterObservation>(42, false, 0.0f),
            FarWorldWaterBound{true, 0, 0}};
}
FarVolumeAuthority Authority(const FarVolumeWantedRequest& request, bool mixed = false) {
    const auto edge = FarTileEdgeMeters(request.identity.key.tier);
    const auto origin_x = double(request.identity.key.tx) * double(edge);
    const auto origin_z = double(request.identity.key.tz) * double(edge);
    return {
        request.identity.content_hash,
        static_cast<FarCaveMode>(request.identity.cave_policy),
        FarVolumeNumericProfile::RawFloat,
        [](std::int64_t, std::int64_t) { return 0.0f; },
        [mixed, origin_x, origin_z](const FarVolumePosition& p, float, std::uint32_t, FarCaveMode) {
            const auto local_x = double(p.x) - origin_x;
            const auto local_z = double(p.z) - origin_z;
            const bool column =
                mixed && local_x >= 0 && local_x <= 256 && local_z >= 0 && local_z <= 256;
            return FarVolumeSample{column ? float(p.y) + .25f : 3.0f, 7};
        }};
}
FarVolumeAuthorityProducer Producer(bool mixed = false) {
    return [mixed](const auto& request, auto&) {
        return Authority(request, mixed);
    };
}
FarVolumeResidentObservation Observation(const FarVolumeResidency& owner, FarTileKey key) {
    const auto value = owner.Observe(key);
    if (!value) {
        ADD_FAILURE() << "Missing resident observation";
        return {};
    }
    return *value;
}
void CheckFrameWork(const FarVolumeFrameResult& frame) {
    FarVolumeTierWork sum;
    for (const auto& tier : frame.tiers) {
        sum.build_attempts += tier.build_attempts;
        sum.dispatched += tier.dispatched;
        sum.completed += tier.completed;
        sum.upload_attempts += tier.upload_attempts;
        sum.uploaded += tier.uploaded;
        sum.upload_bytes += tier.upload_bytes;
        sum.successful_upload_bytes += tier.successful_upload_bytes;
        sum.rejected += tier.rejected;
        sum.evicted += tier.evicted;
    }
    EXPECT_EQ(sum.build_attempts, frame.build_attempts);
    EXPECT_EQ(sum.dispatched, frame.dispatched);
    EXPECT_EQ(sum.completed, frame.completed);
    EXPECT_EQ(sum.upload_attempts, frame.upload_attempts);
    EXPECT_EQ(sum.uploaded, frame.uploaded);
    EXPECT_EQ(sum.upload_bytes, frame.upload_bytes);
    EXPECT_EQ(sum.successful_upload_bytes, frame.successful_upload_bytes);
    EXPECT_EQ(sum.rejected, frame.rejected);
    EXPECT_EQ(sum.evicted, frame.evicted);
}
bool WaitReady(FarVolumeResidency& owner,
               std::span<const FarVolumeWantedRequest> requests,
               const FarVolumeAuthorityProducer& producer,
               std::size_t builds = 6) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        CheckFrameWork(owner.AdvanceFrame(0, 0, {builds, 0, 0}, producer, {}));
        bool ready = true;
        for (const auto& request : requests) {
            const auto state = owner.Observe(request.identity.key);
            ready = ready && state && state->eligibility == FarVolumeEligibility::Ready;
        }
        if (ready)
            return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
class Gpu final : public FarVolumeGpuAllocation {
public:
    explicit Gpu(std::uint64_t bytes)
        : count_(bytes) {}
    std::uint64_t bytes() const noexcept override {
        return count_;
    }

private:
    std::uint64_t count_;
};
FarVolumeUploadBackend Backend(std::size_t& calls) {
    return [&calls](const auto& mesh) {
        ++calls;
        return std::make_unique<Gpu>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                     mesh.indices.size() * sizeof(std::uint32_t));
    };
}
} // namespace

namespace {
struct MotionOrder {
    FarCameraMotion motion;
    std::size_t selected = 0;
};
class FarVolumeResidencyMotion : public ::testing::TestWithParam<MotionOrder> {};
} // namespace

TEST_P(FarVolumeResidencyMotion, BuildOrderIsDeterministicAndPreservesMembership) {
    const auto& [motion, selected] = GetParam();
    const std::array requests{Wanted({5, -1, 0}), Wanted({5, 1, 0})};
    const auto center = static_cast<double>(FarTileEdgeMeters(5)) / 2.0;
    JobSystem jobs;
    jobs.startup(2);
    for (unsigned repetition = 0; repetition < 2; ++repetition) {
        SCOPED_TRACE(repetition);
        FarVolumeTierMemory memory(Budgets());
        FarVolumeResidency owner(jobs, memory, Limits());
        auto manifest = requests;
        if (repetition != 0) {
            std::reverse(manifest.begin(), manifest.end());
        }
        ASSERT_TRUE(owner.ReplaceWanted(manifest));
        const auto frame = owner.AdvanceFrame(center, center, {1, 0, 0, motion}, Producer(), {});
        CheckFrameWork(frame);
        ASSERT_EQ(frame.dispatched, 1u);
        EXPECT_EQ(frame.build_attempts, 1u);
        const auto dispatched = owner.Observe(requests[selected].identity.key);
        const auto waiting = owner.Observe(requests[1 - selected].identity.key);
        ASSERT_TRUE(dispatched);
        ASSERT_TRUE(waiting);
        if (!dispatched || !waiting) {
            return;
        }
        EXPECT_EQ(dispatched->desired, requests[selected].identity);
        EXPECT_EQ(waiting->desired, requests[1 - selected].identity);
        EXPECT_TRUE(dispatched->eligibility == FarVolumeEligibility::Building ||
                    dispatched->eligibility == FarVolumeEligibility::Pending);
        EXPECT_EQ(waiting->eligibility, FarVolumeEligibility::Wanted);
        const auto snapshot = owner.Snapshot();
        std::size_t tracked = 0;
        for (const auto& tier : snapshot) {
            tracked += tier.wanted;
        }
        EXPECT_EQ(tracked, requests.size());
        EXPECT_EQ(snapshot[4].wanted, requests.size());
        EXPECT_FALSE(owner.Observe({5, 0, 0}));
    }
}

TEST_P(FarVolumeResidencyMotion, UploadOrderIsDeterministicAndPreservesDeferredReadyTile) {
    const auto& [motion, selected] = GetParam();
    const std::array requests{Wanted({5, -1, 0}), Wanted({5, 1, 0})};
    const auto center = static_cast<double>(FarTileEdgeMeters(5)) / 2.0;
    JobSystem jobs;
    jobs.startup(2);
    for (unsigned repetition = 0; repetition < 2; ++repetition) {
        SCOPED_TRACE(repetition);
        FarVolumeTierMemory memory(Budgets());
        FarVolumeResidency owner(jobs, memory, Limits());
        auto manifest = requests;
        if (repetition != 0) {
            std::reverse(manifest.begin(), manifest.end());
        }
        ASSERT_TRUE(owner.ReplaceWanted(manifest));
        ASSERT_TRUE(WaitReady(owner, requests, Producer(true)));
        const auto ready = owner.Observe(requests[selected].identity.key);
        ASSERT_TRUE(ready);
        if (!ready) {
            return;
        }
        ASSERT_GT(ready->ready_upload_bytes, 0u);
        EXPECT_EQ(ready->cpu_bytes, ready->ready_upload_bytes);
        std::size_t calls = 0;
        std::uint64_t compact_bytes = 0;
        const FarVolumeUploadBackend backend = [&](const FarVolumeRenderMesh& mesh) {
            ++calls;
            compact_bytes = 12u * mesh.vertices.size() + 4u * mesh.indices.size();
            EXPECT_EQ(FarVolumeRenderRetainedBytes(mesh), compact_bytes);
            return std::make_unique<Gpu>(compact_bytes);
        };
        const auto frame =
            owner.AdvanceFrame(center, center, {0, 1, 32ULL * 1024 * 1024, motion}, {}, backend);
        CheckFrameWork(frame);
        EXPECT_EQ(frame.upload_attempts, 1u);
        EXPECT_EQ(frame.uploaded, 1u);
        EXPECT_EQ(frame.upload_bytes, ready->ready_upload_bytes);
        EXPECT_EQ(frame.upload_bytes, compact_bytes);
        EXPECT_EQ(calls, 1u);
        const auto uploaded = owner.Observe(requests[selected].identity.key);
        const auto deferred = owner.Observe(requests[1 - selected].identity.key);
        ASSERT_TRUE(uploaded);
        ASSERT_TRUE(deferred);
        if (!uploaded || !deferred) {
            return;
        }
        EXPECT_EQ(uploaded->desired, requests[selected].identity);
        EXPECT_EQ(deferred->desired, requests[1 - selected].identity);
        EXPECT_EQ(uploaded->eligibility, FarVolumeEligibility::Settled);
        EXPECT_EQ(uploaded->gpu_bytes, compact_bytes);
        EXPECT_EQ(uploaded->cpu_bytes, 0u);
        EXPECT_EQ(deferred->eligibility, FarVolumeEligibility::Ready);
        EXPECT_EQ(owner.Snapshot()[4].wanted, requests.size());
    }
}

TEST_P(FarVolumeResidencyMotion, MotionDoesNotChangeGeometricEvictionOrder) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    const std::array initial{
        Wanted({5, -1, 0}), Wanted({5, 0, 0}), Wanted({4, -1, 0}), Wanted({4, 1, 0})};
    ASSERT_TRUE(owner.ReplaceWanted(initial));
    ASSERT_TRUE(WaitReady(owner, initial, Producer(true)));
    std::size_t calls = 0;
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 4, 32ULL * 1024 * 1024}, {}, Backend(calls)).uploaded,
              initial.size());
    const auto* retained = owner.Resource(initial[2].identity.key);
    ASSERT_NE(retained, nullptr);
    ASSERT_NE(owner.Resource(initial[3].identity.key), nullptr);
    auto* pool = memory.Pool(4);
    ASSERT_NE(pool, nullptr);
    auto added = Wanted({4, 0, 1});
    added.build_headroom_bytes = pool->limit() - pool->used() + 1;
    ASSERT_TRUE(
        owner.ReplaceWanted(std::array{initial[0], initial[1], initial[2], initial[3], added}));
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    // The positive tile is farther geometrically, even when travel favours it.
    const auto frame = owner.AdvanceFrame(
        0.4 * edge, 0.5 * edge, {1, 0, 0, GetParam().motion}, Producer(true), {});
    CheckFrameWork(frame);
    EXPECT_EQ(frame.dispatched, 1u);
    EXPECT_EQ(frame.evicted, 1u);
    EXPECT_EQ(owner.Resource(initial[2].identity.key), retained);
    EXPECT_EQ(Observation(owner, initial[3].identity.key).eligibility,
              FarVolumeEligibility::BudgetEvicted);
}

TEST_P(FarVolumeResidencyMotion, TightUploadHeadroomKeepsGeometricallyNearestReadyTile) {
    JobSystem jobs;
    jobs.startup(2);
    const auto& motion = GetParam().motion;
    const std::array parents{Wanted({5, -1, 0}), Wanted({5, 0, 0})};
    const std::array children{Wanted({4, -1, 0}), Wanted({4, 1, 0})};
    const double edge = static_cast<double>(FarTileEdgeMeters(4));
    // Also exercise equal distances: the larger canonical key is farther.
    for (const double camera_fraction : {0.4, 0.5}) {
        SCOPED_TRACE(camera_fraction);
        FarVolumeTierMemory memory(Budgets());
        FarVolumeResidency owner(jobs, memory, Limits());
        ASSERT_TRUE(owner.ReplaceWanted(parents));
        ASSERT_TRUE(WaitReady(owner, parents, Producer()));
        ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 2, 0}, {}, {}).uploaded, parents.size());
        ASSERT_TRUE(
            owner.ReplaceWanted(std::array{parents[0], parents[1], children[0], children[1]}));
        ASSERT_TRUE(WaitReady(owner, children, Producer(true)));
        const auto nearest = Observation(owner, children[0].identity.key);
        const auto farther = Observation(owner, children[1].identity.key);
        ASSERT_EQ(nearest.eligibility, FarVolumeEligibility::Ready);
        ASSERT_EQ(farther.eligibility, FarVolumeEligibility::Ready);
        ASSERT_EQ(nearest.gpu_bytes, 0u);
        ASSERT_EQ(farther.gpu_bytes, 0u);
        ASSERT_GT(nearest.ready_upload_bytes, 0u);
        ASSERT_EQ(nearest.ready_upload_bytes, farther.ready_upload_bytes);
        ASSERT_GE(farther.cpu_bytes, nearest.ready_upload_bytes);
        ASSERT_GE(nearest.cpu_bytes, farther.ready_upload_bytes);
        const double camera_x = camera_fraction * edge;
        const double camera_z = 0.5 * edge;
        ASSERT_LE(FarTileNearestDistance(children[0].identity.key, camera_x, camera_z),
                  FarTileNearestDistance(children[1].identity.key, camera_x, camera_z));
        ASSERT_TRUE(children[0].identity.key < children[1].identity.key);
        const bool farther_first =
            FarTilePriorityDistance(children[1].identity.key, camera_x, camera_z, motion) <
            FarTilePriorityDistance(children[0].identity.key, camera_x, camera_z, motion);
        EXPECT_EQ(farther_first, motion.velocity_x > kFarMotionMinSpeedMps);
        auto* pool = memory.Pool(4);
        ASSERT_NE(pool, nullptr);
        FarVolumeMemoryLease pressure(*pool);
        // Neither upload fits until one Ready completion releases its CPU charge.
        ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used()));
        std::size_t calls = 0;
        const auto frame = owner.AdvanceFrame(
            camera_x, camera_z, {0, 2, 32ULL * 1024 * 1024, motion}, {}, Backend(calls));
        CheckFrameWork(frame);
        EXPECT_EQ(frame.uploaded, 1u);
        EXPECT_EQ(calls, 1u);
        EXPECT_NE(owner.Resource(children[0].identity.key), nullptr);
        EXPECT_EQ(owner.Resource(children[1].identity.key), nullptr);
        EXPECT_EQ(Observation(owner, children[0].identity.key).eligibility,
                  FarVolumeEligibility::Settled);
        EXPECT_TRUE(IsFarTileCovering(Observation(owner, children[0].identity.key).coverage));
        // Travel moves the farther tile first, but the latch and its kind are
        // chosen geometrically: a held completion is refused, never evicted.
        EXPECT_EQ(Observation(owner, children[1].identity.key).eligibility,
                  FarVolumeEligibility::RequestRejected);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(frame.rejected, 1u);
        EXPECT_EQ(frame.upload_attempts, 2u);
        const auto settled = owner.AdvanceFrame(camera_x, camera_z, {}, {}, {});
        EXPECT_EQ(settled.evicted, 0u);
        EXPECT_NE(owner.Resource(children[0].identity.key), nullptr);
        EXPECT_EQ(owner.Resource(children[1].identity.key), nullptr);
    }
}

TEST(FarVolumeResidency, MemoryBlockedCompletionDefersWhenEarlierUploadsSpendFrameBytes) {
    JobSystem jobs;
    jobs.startup(2);
    const auto parent = Wanted({5, -1, 0});
    const auto earlier = Wanted({5, 0, 0});
    const auto blocked = Wanted({4, -1, 0});
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    ASSERT_TRUE(owner.ReplaceWanted(std::array{parent}));
    ASSERT_TRUE(WaitReady(owner, std::array{parent}, Producer()));
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 0}, {}, {}).uploaded, 1u);
    ASSERT_TRUE(owner.ReplaceWanted(std::array{parent, earlier, blocked}));
    ASSERT_TRUE(WaitReady(owner, std::array{earlier, blocked}, Producer(true)));
    const auto earlier_bytes = Observation(owner, earlier.identity.key).ready_upload_bytes;
    const auto blocked_bytes = Observation(owner, blocked.identity.key).ready_upload_bytes;
    ASSERT_GT(earlier_bytes, 0u);
    ASSERT_GT(blocked_bytes, 1u);
    auto* pool = memory.Pool(4);
    ASSERT_NE(pool, nullptr);
    ASSERT_GE(pool->limit() - pool->used(), blocked_bytes - 1);
    // One byte short of the blocked completion, with no settled tier-4 victim.
    FarVolumeMemoryLease pressure(*pool);
    const auto held = pool->limit() - pool->used() - (blocked_bytes - 1);
    ASSERT_TRUE(pressure.TryCharge(held));
    ASSERT_LT(pool->limit() - pool->used(), blocked_bytes);
    // The earlier tier uploads first and leaves fewer frame bytes than the
    // blocked completion needs, while upload attempts remain.
    std::size_t calls = 0;
    const auto first =
        owner.AdvanceFrame(0, 0, {0, 3, earlier_bytes + blocked_bytes - 1}, {}, Backend(calls));
    CheckFrameWork(first);
    EXPECT_EQ(first.uploaded, 1u);
    EXPECT_EQ(first.upload_attempts, 1u);
    EXPECT_EQ(first.rejected, 0u);
    EXPECT_EQ(first.evicted, 0u);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(Observation(owner, earlier.identity.key).eligibility, FarVolumeEligibility::Settled);
    // Deferred, not latched: the completion keeps its CPU result for a later frame.
    const auto deferred = Observation(owner, blocked.identity.key);
    EXPECT_EQ(deferred.eligibility, FarVolumeEligibility::Ready);
    EXPECT_EQ(deferred.ready_upload_bytes, blocked_bytes);
    EXPECT_EQ(owner.Resource(blocked.identity.key), nullptr);
    // A worker scratch release frees memory before the next frame.
    pressure.Uncharge(held);
    const auto second = owner.AdvanceFrame(0, 0, {0, 3, 32ULL * 1024 * 1024}, {}, Backend(calls));
    CheckFrameWork(second);
    EXPECT_EQ(second.uploaded, 1u);
    EXPECT_EQ(second.rejected, 0u);
    EXPECT_EQ(calls, 2u);
    EXPECT_EQ(Observation(owner, blocked.identity.key).eligibility, FarVolumeEligibility::Settled);
    EXPECT_NE(owner.Resource(blocked.identity.key), nullptr);
}

namespace {
enum class ReplacementScenario {
    BothUploads,
    OneAttempt,
    FrameBytes,
    ReplacementRefused,
    ReplacementHeadroomRefused
};
struct ReplacementFixture {
    explicit ReplacementFixture(JobSystem& jobs)
        : memory(Budgets())
        , owner(jobs, memory, Limits()) {}

    FarVolumeTierMemory memory;
    FarVolumeResidency owner;
    std::array<FarVolumeWantedRequest, 2> requests{Wanted({4, -1, 0}), Wanted({4, 1, 0})};
    std::vector<FarVolumeWantedRequest> background;
    std::size_t calls = 0;
    const FarVolumeGpuAllocation* retained_nearer = nullptr;
    const FarVolumeGpuAllocation* retained_farther = nullptr;
    FarVolumeResidentObservation nearer{};
    FarVolumeResidentObservation farther{};
};
bool ReplaceReplacementWanted(ReplacementFixture& state) {
    auto wanted = state.background;
    wanted.insert(wanted.end(), state.requests.begin(), state.requests.end());
    return state.owner.ReplaceWanted(wanted);
}
void BuildEqualSizeReplacements(ReplacementFixture& state,
                                const FarVolumeAuthorityProducer& producer) {
    for (auto& request : state.requests) {
        request.water = std::make_shared<const FarWorldConstantWaterObservation>(
            request.identity.content_hash, true, 0.0f);
        request.water_bound = FarWorldWaterBound{false, 0, 0};
    }
    ASSERT_TRUE(ReplaceReplacementWanted(state));
    ASSERT_TRUE(WaitReady(state.owner, state.requests, producer));
    const auto upload_budget =
        Observation(state.owner, state.requests[0].identity.key).ready_upload_bytes +
        Observation(state.owner, state.requests[1].identity.key).ready_upload_bytes;
    const auto frame =
        state.owner.AdvanceFrame(0, 0, {0, 2, upload_budget}, {}, Backend(state.calls));
    CheckFrameWork(frame);
    ASSERT_EQ(frame.uploaded, 2u);
    state.retained_nearer = state.owner.Resource(state.requests[0].identity.key);
    state.retained_farther = state.owner.Resource(state.requests[1].identity.key);
    ASSERT_NE(state.retained_nearer, nullptr);
    ASSERT_NE(state.retained_farther, nullptr);
    for (auto& request : state.requests) {
        ++request.identity.content_hash;
        request.water = std::make_shared<const FarWorldConstantWaterObservation>(
            request.identity.content_hash, true, 0.0f);
    }
    ASSERT_TRUE(ReplaceReplacementWanted(state));
    ASSERT_TRUE(WaitReady(state.owner, state.requests, producer));
    state.nearer = Observation(state.owner, state.requests[0].identity.key);
    state.farther = Observation(state.owner, state.requests[1].identity.key);
}
void BuildRetainedReplacement(ReplacementFixture& state) {
    auto& owner = state.owner;
    auto& requests = state.requests;
    // Water keeps the flat replacement nonempty while its terrain shrinks.
    for (auto& request : requests) {
        request.water = std::make_shared<const FarWorldConstantWaterObservation>(
            request.identity.content_hash, true, 0.0f);
        request.water_bound = FarWorldWaterBound{false, 0, 0};
    }
    ASSERT_TRUE(ReplaceReplacementWanted(state));
    ASSERT_TRUE(WaitReady(owner, requests, Producer(true)));
    auto& calls = state.calls;
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 2, 32ULL * 1024 * 1024}, {}, Backend(calls)).uploaded,
              2u);
    state.retained_nearer = owner.Resource(requests[0].identity.key);
    state.retained_farther = owner.Resource(requests[1].identity.key);
    ASSERT_NE(state.retained_nearer, nullptr);
    ASSERT_NE(state.retained_farther, nullptr);
    ++requests[0].identity.content_hash;
    requests[0].water = std::make_shared<const FarWorldConstantWaterObservation>(
        requests[0].identity.content_hash, true, 0.0f);
    ASSERT_TRUE(ReplaceReplacementWanted(state));
    ASSERT_TRUE(WaitReady(owner, std::span(requests).first(1), Producer(false)));
    ++requests[1].identity.content_hash;
    requests[1].water = std::make_shared<const FarWorldConstantWaterObservation>(
        requests[1].identity.content_hash, true, 0.0f);
    ASSERT_TRUE(ReplaceReplacementWanted(state));
    ASSERT_TRUE(WaitReady(owner, requests, Producer(true)));
}
void CheckReplacementReady(ReplacementFixture& state) {
    const auto& owner = state.owner;
    const auto& requests = state.requests;
    state.nearer = Observation(owner, requests[0].identity.key);
    state.farther = Observation(owner, requests[1].identity.key);
    const auto& nearer = state.nearer;
    const auto& farther = state.farther;
    ASSERT_EQ(state.nearer.eligibility, FarVolumeEligibility::Ready);
    ASSERT_EQ(state.farther.eligibility, FarVolumeEligibility::Ready);
    ASSERT_GT(state.nearer.ready_upload_bytes, 0u);
    ASSERT_LT(nearer.ready_upload_bytes, nearer.gpu_bytes);
    ASSERT_GT(farther.ready_upload_bytes, nearer.ready_upload_bytes);
    ASSERT_GT(farther.gpu_bytes, 0u);
    ASSERT_EQ(state.farther.gpu_bytes, farther.ready_upload_bytes);
    ASSERT_GE(nearer.cpu_bytes, nearer.ready_upload_bytes);
    ASSERT_GT(farther.cpu_bytes, 0u);
}
void ChargeReplacementPressure(ReplacementFixture& state,
                               FarVolumeMemoryLease& pressure,
                               ReplacementScenario scenario) {
    const auto& nearer = state.nearer;
    const auto& farther = state.farther;
    auto* pool = state.memory.Pool(4);
    ASSERT_NE(pool, nullptr);
    ASSERT_LE(pool->used(), pool->limit());
    const auto free_bytes = scenario == ReplacementScenario::ReplacementHeadroomRefused
                                ? std::uint64_t{0}
                                : nearer.ready_upload_bytes;
    ASSERT_GE(pool->limit() - pool->used(), free_bytes);
    ASSERT_LT(free_bytes, farther.ready_upload_bytes);
    // used() already includes both retained GPU allocations and both CPU
    // completions. Upload reserves new GPU bytes before releasing the old
    // allocation and CPU completion. F's old GPU and CPU remain charged here.
    ASSERT_LE(nearer.gpu_bytes, pool->used());
    ASSERT_LE(nearer.cpu_bytes, pool->used() - nearer.gpu_bytes);
    const auto released_bytes = nearer.gpu_bytes + nearer.cpu_bytes;
    ASSERT_LE(farther.gpu_bytes, pool->used() - released_bytes);
    ASSERT_LE(farther.cpu_bytes, pool->used() - released_bytes - farther.gpu_bytes);
    ASSERT_GE(released_bytes - nearer.ready_upload_bytes, farther.ready_upload_bytes);
    ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used() - free_bytes));
}
void CheckReplacementHeadroomRefused(const ReplacementFixture& state,
                                     const FarVolumeFrameResult& frame) {
    const auto& owner = state.owner;
    const auto& requests = state.requests;
    const auto refused_index = 1u;
    const auto retry_index = 0u;
    const auto& refused = state.farther;
    const auto& retry = state.nearer;
    const auto calls = state.calls;
    const auto* retained_refused = state.retained_farther;
    // Without any initial room neither upload fits, so the geometrically
    // farther completion is refused whichever entry travel moves first.
    // Only its released CPU completion can admit the retry.
    const bool retry_fits = refused.cpu_bytes >= retry.ready_upload_bytes;
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(frame.uploaded, retry_fits ? 1u : 0u);
    EXPECT_EQ(frame.rejected, retry_fits ? 1u : 2u);
    EXPECT_EQ(calls, retry_fits ? 3u : 2u);
    EXPECT_EQ(Observation(owner, requests[refused_index].identity.key).eligibility,
              FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(owner.Resource(requests[refused_index].identity.key), retained_refused);
    EXPECT_EQ(Observation(owner, requests[retry_index].identity.key).eligibility,
              retry_fits ? FarVolumeEligibility::Settled : FarVolumeEligibility::RequestRejected);
    EXPECT_NE(owner.Resource(requests[retry_index].identity.key), nullptr);
}
void CheckReplacementRefused(const ReplacementFixture& state, const FarVolumeFrameResult& frame) {
    const auto& owner = state.owner;
    const auto& requests = state.requests;
    const auto calls = state.calls;
    const auto* retained_nearer = state.retained_nearer;
    const auto* retained_farther = state.retained_farther;
    EXPECT_GE(calls, 3u);
    EXPECT_EQ(frame.rejected, 2u);
    EXPECT_EQ(frame.uploaded, 0u);
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(owner.Resource(requests[0].identity.key), retained_nearer);
    EXPECT_EQ(owner.Resource(requests[1].identity.key), retained_farther);
    for (const auto& request : requests) {
        EXPECT_EQ(Observation(owner, request.identity.key).eligibility,
                  FarVolumeEligibility::RequestRejected);
    }
}
void CheckReplacementUploaded(ReplacementFixture& state,
                              const FarVolumeFrameResult& frame,
                              ReplacementScenario scenario,
                              const FarCameraMotion& motion) {
    auto& owner = state.owner;
    const auto& requests = state.requests;
    const auto& farther = state.farther;
    auto& calls = state.calls;
    const auto* retained_nearer = state.retained_nearer;
    const auto* retained_farther = state.retained_farther;
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    EXPECT_EQ(frame.rejected, 0u);
    const bool deferred = scenario != ReplacementScenario::BothUploads;
    EXPECT_EQ(frame.uploaded, deferred ? 1u : 2u);
    EXPECT_EQ(frame.upload_attempts, deferred ? 1u : 2u);
    if (deferred) {
        const auto pending = Observation(owner, requests[1].identity.key);
        EXPECT_EQ(pending.eligibility, FarVolumeEligibility::Ready);
        EXPECT_EQ(pending.cpu_bytes, farther.cpu_bytes);
        EXPECT_EQ(pending.ready_upload_bytes, farther.ready_upload_bytes);
        EXPECT_EQ(owner.Resource(requests[1].identity.key), retained_farther);
        const auto retry = owner.AdvanceFrame(
            camera_x, camera_z, {0, 1, 32ULL * 1024 * 1024, motion}, {}, Backend(calls));
        CheckFrameWork(retry);
        EXPECT_EQ(retry.uploaded, 1u);
        EXPECT_EQ(retry.rejected, 0u);
        EXPECT_EQ(retry.evicted, 0u);
    }
    EXPECT_EQ(calls, 4u);
    EXPECT_NE(owner.Resource(requests[0].identity.key), retained_nearer);
    for (const auto& request : requests) {
        EXPECT_EQ(Observation(owner, request.identity.key).eligibility,
                  FarVolumeEligibility::Settled);
        EXPECT_NE(owner.Resource(request.identity.key), nullptr);
    }
}
void RunReplacementScenario(JobSystem& jobs,
                            ReplacementScenario scenario,
                            const FarCameraMotion& motion) {
    ReplacementFixture state(jobs);
    ASSERT_NO_FATAL_FAILURE(BuildRetainedReplacement(state));
    ASSERT_NO_FATAL_FAILURE(CheckReplacementReady(state));
    FarVolumeMemoryLease pressure(*state.memory.Pool(4));
    ASSERT_NO_FATAL_FAILURE(ChargeReplacementPressure(state, pressure, scenario));
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    ASSERT_LT(FarTileNearestDistance(state.requests[0].identity.key, camera_x, camera_z),
              FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z));
    const bool farther_first =
        FarTilePriorityDistance(state.requests[1].identity.key, camera_x, camera_z, motion) <
        FarTilePriorityDistance(state.requests[0].identity.key, camera_x, camera_z, motion);
    ASSERT_EQ(farther_first, motion.velocity_x > kFarMotionMinSpeedMps);
    const std::size_t attempts = scenario == ReplacementScenario::OneAttempt ? 1 : 2;
    const auto upload_budget = scenario == ReplacementScenario::FrameBytes
                                   ? state.farther.ready_upload_bytes
                                   : 32ULL * 1024 * 1024;
    const FarVolumeUploadBackend backend =
        scenario == ReplacementScenario::ReplacementRefused
            ? FarVolumeUploadBackend{[&state](
                                         const auto&) -> std::unique_ptr<FarVolumeGpuAllocation> {
                  ++state.calls;
                  return {};
              }}
            : Backend(state.calls);
    const auto frame = state.owner.AdvanceFrame(
        camera_x, camera_z, {0, attempts, upload_budget, motion}, {}, backend);
    CheckFrameWork(frame);
    EXPECT_EQ(frame.evicted, 0u);
    if (scenario == ReplacementScenario::ReplacementHeadroomRefused) {
        CheckReplacementHeadroomRefused(state, frame);
    } else if (scenario == ReplacementScenario::ReplacementRefused) {
        CheckReplacementRefused(state, frame);
    } else {
        CheckReplacementUploaded(state, frame, scenario, motion);
    }
}
void BuildReplacementBackground(ReplacementFixture& state) {
    ASSERT_TRUE(state.owner.ReplaceWanted(state.background));
    ASSERT_TRUE(WaitReady(state.owner, state.background, Producer()));
    const auto frame = state.owner.AdvanceFrame(
        0, 0, {0, state.background.size(), 32ULL * 1024 * 1024}, {}, Backend(state.calls));
    CheckFrameWork(frame);
    ASSERT_EQ(frame.uploaded, state.background.size());
    for (const auto& request : state.background) {
        ASSERT_TRUE(IsFarTileCovering(Observation(state.owner, request.identity.key).coverage));
    }
}
void CheckProtectedReplacementAdmission(ReplacementFixture& state, bool refuse) {
    const auto& outer = state.requests[1];
    const auto& replacement = state.requests[0];
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    const FarCameraMotion motion{kFarMotionFullSpeedMps, 0.0, 1.0, 0.0};
    ASSERT_LT(FarTileNearestDistance(replacement.identity.key, camera_x, camera_z),
              FarTileNearestDistance(outer.identity.key, camera_x, camera_z));
    ASSERT_LT(FarTilePriorityDistance(outer.identity.key, camera_x, camera_z, motion),
              FarTilePriorityDistance(replacement.identity.key, camera_x, camera_z, motion));
    const auto initial_calls = state.calls;
    const FarVolumeUploadBackend backend =
        [&](const FarVolumeRenderMesh& mesh) -> std::unique_ptr<FarVolumeGpuAllocation> {
        // The unsafe pull was refused. Only the active entry's own failed
        // admission may release its completion; its retained GPU stays paired.
        EXPECT_EQ(Observation(state.owner, outer.identity.key).eligibility,
                  FarVolumeEligibility::RequestRejected);
        EXPECT_EQ(state.owner.Resource(outer.identity.key), state.retained_farther);
        EXPECT_EQ(mesh.request.key, replacement.intent.key);
        ++state.calls;
        if (refuse) {
            return {};
        }
        return std::make_unique<Gpu>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                     mesh.indices.size() * sizeof(std::uint32_t));
    };
    const auto frame = state.owner.AdvanceFrame(
        camera_x, camera_z, {0, 2, 32ULL * 1024 * 1024, motion}, {}, backend);
    CheckFrameWork(frame);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(frame.uploaded, refuse ? 0u : 1u);
    EXPECT_EQ(frame.rejected, refuse ? 2u : 1u);
    EXPECT_EQ(frame.tiers[3].evicted, 0u);
    EXPECT_EQ(frame.tiers[3].upload_attempts, 2u);
    EXPECT_EQ(frame.tiers[3].uploaded, refuse ? 0u : 1u);
    EXPECT_EQ(frame.tiers[3].rejected, refuse ? 2u : 1u);
    EXPECT_EQ(frame.upload_bytes, state.nearer.ready_upload_bytes);
    EXPECT_EQ(frame.successful_upload_bytes, refuse ? 0u : state.nearer.ready_upload_bytes);
    EXPECT_EQ(state.calls, initial_calls + 1);
    EXPECT_EQ(Observation(state.owner, outer.identity.key).eligibility,
              FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(Observation(state.owner, outer.identity.key).ready_upload_bytes, 0u);
    EXPECT_EQ(state.owner.Resource(outer.identity.key), state.retained_farther);
    EXPECT_EQ(Observation(state.owner, replacement.identity.key).eligibility,
              refuse ? FarVolumeEligibility::RequestRejected : FarVolumeEligibility::Settled);
}
} // namespace

TEST_P(FarVolumeResidencyMotion, EqualSizeRebuildReleasesCompletionForBlockedUpload) {
    JobSystem jobs;
    jobs.startup(2);
    ReplacementFixture state(jobs);
    const FarVolumeAuthorityProducer producer =
        [nearer_key = state.requests[0].identity.key](const auto& request, auto&) {
            return Authority(request, request.identity.key == nearer_key);
        };
    ASSERT_NO_FATAL_FAILURE(BuildEqualSizeReplacements(state, producer));
    const auto& nearer = state.nearer;
    const auto& farther = state.farther;
    ASSERT_TRUE(state.background.empty());
    ASSERT_EQ(nearer.eligibility, FarVolumeEligibility::Ready);
    ASSERT_EQ(farther.eligibility, FarVolumeEligibility::Ready);
    ASSERT_GT(farther.ready_upload_bytes, 0u);
    ASSERT_GT(nearer.ready_upload_bytes, farther.ready_upload_bytes);
    ASSERT_EQ(nearer.gpu_bytes, nearer.ready_upload_bytes);
    ASSERT_EQ(farther.gpu_bytes, farther.ready_upload_bytes);
    auto* pool = state.memory.Pool(4);
    ASSERT_NE(pool, nullptr);
    ASSERT_LE(pool->used(), pool->limit());
    ASSERT_GE(pool->limit() - pool->used(), farther.ready_upload_bytes);
    FarVolumeMemoryLease pressure(*pool);
    ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used() - farther.ready_upload_bytes));
    const auto free_bytes = pool->limit() - pool->used();
    ASSERT_EQ(free_bytes, farther.ready_upload_bytes);
    ASSERT_GE(free_bytes, farther.ready_upload_bytes);
    ASSERT_LT(free_bytes, nearer.ready_upload_bytes);
    ASSERT_GE(farther.cpu_bytes, nearer.ready_upload_bytes - free_bytes);
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    const auto& motion = GetParam().motion;
    ASSERT_LT(FarTileNearestDistance(state.requests[0].identity.key, camera_x, camera_z),
              FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z));
    const bool farther_first =
        FarTilePriorityDistance(state.requests[1].identity.key, camera_x, camera_z, motion) <
        FarTilePriorityDistance(state.requests[0].identity.key, camera_x, camera_z, motion);
    ASSERT_EQ(farther_first, motion.velocity_x > kFarMotionMinSpeedMps);
    const auto initial_calls = state.calls;
    const auto frame = state.owner.AdvanceFrame(
        camera_x,
        camera_z,
        {0, 2, nearer.ready_upload_bytes + farther.ready_upload_bytes, motion},
        {},
        Backend(state.calls));
    CheckFrameWork(frame);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(frame.uploaded, 2u);
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(state.calls, initial_calls + 2);
    EXPECT_NE(state.owner.Resource(state.requests[0].identity.key), state.retained_nearer);
    EXPECT_NE(state.owner.Resource(state.requests[1].identity.key), state.retained_farther);
    for (const auto& request : state.requests) {
        EXPECT_EQ(Observation(state.owner, request.identity.key).eligibility,
                  FarVolumeEligibility::Settled);
        EXPECT_NE(state.owner.Resource(request.identity.key), nullptr);
        EXPECT_EQ(Observation(state.owner, request.identity.key).cpu_bytes, 0u);
        EXPECT_TRUE(IsFarTileCovering(Observation(state.owner, request.identity.key).coverage));
    }
}

TEST_P(FarVolumeResidencyMotion, ShrinkingRetainedReplacementPreservesUploadCoverage) {
    JobSystem jobs;
    jobs.startup(2);
    for (const auto scenario : {ReplacementScenario::BothUploads,
                                ReplacementScenario::OneAttempt,
                                ReplacementScenario::FrameBytes,
                                ReplacementScenario::ReplacementRefused,
                                ReplacementScenario::ReplacementHeadroomRefused}) {
        SCOPED_TRACE(static_cast<int>(scenario));
        ASSERT_NO_FATAL_FAILURE(RunReplacementScenario(jobs, scenario, GetParam().motion));
    }
}

TEST(FarVolumeResidency, CoveredDetailAdmissionSettlesSameSetInBothMotionOrders) {
    JobSystem jobs;
    jobs.startup(2);
    const std::array motions{FarCameraMotion{},
                             FarCameraMotion{kFarMotionFullSpeedMps, 0.0, 1.0, 0.0}};
    for (std::size_t order = 0; order < motions.size(); ++order) {
        SCOPED_TRACE(order);
        ReplacementFixture state(jobs);
        auto covered = Wanted({4, 1, 1});
        covered.water = std::make_shared<const FarWorldConstantWaterObservation>(
            covered.identity.content_hash, true, 0.0f);
        covered.water_bound = FarWorldWaterBound{false, 0, 0};
        state.background = {Wanted({5, -1, 0}), Wanted({5, 0, 0}), covered};
        ASSERT_NO_FATAL_FAILURE(BuildReplacementBackground(state));
        const FarVolumeAuthorityProducer producer =
            [nearer_key = state.requests[0].identity.key](const auto& request, auto&) {
                return Authority(request, request.identity.key == nearer_key);
            };
        ASSERT_NO_FATAL_FAILURE(BuildEqualSizeReplacements(state, producer));
        const auto& nearer = state.nearer;
        const auto& farther = state.farther;
        const auto detail = Observation(state.owner, covered.identity.key);
        ASSERT_EQ(detail.gpu_bytes, farther.ready_upload_bytes);
        ASSERT_GT(nearer.ready_upload_bytes, detail.gpu_bytes);
        // Uploading the outer tile after evicting only detail releases enough
        // retained GPU and completion bytes for the nearer tile, in either order.
        ASSERT_EQ(farther.gpu_bytes, farther.ready_upload_bytes);
        ASSERT_GE(farther.cpu_bytes + farther.gpu_bytes, nearer.ready_upload_bytes);
        auto* pool = state.memory.Pool(4);
        ASSERT_NE(pool, nullptr);
        FarVolumeMemoryLease pressure(*pool);
        ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used()));
        const auto edge = static_cast<double>(FarTileEdgeMeters(4));
        const double camera_x = 0.4 * edge;
        const double camera_z = 0.5 * edge;
        const auto& motion = motions[order];
        ASSERT_LT(FarTileNearestDistance(state.requests[0].identity.key, camera_x, camera_z),
                  FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z));
        ASSERT_LT(FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z),
                  FarTileNearestDistance(covered.identity.key, camera_x, camera_z));
        ASSERT_EQ(
            FarTilePriorityDistance(state.requests[1].identity.key, camera_x, camera_z, motion) <
                FarTilePriorityDistance(state.requests[0].identity.key, camera_x, camera_z, motion),
            order != 0);
        const auto initial_calls = state.calls;
        const FarVolumeUploadBackend backend = [&](const FarVolumeRenderMesh& mesh) {
            EXPECT_NE(Observation(state.owner, state.requests[1].identity.key).eligibility,
                      FarVolumeEligibility::BudgetEvicted);
            EXPECT_EQ(Observation(state.owner, covered.identity.key).eligibility,
                      FarVolumeEligibility::BudgetEvicted);
            EXPECT_EQ(mesh.request.key,
                      state.requests[state.calls == initial_calls ? 1 : 0].intent.key);
            ++state.calls;
            return std::make_unique<Gpu>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                         mesh.indices.size() * sizeof(std::uint32_t));
        };
        const auto frame = state.owner.AdvanceFrame(
            camera_x,
            camera_z,
            {0, 2, nearer.ready_upload_bytes + farther.ready_upload_bytes, motion},
            {},
            backend);
        CheckFrameWork(frame);
        EXPECT_EQ(frame.uploaded, 2u);
        EXPECT_EQ(frame.upload_attempts, 2u);
        EXPECT_EQ(frame.evicted, 1u);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.upload_bytes, nearer.ready_upload_bytes + farther.ready_upload_bytes);
        EXPECT_EQ(frame.successful_upload_bytes, frame.upload_bytes);
        EXPECT_EQ(state.calls, initial_calls + 2);
        for (const auto& request : state.requests) {
            const auto settled = Observation(state.owner, request.identity.key);
            EXPECT_EQ(settled.eligibility, FarVolumeEligibility::Settled);
            EXPECT_TRUE(IsFarTileCovering(settled.coverage));
            EXPECT_EQ(settled.cpu_bytes, 0u);
            EXPECT_NE(state.owner.Resource(request.identity.key), nullptr);
        }
        EXPECT_EQ(state.owner.Resource(covered.identity.key), nullptr);
        const auto repeat = state.owner.AdvanceFrame(camera_x, camera_z, {}, {}, {});
        CheckFrameWork(repeat);
        EXPECT_EQ(repeat.upload_attempts, 0u);
        EXPECT_EQ(repeat.evicted, 0u);
        for (const auto& request : state.requests)
            EXPECT_EQ(Observation(state.owner, request.identity.key).eligibility,
                      FarVolumeEligibility::Settled);
    }
}

TEST(FarVolumeResidency, ReplacementPreflightPreservesActiveCompletionUntilOwnAdmission) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool refuse : {false, true}) {
        SCOPED_TRACE(refuse);
        ReplacementFixture state(jobs);
        state.background = {Wanted({5, 0, 0})};
        ASSERT_NO_FATAL_FAILURE(BuildReplacementBackground(state));
        ASSERT_NO_FATAL_FAILURE(BuildRetainedReplacement(state));
        ASSERT_NO_FATAL_FAILURE(CheckReplacementReady(state));
        FarVolumeMemoryLease pressure(*state.memory.Pool(4));
        ASSERT_NO_FATAL_FAILURE(ChargeReplacementPressure(
            state, pressure, ReplacementScenario::ReplacementHeadroomRefused));
        // No free bytes: pulling the nearer replacement would evict the active
        // entry. Reject the active upload through its own admission instead.
        ASSERT_GE(state.farther.gpu_bytes, state.nearer.ready_upload_bytes);
        ASSERT_GE(state.farther.cpu_bytes, state.nearer.ready_upload_bytes);
        ASSERT_NO_FATAL_FAILURE(CheckProtectedReplacementAdmission(state, refuse));
    }
}

TEST(FarVolumeResidency, OneRemainingUploadAttemptPrefersFittingRebuildOverCoveredDetailEviction) {
    JobSystem jobs;
    jobs.startup(2);
    ReplacementFixture state(jobs);
    auto covered = Wanted({4, 3, 0});
    covered.water = std::make_shared<const FarWorldConstantWaterObservation>(
        covered.identity.content_hash, true, 0.0f);
    covered.water_bound = FarWorldWaterBound{false, 0, 0};
    state.background = {Wanted(FarTileParent(covered.identity.key)), covered};
    ASSERT_NO_FATAL_FAILURE(BuildReplacementBackground(state));
    const auto* retained_covered = state.owner.Resource(covered.identity.key);
    ASSERT_NE(retained_covered, nullptr);
    ASSERT_NO_FATAL_FAILURE(BuildRetainedReplacement(state));
    ASSERT_NO_FATAL_FAILURE(CheckReplacementReady(state));
    // The outer rebuild could be admitted by evicting detail, but the nearer
    // rebuild fits as it stands. The single attempt takes the upload that needs
    // no latch; the outer rebuild then fits without evicting anything.
    ASSERT_LT(state.nearer.ready_upload_bytes, state.farther.ready_upload_bytes);
    ASSERT_GE(Observation(state.owner, covered.identity.key).gpu_bytes,
              state.farther.ready_upload_bytes - state.nearer.ready_upload_bytes);
    FarVolumeMemoryLease pressure(*state.memory.Pool(4));
    ASSERT_NO_FATAL_FAILURE(
        ChargeReplacementPressure(state, pressure, ReplacementScenario::OneAttempt));
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    const FarCameraMotion motion{kFarMotionFullSpeedMps, 0.0, 1.0, 0.0};
    ASSERT_LT(FarTileNearestDistance(state.requests[0].identity.key, camera_x, camera_z),
              FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z));
    ASSERT_LT(FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z),
              FarTileNearestDistance(covered.identity.key, camera_x, camera_z));
    ASSERT_LT(FarTilePriorityDistance(state.requests[1].identity.key, camera_x, camera_z, motion),
              FarTilePriorityDistance(state.requests[0].identity.key, camera_x, camera_z, motion));
    ASSERT_TRUE(
        IsFarTileCovering(Observation(state.owner, FarTileParent(covered.identity.key)).coverage));
    const auto initial_calls = state.calls;
    const auto frame = state.owner.AdvanceFrame(camera_x,
                                                camera_z,
                                                {0, 1, state.farther.ready_upload_bytes, motion},
                                                {},
                                                Backend(state.calls));
    CheckFrameWork(frame);
    EXPECT_EQ(frame.upload_attempts, 1u);
    EXPECT_EQ(frame.uploaded, 1u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(frame.upload_bytes, state.nearer.ready_upload_bytes);
    EXPECT_EQ(frame.successful_upload_bytes, state.nearer.ready_upload_bytes);
    EXPECT_EQ(state.calls, initial_calls + 1);
    EXPECT_EQ(Observation(state.owner, state.requests[0].identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_NE(state.owner.Resource(state.requests[0].identity.key), state.retained_nearer);
    const auto outer = Observation(state.owner, state.requests[1].identity.key);
    EXPECT_EQ(outer.eligibility, FarVolumeEligibility::Ready);
    EXPECT_EQ(outer.cpu_bytes, state.farther.cpu_bytes);
    EXPECT_EQ(state.owner.Resource(state.requests[1].identity.key), state.retained_farther);
    EXPECT_EQ(state.owner.Resource(covered.identity.key), retained_covered);
    const auto retry = state.owner.AdvanceFrame(camera_x,
                                                camera_z,
                                                {0, 1, state.farther.ready_upload_bytes, motion},
                                                {},
                                                Backend(state.calls));
    CheckFrameWork(retry);
    EXPECT_EQ(retry.upload_attempts, 1u);
    EXPECT_EQ(retry.uploaded, 1u);
    EXPECT_EQ(retry.rejected, 0u);
    EXPECT_EQ(retry.evicted, 0u);
    EXPECT_EQ(state.calls, initial_calls + 2);
    EXPECT_EQ(Observation(state.owner, state.requests[1].identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_NE(state.owner.Resource(state.requests[1].identity.key), state.retained_farther);
    EXPECT_EQ(state.owner.Resource(covered.identity.key), retained_covered);
    EXPECT_TRUE(IsFarTileCovering(Observation(state.owner, covered.identity.key).coverage));
    EXPECT_EQ(Observation(state.owner, covered.identity.key).eligibility,
              FarVolumeEligibility::Settled);
}

TEST(FarVolumeResidency, PulledReplacementDefersBeforeEvictingCoveredDetailForFrameBytes) {
    JobSystem jobs;
    jobs.startup(2);
    ReplacementFixture state(jobs);
    const auto covered = Wanted({4, 3, 0});
    state.background = {Wanted(FarTileParent(covered.identity.key)), covered};
    const FarVolumeAuthorityProducer background_producer = [covered_key = covered.identity.key](
                                                               const auto& request, auto&) {
        auto authority = Authority(request);
        if (request.identity.key == covered_key) {
            const auto edge = static_cast<double>(FarTileEdgeMeters(covered_key.tier));
            const double origin_x = double(covered_key.tx) * edge;
            const double origin_z = double(covered_key.tz) * edge;
            // One sample spacing makes a nonempty column narrower than the rebuild's.
            const double column_edge = edge / 128;
            authority.density = [origin_x, origin_z, column_edge](
                                    const FarVolumePosition& p, float, std::uint32_t, FarCaveMode) {
                const auto local_x = double(p.x) - origin_x;
                const auto local_z = double(p.z) - origin_z;
                const bool column = local_x >= 0 && local_x <= column_edge && local_z >= 0 &&
                                    local_z <= column_edge;
                return FarVolumeSample{column ? float(p.y) + .25f : 3.0f, 7};
            };
        }
        return authority;
    };
    ASSERT_TRUE(state.owner.ReplaceWanted(state.background));
    ASSERT_TRUE(WaitReady(state.owner, state.background, background_producer));
    const auto background_budget =
        Observation(state.owner, covered.identity.key).ready_upload_bytes +
        Observation(state.owner, FarTileParent(covered.identity.key)).ready_upload_bytes;
    const auto background_frame =
        state.owner.AdvanceFrame(0, 0, {0, 2, background_budget}, {}, Backend(state.calls));
    CheckFrameWork(background_frame);
    ASSERT_EQ(background_frame.uploaded, state.background.size());
    const auto covered_before = Observation(state.owner, covered.identity.key);
    const auto* retained_covered = state.owner.Resource(covered.identity.key);
    ASSERT_NE(retained_covered, nullptr);
    ASSERT_EQ(covered_before.eligibility, FarVolumeEligibility::Settled);
    ASSERT_TRUE(IsFarTileCovering(covered_before.coverage));
    ASSERT_TRUE(covered_before.water_known_dry);
    ASSERT_EQ(covered_before.water_indices, 0u);
    ASSERT_GT(covered_before.gpu_bytes, 0u);
    ASSERT_EQ(covered_before.cpu_bytes, 0u);
    ASSERT_NO_FATAL_FAILURE(BuildRetainedReplacement(state));
    ASSERT_NO_FATAL_FAILURE(CheckReplacementReady(state));
    ASSERT_LT(covered_before.gpu_bytes,
              state.farther.ready_upload_bytes - state.nearer.ready_upload_bytes);
    FarVolumeMemoryLease pressure(*state.memory.Pool(4));
    ASSERT_NO_FATAL_FAILURE(
        ChargeReplacementPressure(state, pressure, ReplacementScenario::BothUploads));
    const auto* pool = state.memory.Pool(4);
    ASSERT_NE(pool, nullptr);
    const auto free_bytes = pool->limit() - pool->used();
    ASSERT_EQ(free_bytes, state.nearer.ready_upload_bytes);
    ASSERT_LT(free_bytes + covered_before.gpu_bytes, state.farther.ready_upload_bytes);
    ASSERT_GE(free_bytes + state.nearer.gpu_bytes + state.nearer.cpu_bytes -
                  state.nearer.ready_upload_bytes,
              state.farther.ready_upload_bytes);
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    const FarCameraMotion motion{kFarMotionFullSpeedMps, 0.0, 1.0, 0.0};
    ASSERT_LT(FarTileNearestDistance(state.requests[0].identity.key, camera_x, camera_z),
              FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z));
    ASSERT_LT(FarTileNearestDistance(state.requests[1].identity.key, camera_x, camera_z),
              FarTileNearestDistance(covered.identity.key, camera_x, camera_z));
    ASSERT_LT(FarTilePriorityDistance(state.requests[1].identity.key, camera_x, camera_z, motion),
              FarTilePriorityDistance(state.requests[0].identity.key, camera_x, camera_z, motion));
    ASSERT_TRUE(
        IsFarTileCovering(Observation(state.owner, FarTileParent(covered.identity.key)).coverage));
    ASSERT_GT(state.nearer.ready_upload_bytes, 0u);
    const auto initial_calls = state.calls;
    const auto frame = state.owner.AdvanceFrame(camera_x,
                                                camera_z,
                                                {0, 2, state.farther.ready_upload_bytes, motion},
                                                {},
                                                Backend(state.calls));
    CheckFrameWork(frame);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.uploaded, 1u);
    EXPECT_EQ(frame.upload_attempts, 1u);
    EXPECT_EQ(frame.upload_bytes, state.nearer.ready_upload_bytes);
    EXPECT_EQ(state.calls, initial_calls + 1);
    EXPECT_EQ(Observation(state.owner, state.requests[0].identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_NE(state.owner.Resource(state.requests[0].identity.key), nullptr);
    EXPECT_NE(state.owner.Resource(state.requests[0].identity.key), state.retained_nearer);
    const auto outer_after = Observation(state.owner, state.requests[1].identity.key);
    EXPECT_EQ(outer_after.eligibility, FarVolumeEligibility::Ready);
    if (outer_after.eligibility == FarVolumeEligibility::Ready) {
        EXPECT_EQ(frame.evicted, 0u);
    }
    EXPECT_EQ(outer_after.cpu_bytes, state.farther.cpu_bytes);
    EXPECT_EQ(outer_after.ready_upload_bytes, state.farther.ready_upload_bytes);
    EXPECT_EQ(outer_after.gpu_bytes, state.farther.gpu_bytes);
    EXPECT_EQ(state.owner.Resource(state.requests[1].identity.key), state.retained_farther);
    EXPECT_EQ(state.owner.Resource(covered.identity.key), retained_covered);
    EXPECT_EQ(Observation(state.owner, covered.identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_TRUE(IsFarTileCovering(Observation(state.owner, covered.identity.key).coverage));
    const auto retry = state.owner.AdvanceFrame(camera_x,
                                                camera_z,
                                                {0, 2, state.farther.ready_upload_bytes, motion},
                                                {},
                                                Backend(state.calls));
    CheckFrameWork(retry);
    EXPECT_EQ(retry.uploaded, 1u);
    EXPECT_EQ(retry.upload_attempts, 1u);
    EXPECT_EQ(retry.evicted, 0u);
    EXPECT_EQ(retry.rejected, 0u);
    EXPECT_EQ(state.calls, initial_calls + 2);
    EXPECT_EQ(Observation(state.owner, state.requests[1].identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_NE(state.owner.Resource(state.requests[1].identity.key), nullptr);
    EXPECT_NE(state.owner.Resource(state.requests[1].identity.key), state.retained_farther);
    EXPECT_EQ(state.owner.Resource(covered.identity.key), retained_covered);
    EXPECT_EQ(Observation(state.owner, covered.identity.key).eligibility,
              FarVolumeEligibility::Settled);
    EXPECT_TRUE(IsFarTileCovering(Observation(state.owner, covered.identity.key).coverage));
}

namespace {
// Tier-4 admission scenarios around one camera. Tiles are named by geometric
// distance: Inner contains the camera, West is nearer than East, and +x travel
// moves East ahead of West in priority order only.
constexpr FarTileKey kAdmissionInner{4, 0, 0};
constexpr FarTileKey kAdmissionWest{4, -1, 0};
constexpr FarTileKey kAdmissionSouth{4, 0, 1};
constexpr FarTileKey kAdmissionEast{4, 1, 0};
constexpr FarTileKey kAdmissionSouthWest{4, -1, 1};
constexpr FarTileKey kAdmissionSouthEast{4, 1, 1};
constexpr std::uint64_t kAdmissionUploadBytes = 32ULL * 1024 * 1024;

FarVolumeResidencyLimits AdmissionLimits() {
    auto limits = Limits();
    limits.queues[3].result_slots = limits.entry_slots[3];
    return limits;
}
FarVolumeWantedRequest WetWanted(FarTileKey key) {
    auto request = Wanted(key);
    request.water = std::make_shared<const FarWorldConstantWaterObservation>(
        request.identity.content_hash, true, 0.0f);
    request.water_bound = FarWorldWaterBound{false, 0, 0};
    return request;
}
// Tier-4 tiles carry a terrain column unless listed as flat.
FarVolumeAuthorityProducer AdmissionProducer(std::vector<FarTileKey> flat = {}) {
    return [flat = std::move(flat)](const auto& request, auto&) {
        const auto& key = request.identity.key;
        return Authority(request,
                         key.tier == 4 && std::find(flat.begin(), flat.end(), key) == flat.end());
    };
}
// The third copy is queue dispatch staging, after Submit's two copies succeed.
struct DispatchCopyRefusal {
    explicit DispatchCopyRefusal(std::shared_ptr<unsigned> count)
        : copies(std::move(count)) {}
    DispatchCopyRefusal(const DispatchCopyRefusal& other)
        : copies(other.copies) {
        if (++*copies == 3)
            throw std::bad_alloc();
    }
    DispatchCopyRefusal(DispatchCopyRefusal&&) noexcept = default;
    FarVolumeSample operator()(const FarVolumePosition&, float, std::uint32_t, FarCaveMode) const {
        return {3, 7};
    }
    std::shared_ptr<unsigned> copies;
};
struct AdmissionFixture {
    explicit AdmissionFixture(JobSystem& jobs,
                              const FarCameraMotion& travel,
                              const FarVolumeResidencyLimits& limits = AdmissionLimits(),
                              std::pmr::memory_resource* upstream = nullptr)
        : memory(Budgets())
        , owner(jobs, memory, limits, upstream)
        , pool(memory.Pool(4))
        , motion(travel) {}

    FarVolumeFrameResult Advance(std::size_t builds,
                                 std::size_t uploads,
                                 const FarVolumeAuthorityProducer& producer = {},
                                 std::uint64_t upload_bytes = kAdmissionUploadBytes) {
        const auto frame = owner.AdvanceFrame(
            camera_x, camera_z, {builds, uploads, upload_bytes, motion}, producer, Backend(calls));
        CheckFrameWork(frame);
        return frame;
    }
    FarVolumeResidentObservation Observe(FarTileKey key) const {
        return Observation(owner, key);
    }
    FarVolumeEligibility State(FarTileKey key) const {
        return Observe(key).eligibility;
    }
    std::uint64_t Free() const {
        return pool->limit() - pool->used();
    }
    double Nearest(FarTileKey key) const {
        return FarTileNearestDistance(key, camera_x, camera_z);
    }
    double Priority(FarTileKey key) const {
        return FarTilePriorityDistance(key, camera_x, camera_z, motion);
    }
    // True only for the parameter whose travel reorders East ahead of West.
    bool EastFirst() const {
        return Priority(kAdmissionEast) < Priority(kAdmissionWest);
    }

    FarVolumeTierMemory memory;
    FarVolumeResidency owner;
    FarVolumeMemoryPool* pool;
    FarCameraMotion motion;
    std::vector<FarVolumeWantedRequest> wanted;
    std::size_t calls = 0;
    double camera_x = 0.4 * static_cast<double>(FarTileEdgeMeters(4));
    double camera_z = 0.5 * static_cast<double>(FarTileEdgeMeters(4));
};
void AddAdmissionTiles(AdmissionFixture& state, std::span<const FarVolumeWantedRequest> tiles) {
    state.wanted.insert(state.wanted.end(), tiles.begin(), tiles.end());
    ASSERT_TRUE(state.owner.ReplaceWanted(state.wanted));
}
void ReadyAdmissionTiles(AdmissionFixture& state,
                         std::span<const FarVolumeWantedRequest> tiles,
                         const FarVolumeAuthorityProducer& producer) {
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, tiles));
    ASSERT_TRUE(WaitReady(state.owner, tiles, producer));
}
void SettleAdmissionTiles(AdmissionFixture& state,
                          std::span<const FarVolumeWantedRequest> tiles,
                          const FarVolumeAuthorityProducer& producer) {
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, tiles, producer));
    const auto frame = state.owner.AdvanceFrame(
        0, 0, {0, tiles.size(), kAdmissionUploadBytes}, {}, Backend(state.calls));
    CheckFrameWork(frame);
    ASSERT_EQ(frame.uploaded, tiles.size());
    for (const auto& tile : tiles) {
        const auto settled = state.Observe(tile.identity.key);
        ASSERT_EQ(settled.eligibility, FarVolumeEligibility::Settled);
        ASSERT_TRUE(IsFarTileCovering(settled.coverage));
    }
}
// New content for already wanted wet tiles; returns once all hold a completion.
void RebuildAdmissionTiles(AdmissionFixture& state,
                           std::span<const FarTileKey> keys,
                           const FarVolumeAuthorityProducer& producer) {
    std::vector<FarVolumeWantedRequest> rebuilt;
    for (auto& request : state.wanted) {
        if (std::find(keys.begin(), keys.end(), request.identity.key) == keys.end())
            continue;
        ++request.identity.content_hash;
        request.water = std::make_shared<const FarWorldConstantWaterObservation>(
            request.identity.content_hash, true, 0.0f);
        rebuilt.push_back(request);
    }
    ASSERT_EQ(rebuilt.size(), keys.size());
    ASSERT_TRUE(state.owner.ReplaceWanted(state.wanted));
    ASSERT_TRUE(WaitReady(state.owner, rebuilt, producer));
}
// Advances until `key` holds a completion; `each` checks every frame on the way.
template<typename Each>
void AwaitAdmissionCompletion(AdmissionFixture& state,
                              FarTileKey key,
                              const FarVolumeAuthorityProducer& producer,
                              std::size_t builds,
                              const Each& each) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (state.State(key) != FarVolumeEligibility::Ready) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        each(state.Advance(builds, 0, producer));
        std::this_thread::yield();
    }
}
} // namespace

TEST_P(FarVolumeResidencyMotion, NewlyFittingUploadPrecedesSuccessfulVictimAdmission) {
    JobSystem jobs;
    jobs.startup(2);
    for (const unsigned phase : {0u, 3u}) {
        SCOPED_TRACE(phase);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        const auto* retained = state.owner.Resource(kAdmissionSouthEast);
        const std::array added{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
        ASSERT_NO_FATAL_FAILURE(
            ReadyAdmissionTiles(state, added, AdmissionProducer({kAdmissionWest})));
        const auto bytes = state.Observe(kAdmissionWest).ready_upload_bytes;
        ASSERT_GT(state.Observe(kAdmissionEast).ready_upload_bytes, bytes);
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        AdmissionInterleave interleave(pressure, false, false, bytes, 1, phase);
        const auto frame = state.Advance(0, 1);
        EXPECT_EQ(interleave.calls, 1u);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.uploaded, 1u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
        EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Ready);
        EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
    }
}

TEST_P(FarVolumeResidencyMotion, LiveHeadroomReducesVictimsBetweenTransactionWalks) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool sufficient : {false, true}) {
        SCOPED_TRACE(sufficient);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        const auto* retained = state.owner.Resource(kAdmissionSouthEast);
        const std::array added{WetWanted(kAdmissionWest)};
        ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
        const auto bytes = state.Observe(kAdmissionWest).ready_upload_bytes;
        ASSERT_GE(state.Observe(kAdmissionSouthEast).gpu_bytes, bytes);
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        AdmissionInterleave interleave(
            pressure, false, false, sufficient ? bytes : bytes - 1, 1, 2);
        const auto frame = state.Advance(0, 1);
        EXPECT_EQ(interleave.calls, sufficient ? 1u : 2u);
        EXPECT_EQ(frame.evicted, sufficient ? 0u : 1u);
        EXPECT_EQ(frame.uploaded, 1u);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), sufficient ? retained : nullptr);
    }
}

TEST_P(FarVolumeResidencyMotion, RepeatedSelectionChargeRacesKeepResidentsAndReadyWork) {
    JobSystem jobs;
    jobs.startup(2);
    for (const unsigned phase : {0u, 3u}) {
        SCOPED_TRACE(phase);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        const auto* retained = state.owner.Resource(kAdmissionSouthEast);
        const auto gpu_bytes = state.Observe(kAdmissionSouthEast).gpu_bytes;
        const std::array added{WetWanted(kAdmissionWest)};
        ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
        ASSERT_GT(state.Observe(kAdmissionWest).ready_upload_bytes, 2u);
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        AdmissionInterleave interleave(pressure, false, false, 1, 2, phase);
        const auto frame = state.Advance(0, 1);
        EXPECT_EQ(interleave.calls, 2u);
        EXPECT_EQ(frame.upload_attempts, 0u);
        EXPECT_EQ(frame.uploaded, 0u);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Ready);
        EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::Settled);
        EXPECT_EQ(state.Observe(kAdmissionSouthEast).gpu_bytes, gpu_bytes);
        EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
        pressure.Reset();
        EXPECT_EQ(state.Advance(0, 1).uploaded, 1u);
    }
}

TEST_P(FarVolumeResidencyMotion, ReservationRefusalAfterSelectionPreservesVictim) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    const auto* retained = state.owner.Resource(kAdmissionSouthEast);
    const std::array added{WetWanted(kAdmissionWest)};
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free()));
    const auto used = state.pool->used();
    AdmissionInterleave interleave(pressure, false, false, 0, 1, 1);
    interleave.refuse = true;
    const auto frame = state.Advance(0, 1);
    EXPECT_EQ(interleave.calls, 1u);
    EXPECT_EQ(frame.upload_attempts, 1u);
    EXPECT_EQ(frame.uploaded, 0u);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(state.pool->used(), used);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Ready);
    EXPECT_EQ(state.owner.Resource(kAdmissionWest), nullptr);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::Settled);
    EXPECT_TRUE(IsFarTileCovering(state.Observe(kAdmissionSouthEast).coverage));
    state.pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    const auto retry = state.Advance(0, 1);
    EXPECT_EQ(retry.evicted, 1u);
    EXPECT_EQ(retry.uploaded, 1u);
}

TEST_P(FarVolumeResidencyMotion, BackendFailureAfterReservationRetiresTheFundingVictims) {
    JobSystem jobs;
    jobs.startup(2);
    for (const unsigned failure : {0u, 1u, 2u}) {
        SCOPED_TRACE(failure);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        const auto gpu_bytes = state.Observe(kAdmissionSouthEast).gpu_bytes;
        const std::array added{WetWanted(kAdmissionWest)};
        ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        const FarVolumeUploadBackend backend =
            [&](const auto&) -> std::unique_ptr<FarVolumeGpuAllocation> {
            if (failure == 0)
                return {};
            if (failure == 1)
                throw std::bad_alloc();
            return std::make_unique<Gpu>(1);
        };
        const auto frame = state.owner.AdvanceFrame(state.camera_x,
                                                    state.camera_z,
                                                    {0, 1, kAdmissionUploadBytes, state.motion},
                                                    {},
                                                    backend);
        CheckFrameWork(frame);
        EXPECT_EQ(frame.upload_attempts, 1u);
        EXPECT_EQ(frame.uploaded, 0u);
        // The reservation spent the victim's bytes before the backend ran, so the
        // victim is already destroyed; the failure rejects only the new tile.
        EXPECT_EQ(frame.evicted, 1u);
        EXPECT_EQ(frame.rejected, 1u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::RequestRejected);
        EXPECT_EQ(state.owner.Resource(kAdmissionWest), nullptr);
        EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
        EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), nullptr);
        EXPECT_EQ(state.Observe(kAdmissionSouthEast).gpu_bytes, 0u);
        EXPECT_LE(state.pool->used(), state.pool->limit() - gpu_bytes);
    }
}

TEST_P(FarVolumeResidencyMotion, ProducerRefusalKeepsVictimsUnlessCollateralWasSpent) {
    JobSystem jobs;
    jobs.startup(2);
    // Empty, exception, partial/short allocation, invalid input, copy and shutdown refusal.
    // Modes 2, 3, 5 and 6 reach the commit point (a producer charge or the enqueue).
    for (const unsigned failure : {0u, 1u, 2u, 3u, 4u, 5u, 6u}) {
        SCOPED_TRACE(failure);
        const bool spent = failure == 2 || failure == 3 || failure == 5 || failure == 6;
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        const auto* retained = state.owner.Resource(kAdmissionSouthEast);
        const auto gpu_bytes = state.Observe(kAdmissionSouthEast).gpu_bytes;
        auto request = WetWanted(kAdmissionWest);
        request.build_headroom_bytes = gpu_bytes;
        ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        const auto used = state.pool->used();
        const auto copies = std::make_shared<unsigned>(0);
        const FarVolumeAuthorityProducer producer =
            [&](const auto& wanted, auto& pool) -> std::optional<FarVolumeAuthority> {
            if (failure == 1)
                throw std::bad_alloc();
            FarVolumeMemoryLease payload(pool);
            if (failure == 2) {
                EXPECT_TRUE(payload.TryCharge(gpu_bytes / 2));
                return {};
            }
            if (failure == 3) {
                EXPECT_TRUE(payload.TryCharge(gpu_bytes));
                EXPECT_FALSE(payload.TryCharge(1));
                return {};
            }
            if (failure == 6)
                return Authority(wanted);
            if (failure == 5) {
                auto authority = Authority(wanted);
                authority.density = DispatchCopyRefusal(copies);
                return authority;
            }
            if (failure == 4) {
                auto invalid = Authority(wanted);
                ++invalid.field_identity;
                return invalid;
            }
            return {};
        };
        if (failure == 6)
            jobs.shutdown();
        const auto frame = state.Advance(1, 0, producer);
        if (failure == 5) {
            EXPECT_EQ(*copies, 3u);
        }
        EXPECT_EQ(frame.build_attempts, 1u);
        EXPECT_EQ(frame.dispatched, 0u);
        EXPECT_EQ(frame.rejected, 1u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::RequestRejected);
        EXPECT_EQ(state.owner.Resource(kAdmissionWest), nullptr);
        if (spent) {
            // The producer allocated, or the work was enqueued, so the victim
            // already died to keep live memory within the limit.
            EXPECT_EQ(frame.evicted, 1u);
            EXPECT_EQ(state.pool->used(), used - gpu_bytes);
            EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), nullptr);
            EXPECT_EQ(state.Observe(kAdmissionSouthEast).gpu_bytes, 0u);
            EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
        } else {
            EXPECT_EQ(frame.evicted, 0u);
            EXPECT_EQ(state.pool->used(), used);
            EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
            EXPECT_EQ(state.Observe(kAdmissionSouthEast).gpu_bytes, gpu_bytes);
            EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::Settled);
            EXPECT_TRUE(IsFarTileCovering(state.Observe(kAdmissionSouthEast).coverage));
        }
    }
}

TEST_P(FarVolumeResidencyMotion, ProducerChargeRaceRestartsOnceWithoutSpendingVictims) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool charged : {false, true}) {
        SCOPED_TRACE(charged);
        for (const unsigned releases : {1u, 2u}) {
            SCOPED_TRACE(releases);
            AdmissionFixture state(jobs, GetParam().motion);
            const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
            const std::array detail{WetWanted(kAdmissionSouthEast)};
            ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
            ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
            const auto* retained = state.owner.Resource(kAdmissionSouthEast);
            auto request = WetWanted(kAdmissionWest);
            request.build_headroom_bytes = state.Observe(kAdmissionSouthEast).gpu_bytes;
            ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
            FarVolumeMemoryLease pressure(*state.pool);
            ASSERT_TRUE(pressure.TryCharge(state.Free()));
            unsigned calls = 0;
            const FarVolumeAuthorityProducer producer =
                [&](const auto& wanted, auto& pool) -> std::optional<FarVolumeAuthority> {
                if (++calls <= releases) {
                    std::thread worker([&] { pressure.Uncharge(1); });
                    worker.join();
                }
                FarVolumeMemoryLease payload(pool);
                if (charged && !payload.TryCharge(1))
                    return {};
                return Authority(wanted);
            };
            const auto frame = state.Advance(2, 0, producer);
            EXPECT_EQ(calls, 2u);
            EXPECT_EQ(frame.build_attempts, 2u);
            EXPECT_EQ(frame.rejected, 0u);
            if (releases == 1) {
                EXPECT_EQ(frame.evicted, 1u);
                EXPECT_EQ(frame.dispatched, 1u);
            } else {
                EXPECT_EQ(frame.evicted, 0u);
                EXPECT_EQ(frame.dispatched, 0u);
                EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Wanted);
                EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::Settled);
                EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
                pressure.Reset();
                EXPECT_EQ(state.Advance(1, 0, AdmissionProducer()).dispatched, 1u);
            }
        }
    }
}

namespace {
// Counts the bytes of GPU objects that are alive, independent of any pool
// charge, so a test can compare real memory with the pool limit.
struct LiveGpuLedger {
    std::atomic<std::uint64_t> live{0};
    std::atomic<std::uint64_t> worst{0};
    std::uint64_t other = 0;
};
class LedgerGpu final : public FarVolumeGpuAllocation {
public:
    LedgerGpu(LiveGpuLedger& ledger, std::uint64_t bytes)
        : ledger_(ledger)
        , bytes_(bytes) {
        const auto now = ledger_.live.fetch_add(bytes_) + bytes_ + ledger_.other;
        auto seen = ledger_.worst.load();
        while (seen < now && !ledger_.worst.compare_exchange_weak(seen, now)) {}
    }
    ~LedgerGpu() override {
        ledger_.live.fetch_sub(bytes_);
    }
    std::uint64_t bytes() const noexcept override {
        return bytes_;
    }

private:
    LiveGpuLedger& ledger_;
    std::uint64_t bytes_;
};
FarVolumeUploadBackend LedgerBackend(LiveGpuLedger& ledger) {
    return [&ledger](const auto& mesh) {
        return std::make_unique<LedgerGpu>(ledger,
                                           mesh.vertices.size() * sizeof(FarTileVertex) +
                                               mesh.indices.size() * sizeof(std::uint32_t));
    };
}
} // namespace

TEST_P(FarVolumeResidencyMotion, CollateralFundedUploadNeverHoldsMoreLiveBytesThanTheLimit) {
    JobSystem jobs;
    jobs.startup(2);
    LiveGpuLedger ledger;
    AdmissionFixture state(jobs, GetParam().motion);
    const auto backend = LedgerBackend(ledger);
    const auto upload = [&](std::size_t count) {
        const auto frame = state.owner.AdvanceFrame(state.camera_x,
                                                    state.camera_z,
                                                    {0, count, kAdmissionUploadBytes, state.motion},
                                                    {},
                                                    backend);
        CheckFrameWork(frame);
        return frame;
    };
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_EQ(upload(1).uploaded, 1u);
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, detail, AdmissionProducer()));
    ASSERT_EQ(upload(1).uploaded, 1u);
    const auto* retained = state.owner.Resource(kAdmissionSouthEast);
    ASSERT_NE(retained, nullptr);
    const std::array added{WetWanted(kAdmissionWest)};
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
    // Fill the pool so that only the covered victim can fund the new upload.
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free()));
    ledger.other = state.pool->used() - ledger.live.load();
    const auto limit = state.pool->limit();
    ASSERT_EQ(state.pool->used(), limit);

    // The first attempt loses the reservation race after victim selection: it
    // is deferred, the completion stays Ready and nothing is destroyed.
    {
        AdmissionInterleave interleave(pressure, false, false, 0, 1, 1);
        interleave.refuse = true;
        const auto frame = upload(1);
        EXPECT_EQ(interleave.calls, 1u);
        EXPECT_EQ(frame.uploaded, 0u);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Ready);
        EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
        EXPECT_LE(ledger.other + ledger.live.load(), limit);
    }
    state.pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());

    // The retry completes the upload by retiring the victim, and at no point do
    // the live objects plus other charges exceed the pool limit.
    const auto retry = upload(1);
    EXPECT_EQ(retry.uploaded, 1u);
    EXPECT_EQ(retry.evicted, 1u);
    EXPECT_EQ(retry.rejected, 0u);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), nullptr);
    EXPECT_NE(state.owner.Resource(kAdmissionWest), nullptr);
    EXPECT_LE(ledger.worst.load(), limit);
    EXPECT_LE(state.pool->peak(), limit);
    EXPECT_LE(ledger.other + ledger.live.load(), limit);
}

TEST_P(FarVolumeResidencyMotion, ScratchReleaseBetweenUploadScanAndDecisionDoesNotLatch) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool multiple : {false, true}) {
        for (const bool at_rejection : {false, true}) {
            SCOPED_TRACE(multiple);
            SCOPED_TRACE(at_rejection);
            AdmissionFixture state(jobs, GetParam().motion);
            const std::array tiles{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
            const auto requests = std::span(tiles).first(multiple ? 2 : 1);
            ASSERT_NO_FATAL_FAILURE(
                ReadyAdmissionTiles(state, requests, AdmissionProducer({kAdmissionWest})));
            const auto west = state.Observe(kAdmissionWest);
            ASSERT_GT(west.ready_upload_bytes, 0u);
            if (multiple) {
                ASSERT_GT(state.Observe(kAdmissionEast).ready_upload_bytes,
                          west.ready_upload_bytes);
                ASSERT_LT(state.Nearest(kAdmissionWest), state.Nearest(kAdmissionEast));
            }
            FarVolumeMemoryLease pressure(*state.pool);
            ASSERT_TRUE(pressure.TryCharge(state.Free()));
            // Model a worker returning scratch, either before the admission walk
            // or after Headroom refused. Only the nearer/smaller completion fits.
            AdmissionInterleave interleave(
                pressure, false, at_rejection, west.ready_upload_bytes, 1);
            const auto frame = state.Advance(0, 1);
            EXPECT_EQ(interleave.calls, 1u);
            EXPECT_EQ(frame.rejected, 0u);
            EXPECT_FALSE(frame.horizon_refused);
            EXPECT_EQ(frame.upload_attempts, 1u);
            EXPECT_EQ(frame.uploaded, 1u);
            EXPECT_EQ(frame.evicted, 0u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
            EXPECT_NE(state.owner.Resource(kAdmissionWest), nullptr);
            if (multiple) {
                const auto east = state.Observe(kAdmissionEast);
                EXPECT_EQ(east.eligibility, FarVolumeEligibility::Ready);
                EXPECT_GT(east.cpu_bytes, 0u);
                EXPECT_GT(east.ready_upload_bytes, 0u);
            }
        }
    }
}

TEST_P(FarVolumeResidencyMotion, ChangingUploadChargesRestartOnceThenRetainCompletion) {
    JobSystem jobs;
    jobs.startup(2);
    for (const std::size_t releases : {1u, 2u}) {
        SCOPED_TRACE(releases);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array tiles{WetWanted(kAdmissionWest)};
        ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, tiles, AdmissionProducer()));
        const auto ready = state.Observe(kAdmissionWest);
        ASSERT_GT(ready.ready_upload_bytes, 2u);
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        AdmissionInterleave interleave(pressure, false, true, 1, releases);
        const auto frame = state.Advance(0, 1);
        EXPECT_EQ(interleave.calls, 2u);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(frame.uploaded, 0u);
        if (releases == 1) {
            // The retry sees stable, insufficient room: preserve the usual latch.
            EXPECT_EQ(frame.rejected, 1u);
            EXPECT_EQ(frame.upload_attempts, 1u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::RequestRejected);
        } else {
            EXPECT_EQ(frame.rejected, 0u);
            EXPECT_EQ(frame.upload_attempts, 0u);
            const auto kept = state.Observe(kAdmissionWest);
            EXPECT_EQ(kept.eligibility, FarVolumeEligibility::Ready);
            EXPECT_EQ(kept.cpu_bytes, ready.cpu_bytes);
            EXPECT_EQ(kept.ready_upload_bytes, ready.ready_upload_bytes);
            pressure.Reset();
            const auto retry = state.Advance(0, 1);
            EXPECT_EQ(retry.rejected, 0u);
            EXPECT_EQ(retry.uploaded, 1u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
        }
    }
}

TEST_P(FarVolumeResidencyMotion, ScratchReleaseBeforeBuildRefusalRestartsWithoutLatch) {
    JobSystem jobs;
    jobs.startup(2);
    // Enough room, still blocked but stable on retry, and repeated changes.
    for (const std::size_t releases : {0u, 1u, 2u}) {
        SCOPED_TRACE(releases);
        AdmissionFixture state(jobs, GetParam().motion);
        auto request = WetWanted(kAdmissionWest);
        request.build_headroom_bytes = 1024;
        ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        AdmissionInterleave interleave(pressure,
                                       true,
                                       true,
                                       releases == 0 ? pressure.bytes() : 1,
                                       releases == 0 ? 1 : releases);
        const auto frame = state.Advance(1, 0, AdmissionProducer());
        EXPECT_EQ(frame.evicted, 0u);
        if (releases == 0) {
            EXPECT_EQ(interleave.calls, 1u);
            EXPECT_EQ(frame.rejected, 0u);
            EXPECT_EQ(frame.build_attempts, 1u);
            EXPECT_EQ(frame.dispatched, 1u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Building);
        } else if (releases == 1) {
            EXPECT_EQ(interleave.calls, 2u);
            EXPECT_EQ(frame.rejected, 1u);
            EXPECT_EQ(frame.build_attempts, 1u);
            EXPECT_EQ(frame.dispatched, 0u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::RequestRejected);
        } else {
            EXPECT_EQ(interleave.calls, 2u);
            EXPECT_EQ(frame.rejected, 0u);
            EXPECT_EQ(frame.build_attempts, 0u);
            EXPECT_EQ(frame.dispatched, 0u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Wanted);
            pressure.Reset();
            const auto retry = state.Advance(1, 0, AdmissionProducer());
            EXPECT_EQ(retry.rejected, 0u);
            EXPECT_EQ(retry.dispatched, 1u);
        }
    }
}

TEST_P(FarVolumeResidencyMotion, ScratchReleaseMakesPreviouslyInsufficientVictimAdmissible) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool build : {false, true}) {
        SCOPED_TRACE(build);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(
            SettleAdmissionTiles(state, detail, AdmissionProducer({kAdmissionSouthEast})));
        const auto victim = state.Observe(kAdmissionSouthEast);
        ASSERT_GT(victim.gpu_bytes, 0u);
        ASSERT_LT(state.Nearest(kAdmissionWest), state.Nearest(kAdmissionSouthEast));
        auto request = WetWanted(kAdmissionWest);
        std::uint64_t bytes = 0;
        if (build) {
            request.build_headroom_bytes = victim.gpu_bytes + 1;
            bytes = request.build_headroom_bytes;
            ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
        } else {
            ASSERT_NO_FATAL_FAILURE(
                ReadyAdmissionTiles(state, std::array{request}, AdmissionProducer()));
            bytes = state.Observe(kAdmissionWest).ready_upload_bytes;
        }
        ASSERT_GT(bytes, victim.gpu_bytes);
        FarVolumeMemoryLease pressure(*state.pool);
        ASSERT_TRUE(pressure.TryCharge(state.Free()));
        // Neither the initial charge snapshot nor the release alone suffices.
        // The retry must discover that release plus this victim now admits work.
        AdmissionInterleave interleave(pressure, build, true, bytes - victim.gpu_bytes, 1);
        const auto frame = state.Advance(build ? 1 : 0, build ? 0 : 1, AdmissionProducer());
        EXPECT_EQ(interleave.calls, 1u);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.evicted, 1u);
        EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
        if (build) {
            EXPECT_EQ(frame.dispatched, 1u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Building);
        } else {
            EXPECT_EQ(frame.uploaded, 1u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
        }
    }
}

// Two equal-size rebuilds are blocked while a shrinking third
// completion fits. Nothing is refused while a retained completion still fits.
TEST_P(FarVolumeResidencyMotion, EqualRebuildsStayReadyWhileShrinkingThirdCompletionUploads) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionEast)),
                             Wanted(FarTileParent(kAdmissionWest))};
    const std::array tiles{
        WetWanted(kAdmissionEast), WetWanted(kAdmissionWest), WetWanted(kAdmissionSouthWest)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, tiles, AdmissionProducer()));
    const std::array keys{kAdmissionEast, kAdmissionWest, kAdmissionSouthWest};
    ASSERT_NO_FATAL_FAILURE(
        RebuildAdmissionTiles(state, keys, AdmissionProducer({kAdmissionSouthWest})));
    const auto a = state.Observe(kAdmissionEast);
    const auto b = state.Observe(kAdmissionWest);
    const auto c = state.Observe(kAdmissionSouthWest);
    ASSERT_EQ(a.gpu_bytes, a.ready_upload_bytes);
    ASSERT_EQ(b.gpu_bytes, b.ready_upload_bytes);
    ASSERT_EQ(a.ready_upload_bytes, b.ready_upload_bytes);
    ASSERT_GT(c.gpu_bytes, c.ready_upload_bytes);
    ASSERT_GE(c.cpu_bytes, c.ready_upload_bytes);
    ASSERT_GE(c.gpu_bytes + c.cpu_bytes, a.ready_upload_bytes);
    ASSERT_GE(state.Free(), c.ready_upload_bytes);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free() - c.ready_upload_bytes));
    ASSERT_LT(state.Free(), a.ready_upload_bytes);
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    const auto initial_calls = state.calls;
    const auto frame = state.Advance(0, 3);
    EXPECT_EQ(frame.uploaded, 3u);
    EXPECT_EQ(frame.upload_attempts, 3u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.evicted, 0u);
    EXPECT_EQ(state.calls, initial_calls + 3);
    for (const auto& key : keys) {
        const auto settled = state.Observe(key);
        EXPECT_EQ(settled.eligibility, FarVolumeEligibility::Settled);
        EXPECT_EQ(settled.cpu_bytes, 0u);
        EXPECT_NE(state.owner.Resource(key), nullptr);
        EXPECT_TRUE(IsFarTileCovering(settled.coverage));
    }
}

// An admission that victims cannot satisfy changes nothing. It
// must not evict covered detail and then refuse the request anyway.
TEST_P(FarVolumeResidencyMotion, InsufficientVictimsLeaveCoveredDetailResident) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool build : {false, true}) {
        SCOPED_TRACE(build);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        // Flat wet detail is smaller than the column mesh that wants its bytes.
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(
            SettleAdmissionTiles(state, detail, AdmissionProducer({kAdmissionSouthEast})));
        std::array<const FarVolumeGpuAllocation*, 1> retained{};
        std::uint64_t victim_bytes = 0;
        for (std::size_t i = 0; i < detail.size(); ++i) {
            retained[i] = state.owner.Resource(detail[i].identity.key);
            ASSERT_NE(retained[i], nullptr);
            ASSERT_LT(state.Nearest(kAdmissionWest), state.Nearest(detail[i].identity.key));
            victim_bytes += state.Observe(detail[i].identity.key).gpu_bytes;
        }
        ASSERT_GT(victim_bytes, 0u);
        FarVolumeMemoryLease pressure(*state.pool);
        FarVolumeFrameResult frame;
        if (build) {
            ASSERT_TRUE(pressure.TryCharge(state.Free() / 2));
            auto added = WetWanted(kAdmissionWest);
            // One byte more than evicting every covered victim would free.
            added.build_headroom_bytes = state.Free() + victim_bytes + 1;
            ASSERT_LE(added.build_headroom_bytes, state.pool->limit());
            ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{added}));
            frame = state.Advance(1, 0, AdmissionProducer());
            EXPECT_EQ(frame.build_attempts, 1u);
            EXPECT_EQ(frame.dispatched, 0u);
        } else {
            const std::array added{WetWanted(kAdmissionWest)};
            ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
            ASSERT_GT(state.Observe(kAdmissionWest).ready_upload_bytes, victim_bytes);
            ASSERT_TRUE(pressure.TryCharge(state.Free()));
            const auto initial_calls = state.calls;
            frame = state.Advance(0, 2);
            EXPECT_EQ(frame.upload_attempts, 1u);
            EXPECT_EQ(frame.uploaded, 0u);
            EXPECT_EQ(state.calls, initial_calls);
            EXPECT_EQ(state.Observe(kAdmissionWest).cpu_bytes, 0u);
        }
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(frame.rejected, 1u);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::RequestRejected);
        EXPECT_EQ(state.owner.Resource(kAdmissionWest), nullptr);
        for (std::size_t i = 0; i < detail.size(); ++i) {
            const auto kept = state.Observe(detail[i].identity.key);
            EXPECT_EQ(kept.eligibility, FarVolumeEligibility::Settled);
            EXPECT_TRUE(IsFarTileCovering(kept.coverage));
            EXPECT_EQ(state.owner.Resource(detail[i].identity.key), retained[i]);
        }
    }
}

// Usage that rises between the owner-side check and the atomic
// GPU reservation refuses the upload. The completion stays Ready and retries;
// selected victims remain resident until its reservation succeeds.
TEST_P(FarVolumeResidencyMotion, RefusedGpuReservationKeepsCompletionReadyForRetry) {
    JobSystem jobs;
    jobs.startup(2);
    for (const bool evicts : {false, true}) {
        SCOPED_TRACE(evicts);
        AdmissionFixture state(jobs, GetParam().motion);
        const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
        const std::array detail{WetWanted(kAdmissionSouthEast)};
        const std::array added{WetWanted(kAdmissionWest)};
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
        ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
        const auto ready = state.Observe(kAdmissionWest);
        ASSERT_GT(ready.ready_upload_bytes, 0u);
        ASSERT_GE(state.Observe(kAdmissionSouthEast).gpu_bytes, ready.ready_upload_bytes);
        FarVolumeMemoryLease pressure(*state.pool);
        if (evicts) {
            ASSERT_TRUE(pressure.TryCharge(state.Free()));
        }
        // Every reservation from here on is refused, as if a worker took the room.
        state.pool->RefuseAttemptsFrom(state.pool->attempts());
        const auto initial_calls = state.calls;
        const auto refused = state.Advance(0, 2);
        EXPECT_EQ(refused.upload_attempts, 1u);
        EXPECT_EQ(refused.uploaded, 0u);
        EXPECT_EQ(refused.rejected, 0u);
        EXPECT_EQ(refused.upload_bytes, 0u);
        EXPECT_EQ(refused.evicted, 0u);
        EXPECT_EQ(state.calls, initial_calls);
        const auto kept = state.Observe(kAdmissionWest);
        EXPECT_EQ(kept.eligibility, FarVolumeEligibility::Ready);
        EXPECT_EQ(kept.cpu_bytes, ready.cpu_bytes);
        EXPECT_EQ(kept.ready_upload_bytes, ready.ready_upload_bytes);
        state.pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
        const auto retry = state.Advance(0, 2);
        EXPECT_EQ(retry.upload_attempts, 1u);
        EXPECT_EQ(retry.uploaded, 1u);
        EXPECT_EQ(retry.rejected, 0u);
        EXPECT_EQ(retry.evicted, evicts ? 1u : 0u);
        EXPECT_EQ(state.calls, initial_calls + 1);
        EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
        EXPECT_NE(state.owner.Resource(kAdmissionWest), nullptr);
        EXPECT_EQ(state.State(kAdmissionSouthEast),
                  evicts ? FarVolumeEligibility::BudgetEvicted : FarVolumeEligibility::Settled);
    }
}

// The victim walk passes an entry
// that holds a completion and reaches the settled victim behind it. The evicted
// set and both uploads are the same for every travel direction.
TEST_P(FarVolumeResidencyMotion, AdmissionWalkPassesRetainedCompletionToSettledVictim) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouth))};
    const std::array tiles{
        WetWanted(kAdmissionEast), WetWanted(kAdmissionWest), WetWanted(kAdmissionSouth)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, tiles, AdmissionProducer()));
    // East rebuilds at equal size, West shrinks, South stays settled detail.
    ASSERT_NO_FATAL_FAILURE(RebuildAdmissionTiles(
        state, std::array{kAdmissionEast, kAdmissionWest}, AdmissionProducer({kAdmissionWest})));
    const auto a = state.Observe(kAdmissionEast);
    const auto b = state.Observe(kAdmissionWest);
    const auto victim = state.Observe(kAdmissionSouth);
    ASSERT_EQ(victim.eligibility, FarVolumeEligibility::Settled);
    ASSERT_GT(a.ready_upload_bytes, b.ready_upload_bytes);
    ASSERT_EQ(a.gpu_bytes, a.ready_upload_bytes);
    ASSERT_GT(a.cpu_bytes, 0u);
    ASSERT_GE(victim.gpu_bytes, a.ready_upload_bytes);
    ASSERT_GE(victim.gpu_bytes + b.gpu_bytes + b.cpu_bytes - b.ready_upload_bytes,
              a.ready_upload_bytes);
    const auto* retained_a = state.owner.Resource(kAdmissionEast);
    ASSERT_NE(retained_a, nullptr);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free()));
    // By distance the retained East completion sits beyond the settled victim.
    ASSERT_GT(state.Nearest(kAdmissionEast), state.Nearest(kAdmissionSouth));
    ASSERT_GT(state.Nearest(kAdmissionSouth), state.Nearest(kAdmissionWest));
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    const auto initial_calls = state.calls;
    const FarVolumeUploadBackend backend = [&](const FarVolumeRenderMesh& mesh) {
        // Latching work runs nearest first whatever the travel direction.
        const auto expected = state.calls == initial_calls ? kAdmissionWest : kAdmissionEast;
        EXPECT_EQ(mesh.request.key, Wanted(expected).intent.key);
        EXPECT_EQ(state.State(kAdmissionSouth), FarVolumeEligibility::BudgetEvicted);
        if (state.calls == initial_calls) {
            const auto held = state.Observe(kAdmissionEast);
            EXPECT_EQ(held.eligibility, FarVolumeEligibility::Ready);
            EXPECT_EQ(held.cpu_bytes, a.cpu_bytes);
            EXPECT_EQ(state.owner.Resource(kAdmissionEast), retained_a);
        }
        ++state.calls;
        return std::make_unique<Gpu>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                     mesh.indices.size() * sizeof(std::uint32_t));
    };
    const auto frame = state.owner.AdvanceFrame(
        state.camera_x, state.camera_z, {0, 2, kAdmissionUploadBytes, state.motion}, {}, backend);
    CheckFrameWork(frame);
    EXPECT_EQ(frame.uploaded, 2u);
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.evicted, 1u);
    EXPECT_EQ(frame.upload_bytes, a.ready_upload_bytes + b.ready_upload_bytes);
    EXPECT_EQ(state.calls, initial_calls + 2);
    EXPECT_NE(state.owner.Resource(kAdmissionEast), retained_a);
    const auto repeat = state.Advance(0, 0);
    EXPECT_EQ(repeat.evicted, 0u);
    for (const auto& key : {kAdmissionEast, kAdmissionWest, kAdmissionSouth}) {
        const bool evicted = key == kAdmissionSouth;
        const auto observed = state.Observe(key);
        EXPECT_EQ(observed.eligibility,
                  evicted ? FarVolumeEligibility::BudgetEvicted : FarVolumeEligibility::Settled);
        EXPECT_EQ(observed.cpu_bytes, 0u);
        EXPECT_EQ(IsFarTileCovering(observed.coverage), !evicted);
        EXPECT_EQ(state.owner.Resource(key) != nullptr, !evicted);
    }
}

// With one build attempt, travel puts another blocked request
// first. The nearest one takes the victim; the other is never refused while a
// build is in flight or a completion is retained, and is admitted afterwards.
TEST_P(FarVolumeResidencyMotion, BlockedBuildsEvictNearestFirstAndStayWantedWhileWorkIsPending) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    const auto victim = state.Observe(kAdmissionSouthEast);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free() / 2));
    std::array added{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
    for (auto& request : added)
        request.build_headroom_bytes = state.Free() + 1;
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, added));
    ASSERT_LT(state.Nearest(kAdmissionWest), state.Nearest(kAdmissionEast));
    ASSERT_LT(state.Nearest(kAdmissionEast), state.Nearest(kAdmissionSouthEast));
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    // Estimates are not reserved, so West's producer keeps the victim's bytes
    // charged while it builds. West is flat: its upload needs less than that.
    FarVolumeMemoryLease snapshot(*state.pool);
    const FarVolumeAuthorityProducer producer = [&](const auto& request, auto&) {
        const bool west = request.identity.key == kAdmissionWest;
        if (west) {
            EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
            EXPECT_TRUE(snapshot.TryCharge(victim.gpu_bytes));
        }
        return Authority(request, !west);
    };
    const auto first = state.Advance(1, 0, producer);
    EXPECT_EQ(first.build_attempts, 1u);
    EXPECT_EQ(first.dispatched, 1u);
    EXPECT_EQ(first.evicted, 1u);
    EXPECT_EQ(first.rejected, 0u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Building);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Wanted);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
    const auto waiting = [&](const FarVolumeFrameResult& frame) {
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.evicted, 0u);
        EXPECT_EQ(frame.dispatched, 0u);
        EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Wanted);
    };
    ASSERT_NO_FATAL_FAILURE(AwaitAdmissionCompletion(state, kAdmissionWest, producer, 1, waiting));
    // The retained completion can still release bytes: East keeps waiting.
    for (int i = 0; i < 3; ++i)
        waiting(state.Advance(1, 0, producer));
    ASSERT_GT(victim.gpu_bytes, state.Observe(kAdmissionWest).ready_upload_bytes);
    snapshot.Reset();
    const auto admitted = state.Advance(1, 1, producer);
    EXPECT_EQ(admitted.uploaded, 1u);
    EXPECT_EQ(admitted.dispatched, 1u);
    EXPECT_EQ(admitted.rejected, 0u);
    EXPECT_EQ(admitted.evicted, 0u);
    ASSERT_NO_FATAL_FAILURE(AwaitAdmissionCompletion(
        state, kAdmissionEast, producer, 1, [](const FarVolumeFrameResult& frame) {
            EXPECT_EQ(frame.rejected, 0u);
        }));
    pressure.Reset();
    EXPECT_EQ(state.Advance(0, 1).uploaded, 1u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Settled);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
}

// A build that only becomes possible once uploads free the
// result slots still gets its own victim walk; it waits, and is not refused.
TEST_P(FarVolumeResidencyMotion, BuildEnabledByFreedResultSlotsEvictsOnceCompletionsDrain) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion, Limits());
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast)),
                             Wanted(FarTileParent(kAdmissionWest))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    // Dry flat tiles complete empty: uploading them adds no GPU bytes.
    const std::array completions{Wanted(kAdmissionWest), Wanted(kAdmissionSouth)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(
        state, completions, AdmissionProducer({kAdmissionWest, kAdmissionSouth})));
    std::uint64_t completion_bytes = 0;
    for (const auto& request : completions) {
        ASSERT_EQ(state.Observe(request.identity.key).ready_upload_bytes, 0u);
        completion_bytes += state.Observe(request.identity.key).cpu_bytes;
    }
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free() / 2));
    auto added = WetWanted(kAdmissionEast);
    // Still one byte short after both completions release their CPU charge.
    added.build_headroom_bytes = state.Free() + completion_bytes + 1;
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{added}));
    ASSERT_LT(state.Nearest(kAdmissionEast), state.Nearest(kAdmissionSouthEast));
    const auto* retained = state.owner.Resource(kAdmissionSouthEast);
    const auto producer = AdmissionProducer();
    const auto full = state.Advance(1, 0, producer);
    EXPECT_EQ(full.build_attempts, 0u);
    EXPECT_EQ(full.evicted, 0u);
    const auto partial = state.Advance(1, 1, producer);
    EXPECT_EQ(partial.uploaded, 1u);
    EXPECT_EQ(partial.build_attempts, 0u);
    EXPECT_EQ(partial.rejected, 0u);
    EXPECT_EQ(partial.evicted, 0u);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Wanted);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
    const auto drained = state.Advance(1, 1, producer);
    EXPECT_EQ(drained.uploaded, 1u);
    EXPECT_EQ(drained.build_attempts, 1u);
    EXPECT_EQ(drained.dispatched, 1u);
    EXPECT_EQ(drained.rejected, 0u);
    EXPECT_EQ(drained.evicted, 1u);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Building);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
    for (const auto& request : completions)
        EXPECT_EQ(state.State(request.identity.key), FarVolumeEligibility::Settled);
}

// With one upload attempt, travel moves a larger blocked mesh
// ahead of a smaller first-time upload that fits. The blocked one is skipped
// without an attempt, stays Ready, and is admitted by its victim next frame.
TEST_P(FarVolumeResidencyMotion, BlockedUploadWaitsWithoutAttemptThenTakesItsVictim) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    const std::array added{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer({kAdmissionWest})));
    const auto smaller = state.Observe(kAdmissionWest);
    const auto larger = state.Observe(kAdmissionEast);
    ASSERT_GT(smaller.ready_upload_bytes, 0u);
    ASSERT_LT(smaller.ready_upload_bytes, larger.ready_upload_bytes);
    ASSERT_GE(smaller.cpu_bytes, smaller.ready_upload_bytes);
    ASSERT_GE(state.Observe(kAdmissionSouthEast).gpu_bytes, larger.ready_upload_bytes);
    ASSERT_LT(state.Nearest(kAdmissionEast), state.Nearest(kAdmissionSouthEast));
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    const auto* retained = state.owner.Resource(kAdmissionSouthEast);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free() - smaller.ready_upload_bytes));
    const auto first = state.Advance(0, 1);
    EXPECT_EQ(first.upload_attempts, 1u);
    EXPECT_EQ(first.uploaded, 1u);
    EXPECT_EQ(first.upload_bytes, smaller.ready_upload_bytes);
    EXPECT_EQ(first.rejected, 0u);
    EXPECT_EQ(first.evicted, 0u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
    const auto kept = state.Observe(kAdmissionEast);
    EXPECT_EQ(kept.eligibility, FarVolumeEligibility::Ready);
    EXPECT_EQ(kept.cpu_bytes, larger.cpu_bytes);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
    // Take back what the first upload released, so East still needs the victim.
    FarVolumeMemoryLease refill(*state.pool);
    ASSERT_TRUE(refill.TryCharge(state.Free()));
    const auto second = state.Advance(0, 1);
    EXPECT_EQ(second.upload_attempts, 1u);
    EXPECT_EQ(second.uploaded, 1u);
    EXPECT_EQ(second.rejected, 0u);
    EXPECT_EQ(second.evicted, 1u);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Settled);
    EXPECT_NE(state.owner.Resource(kAdmissionEast), nullptr);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), nullptr);
}

// Victims are released only in the step that starts the build.
// When the frame's one build attempt goes elsewhere, the blocked request keeps
// its victim resident and takes it in the frame that dispatches it.
TEST_P(FarVolumeResidencyMotion, BuildVictimsSurviveUntilTheirBuildIsDispatched) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
    const std::array detail{WetWanted(kAdmissionSouthEast)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    const auto* retained = state.owner.Resource(kAdmissionSouthEast);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free() / 2));
    // Inner is dry and flat: its empty completion changes no later byte count.
    std::array added{Wanted(kAdmissionInner), WetWanted(kAdmissionWest)};
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::span(added).first(1)));
    const auto producer = AdmissionProducer({kAdmissionInner});
    const auto other = state.Advance(1, 0, producer);
    EXPECT_EQ(other.build_attempts, 1u);
    EXPECT_EQ(other.dispatched, 1u);
    ASSERT_NO_FATAL_FAILURE(AwaitAdmissionCompletion(
        state, kAdmissionInner, producer, 0, [](const FarVolumeFrameResult&) {}));
    ASSERT_EQ(state.Observe(kAdmissionInner).ready_upload_bytes, 0u);
    added[1].build_headroom_bytes = state.Free() + state.Observe(kAdmissionInner).cpu_bytes + 1;
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::span(added).last(1)));
    // The attempt exists, but the retained completion is still pending work.
    const auto held = state.Advance(1, 0, producer);
    EXPECT_EQ(held.build_attempts, 0u);
    EXPECT_EQ(held.evicted, 0u);
    EXPECT_EQ(held.rejected, 0u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Wanted);
    EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
    const auto dispatched = state.Advance(1, 1, producer);
    EXPECT_EQ(dispatched.uploaded, 1u);
    EXPECT_EQ(dispatched.build_attempts, 1u);
    EXPECT_EQ(dispatched.dispatched, 1u);
    EXPECT_EQ(dispatched.evicted, 1u);
    EXPECT_EQ(dispatched.rejected, 0u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Building);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
}

// Two blocked uploads are admitted one after the other
// against live charges; each walks the victims that are left, in one frame.
TEST_P(FarVolumeResidencyMotion, SequentialBlockedUploadsEachTakeTheirOwnVictims) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast)),
                             Wanted(FarTileParent(kAdmissionSouthWest))};
    const std::array detail{WetWanted(kAdmissionSouthEast), WetWanted(kAdmissionSouthWest)};
    const std::array added{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
    ASSERT_NO_FATAL_FAILURE(ReadyAdmissionTiles(state, added, AdmissionProducer()));
    const auto west = state.Observe(kAdmissionWest);
    const auto east = state.Observe(kAdmissionEast);
    ASSERT_GT(west.ready_upload_bytes, 0u);
    ASSERT_EQ(west.ready_upload_bytes, east.ready_upload_bytes);
    for (const auto& request : detail)
        ASSERT_GE(state.Observe(request.identity.key).gpu_bytes, east.ready_upload_bytes);
    ASSERT_LT(state.Nearest(kAdmissionEast), state.Nearest(kAdmissionSouthWest));
    ASSERT_LT(state.Nearest(kAdmissionSouthWest), state.Nearest(kAdmissionSouthEast));
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_TRUE(pressure.TryCharge(state.Free()));
    // West goes first by distance. East then fits only if West's released
    // completion covers it; otherwise it takes the remaining victim.
    const bool second_victim = west.cpu_bytes < east.ready_upload_bytes;
    const auto frame = state.Advance(0, 2);
    EXPECT_EQ(frame.upload_attempts, 2u);
    EXPECT_EQ(frame.uploaded, 2u);
    EXPECT_EQ(frame.rejected, 0u);
    EXPECT_EQ(frame.evicted, second_victim ? 2u : 1u);
    EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Settled);
    EXPECT_EQ(state.State(kAdmissionEast), FarVolumeEligibility::Settled);
    EXPECT_EQ(state.State(kAdmissionSouthEast), FarVolumeEligibility::BudgetEvicted);
    EXPECT_EQ(state.State(kAdmissionSouthWest),
              second_victim ? FarVolumeEligibility::BudgetEvicted : FarVolumeEligibility::Settled);
}

// Both estimates fit the starting charge, then the first
// producer keeps bytes charged. The second request is not refused while that
// build is in flight; it stays Wanted and is admitted once the bytes return.
TEST_P(FarVolumeResidencyMotion, BuildBlockedByEarlierProducerChargeStaysWanted) {
    JobSystem jobs;
    jobs.startup(2);
    AdmissionFixture state(jobs, GetParam().motion);
    const std::array parents{Wanted(FarTileParent(kAdmissionEast)),
                             Wanted(FarTileParent(kAdmissionWest))};
    ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
    const auto estimate = state.pool->limit() / 4;
    FarVolumeMemoryLease pressure(*state.pool);
    ASSERT_GT(state.Free(), estimate);
    ASSERT_TRUE(pressure.TryCharge(state.Free() - estimate));
    std::array added{WetWanted(kAdmissionWest), WetWanted(kAdmissionEast)};
    for (auto& request : added)
        request.build_headroom_bytes = estimate;
    ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, added));
    ASSERT_EQ(state.EastFirst(), GetParam().selected == 1);
    FarVolumeMemoryLease snapshot(*state.pool);
    std::size_t produced = 0;
    const FarVolumeAuthorityProducer producer = [&](const auto& request, auto&) {
        if (produced++ == 0) {
            EXPECT_TRUE(snapshot.TryCharge(1));
        }
        return Authority(request, true);
    };
    const auto first = state.Advance(2, 0, producer);
    EXPECT_EQ(first.build_attempts, 1u);
    EXPECT_EQ(first.dispatched, 1u);
    EXPECT_EQ(first.rejected, 0u);
    EXPECT_EQ(first.evicted, 0u);
    EXPECT_EQ(produced, 1u);
    const auto started = state.EastFirst() ? kAdmissionEast : kAdmissionWest;
    const auto blocked = state.EastFirst() ? kAdmissionWest : kAdmissionEast;
    EXPECT_EQ(state.State(started), FarVolumeEligibility::Building);
    EXPECT_EQ(state.State(blocked), FarVolumeEligibility::Wanted);
    // The bytes come back; the same final residency follows for every travel.
    snapshot.Reset();
    pressure.Reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (state.State(kAdmissionWest) != FarVolumeEligibility::Settled ||
           state.State(kAdmissionEast) != FarVolumeEligibility::Settled) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        const auto frame = state.Advance(2, 2, producer);
        EXPECT_EQ(frame.rejected, 0u);
        EXPECT_EQ(frame.evicted, 0u);
        std::this_thread::yield();
    }
    EXPECT_EQ(produced, 2u);
    for (const auto& key : {kAdmissionWest, kAdmissionEast})
        EXPECT_NE(state.owner.Resource(key), nullptr);
}

// Two retained rebuilds, one upload attempt, neither fits. Each
// frame with an attempt resolves one completion; nothing waits on the other.
TEST_P(FarVolumeResidencyMotion, TwoBlockedRebuildsResolveWithOneUploadAttemptPerFrame) {
    JobSystem jobs;
    jobs.startup(2);
    ReplacementFixture state(jobs);
    ASSERT_NO_FATAL_FAILURE(BuildRetainedReplacement(state));
    ASSERT_NO_FATAL_FAILURE(CheckReplacementReady(state));
    FarVolumeMemoryLease pressure(*state.memory.Pool(4));
    ASSERT_NO_FATAL_FAILURE(ChargeReplacementPressure(
        state, pressure, ReplacementScenario::ReplacementHeadroomRefused));
    const auto edge = static_cast<double>(FarTileEdgeMeters(4));
    const double camera_x = 0.4 * edge;
    const double camera_z = 0.5 * edge;
    const auto& motion = GetParam().motion;
    const auto& nearer_key = state.requests[0].identity.key;
    const auto& farther_key = state.requests[1].identity.key;
    ASSERT_LT(FarTileNearestDistance(nearer_key, camera_x, camera_z),
              FarTileNearestDistance(farther_key, camera_x, camera_z));
    ASSERT_EQ(FarTilePriorityDistance(farther_key, camera_x, camera_z, motion) <
                  FarTilePriorityDistance(nearer_key, camera_x, camera_z, motion),
              GetParam().selected == 1);
    const auto first = state.owner.AdvanceFrame(
        camera_x, camera_z, {0, 1, kAdmissionUploadBytes, motion}, {}, Backend(state.calls));
    CheckFrameWork(first);
    EXPECT_EQ(first.upload_attempts, 1u);
    EXPECT_EQ(first.uploaded, 0u);
    EXPECT_EQ(first.rejected, 1u);
    EXPECT_EQ(first.evicted, 0u);
    // The geometrically farther completion is released; its GPU pair stays.
    EXPECT_EQ(Observation(state.owner, farther_key).eligibility,
              FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(Observation(state.owner, farther_key).cpu_bytes, 0u);
    EXPECT_EQ(state.owner.Resource(farther_key), state.retained_farther);
    EXPECT_EQ(Observation(state.owner, nearer_key).eligibility, FarVolumeEligibility::Ready);
    EXPECT_EQ(state.owner.Resource(nearer_key), state.retained_nearer);
    const bool retry_fits = state.farther.cpu_bytes >= state.nearer.ready_upload_bytes;
    const auto second = state.owner.AdvanceFrame(
        camera_x, camera_z, {0, 1, kAdmissionUploadBytes, motion}, {}, Backend(state.calls));
    CheckFrameWork(second);
    EXPECT_EQ(second.upload_attempts, 1u);
    EXPECT_EQ(second.uploaded, retry_fits ? 1u : 0u);
    EXPECT_EQ(second.rejected, retry_fits ? 0u : 1u);
    EXPECT_EQ(second.evicted, 0u);
    EXPECT_EQ(Observation(state.owner, nearer_key).eligibility,
              retry_fits ? FarVolumeEligibility::Settled : FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(Observation(state.owner, nearer_key).cpu_bytes, 0u);
    EXPECT_NE(state.owner.Resource(nearer_key), nullptr);
    const auto idle = state.owner.AdvanceFrame(
        camera_x, camera_z, {0, 1, kAdmissionUploadBytes, motion}, {}, Backend(state.calls));
    EXPECT_EQ(idle.upload_attempts, 0u);
}

INSTANTIATE_TEST_SUITE_P(CameraTravel,
                         FarVolumeResidencyMotion,
                         ::testing::Values(MotionOrder{{}, 0},
                                           MotionOrder{{kFarMotionFullSpeedMps, 0.0, 1.0, 0.0}, 1},
                                           MotionOrder{{-kFarMotionFullSpeedMps, 0.0, -1.0, 0.0},
                                                       0},
                                           MotionOrder{{kFarMotionMinSpeedMps, 0.0, 1.0, 0.0}, 0}));

TEST(FarVolumeResidency, PerTierWorkReconcilesWithFrameTotals) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    const std::array requests{Wanted({1, 0, 0}),
                              Wanted({2, 0, 0}),
                              Wanted({3, 0, 0}),
                              Wanted({4, 0, 0}),
                              Wanted({5, 0, 0})};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    const FarVolumeAuthorityProducer producer = [](const auto& request, auto&) {
        return Authority(request, request.identity.key.tier == 1);
    };
    const auto dispatched = owner.AdvanceFrame(0, 0, {5, 0, 0}, producer, {});
    CheckFrameWork(dispatched);
    ASSERT_EQ(dispatched.build_attempts, 5u);
    ASSERT_EQ(dispatched.dispatched, 5u);
    EXPECT_EQ(dispatched.completed, 0u);
    std::array<std::size_t, kFarTierCount> completions{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        const auto frame = owner.AdvanceFrame(0, 0, {}, {}, {});
        CheckFrameWork(frame);
        for (std::size_t i = 0; i < completions.size(); ++i)
            completions[i] += frame.tiers[i].completed;
        if (std::all_of(
                completions.begin(), completions.end(), [](auto count) { return count == 1; }))
            break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    for (std::size_t i = 0; i < completions.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(dispatched.tiers[i].build_attempts, 1u);
        EXPECT_EQ(dispatched.tiers[i].dispatched, 1u);
        ASSERT_EQ(completions[i], 1u);
        ASSERT_EQ(Observation(owner, requests[i].identity.key).eligibility,
                  FarVolumeEligibility::Ready);
    }
    const auto deferred = owner.AdvanceFrame(0, 0, {}, {}, {});
    CheckFrameWork(deferred);
    EXPECT_EQ(deferred.completed, 0u);
    EXPECT_EQ(deferred.upload_attempts, 0u);
    std::size_t calls = 0;
    const auto uploaded = owner.AdvanceFrame(0, 0, {0, 5, 32ULL * 1024 * 1024}, {}, Backend(calls));
    CheckFrameWork(uploaded);
    EXPECT_EQ(uploaded.uploaded, 5u);
    EXPECT_EQ(calls, 1u); // Four Empty results settle without backend allocation.
    EXPECT_GT(uploaded.tiers[0].successful_upload_bytes, 0u);
    for (std::size_t i = 0; i < uploaded.tiers.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(uploaded.tiers[i].upload_attempts, 1u);
        EXPECT_EQ(uploaded.tiers[i].uploaded, 1u);
        EXPECT_EQ(uploaded.tiers[i].upload_bytes, uploaded.tiers[i].successful_upload_bytes);
        if (i != 0) {
            EXPECT_EQ(uploaded.tiers[i].upload_bytes, 0u);
        }
    }
    ASSERT_TRUE(owner.ReplaceWanted({}));
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    const auto refused = owner.AdvanceFrame(0, 0, {5, 0, 0}, {}, {});
    CheckFrameWork(refused);
    EXPECT_EQ(refused.rejected, 5u);
    for (const auto& tier : refused.tiers) {
        EXPECT_EQ(tier.build_attempts, 1u);
        EXPECT_EQ(tier.dispatched, 0u);
        EXPECT_EQ(tier.rejected, 1u);
    }
    CheckFrameWork(owner.AdvanceFrame(0, 0, {5, 5, 32ULL * 1024 * 1024}, {}, {}));
}

TEST(FarVolumeResidency, CombinedWetUploadDebitsAndCurrentArrivalRestoresAfterWaterFailure) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    auto limits = Limits();
    limits.queues[0].result_slots = 4;
    FarVolumeResidency owner(jobs, memory, limits);
    std::array requests{Wanted({2, -1, -1}),
                        Wanted({1, -2, -2}),
                        Wanted({1, -1, -2}),
                        Wanted({1, -2, -1}),
                        Wanted({1, -1, -1})};
    for (auto& request : requests) {
        request.water = std::make_shared<const FarWorldConstantWaterObservation>(42, true, 0.0f);
        request.water_bound = FarWorldWaterBound{false, 0, 0};
    }
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    ASSERT_TRUE(WaitReady(owner, requests, Producer()));
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    const auto before = Observation(owner, requests[0].identity.key);
    auto frame = owner.AdvanceFrame(0, 0, {0, 1, before.ready_upload_bytes}, Producer(), backend);
    EXPECT_EQ(frame.upload_bytes, before.ready_upload_bytes);
    EXPECT_EQ(frame.successful_upload_bytes, frame.upload_bytes);
    EXPECT_EQ(frame.upload_attempts, 1u);
    EXPECT_FALSE(owner.CoarseMayYield(requests[0].identity.key));
    owner.AdvanceFrame(0, 0, {0, 5, 32ULL * 1024 * 1024}, Producer(), backend);
    ASSERT_TRUE(owner.CoarseMayYield(requests[0].identity.key));
    EXPECT_EQ(owner.Snapshot()[0].water_wet_tiles, 4u);
    EXPECT_EQ(owner.Snapshot()[0].retained_water_indices, 4u * 98304);
    const auto collect = [](void* opaque, const FarVolumeDrawRecord& record) {
        auto& records = *static_cast<std::vector<FarVolumeDrawRecord>*>(opaque);
        records.push_back(record);
    };
    // A missing fine child invalidates the complete terrain/water certificate.
    ASSERT_TRUE(owner.ReplaceWanted(std::span(requests).first(4)));
    owner.AdvanceFrame(0, 0, {}, {}, {});
    std::vector<FarVolumeDrawRecord> draws;
    owner.VisitDraws(collect, &draws);
    ASSERT_FALSE(draws.empty());
    EXPECT_EQ(draws.front().identity.key, requests[0].identity.key);
    EXPECT_FALSE(draws.front().arrival.eligible);
    EXPECT_EQ(draws.front().water_indices, 98304u);
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    ASSERT_TRUE(WaitReady(owner, std::span(requests).last(1), Producer()));
    owner.AdvanceFrame(0, 0, {0, 1, 32ULL * 1024 * 1024}, Producer(), backend);
    ASSERT_TRUE(owner.CoarseMayYield(requests[0].identity.key));
    const auto failed_key = requests[1].identity.key;
    const auto* old = owner.Resource(failed_key);
    ASSERT_NE(old, nullptr);
    ++requests[1].identity.bake_generation;
    requests[1].water.reset();
    requests[1].water_bound.reset();
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    EXPECT_FALSE(owner.CoarseMayYield(requests[0].identity.key));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        owner.AdvanceFrame(0, 0, {5, 5, 32ULL * 1024 * 1024}, Producer(), backend);
        if (Observation(owner, failed_key).eligibility == FarVolumeEligibility::RequestRejected)
            break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    EXPECT_EQ(Observation(owner, failed_key).eligibility, FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(owner.Resource(failed_key), old);
    EXPECT_FALSE(IsFarTileCovering(Observation(owner, failed_key).coverage));
    EXPECT_FALSE(owner.CoarseMayYield(requests[0].identity.key));
    draws.clear();
    owner.VisitDraws(collect, &draws);
    ASSERT_FALSE(draws.empty());
    EXPECT_EQ(draws.front().identity.key, requests[0].identity.key);
    EXPECT_FALSE(draws.front().arrival.eligible);
    EXPECT_EQ(draws.front().water_indices, 98304u);
    jobs.shutdown();
}

TEST(FarVolumeResidency, ConstructorRefusalRollsBackAllTierCharges) {
    JobSystem jobs;
    auto budgets = Budgets();
    budgets.bytes[2] = 1;
    FarVolumeTierMemory memory(budgets);
    EXPECT_THROW(FarVolumeResidency const owner(jobs, memory, Limits()), std::bad_alloc);
    for (std::size_t i = 1; i <= kFarTierCount; ++i) {
        ASSERT_TRUE(memory.Pool(i));
        EXPECT_EQ(memory.Pool(i)->used(), 0u);
    }
}

TEST(FarVolumeResidency, ManifestValidationIsTransactionalAndSpanMonotone) {
    JobSystem jobs;
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    auto request = Wanted({5, -1, 0});
    request.intent.extra_span = FarVolumeCoverageSpan{-512, 512};
    const std::array first{request};
    ASSERT_TRUE(owner.ReplaceWanted(first));
    auto invalid = request;
    ASSERT_TRUE(invalid.intent.extra_span);
    if (!invalid.intent.extra_span)
        return;
    invalid.intent.extra_span->max_y += 256;
    EXPECT_FALSE(owner.ReplaceWanted(std::array{invalid}));
    EXPECT_EQ(Observation(owner, request.identity.key).desired, request.identity);
    ++invalid.identity.span_generation;
    ASSERT_TRUE(owner.ReplaceWanted(std::array{invalid}));
    auto shrink = invalid;
    ++shrink.identity.span_generation;
    ASSERT_TRUE(shrink.intent.extra_span);
    if (!shrink.intent.extra_span)
        return;
    shrink.intent.extra_span->min_y = 0;
    EXPECT_FALSE(owner.ReplaceWanted(std::array{shrink}));
    EXPECT_FALSE(owner.ReplaceWanted(std::array{invalid, invalid}));
    auto bad_key = invalid;
    bad_key.identity.key.tier = 0;
    EXPECT_FALSE(owner.ReplaceWanted(std::array{bad_key}));
    EXPECT_EQ(Observation(owner, request.identity.key).desired, invalid.identity);
    ++shrink.identity.world_epoch;
    EXPECT_TRUE(owner.ReplaceWanted(std::array{shrink}));
}

TEST(FarVolumeResidency, OneGlobalDispatchBudgetAndNoFrameRetryAfterFailure) {
    JobSystem stopped;
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(stopped, memory, Limits());
    const std::array requests{Wanted({1, 0, 0}), Wanted({4, 0, 0}), Wanted({5, 0, 0})};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    std::vector<FarTileKey> called;
    FarVolumeAuthorityProducer const producer = [&called](const auto& request, auto&) {
        called.push_back(request.identity.key);
        return Authority(request);
    };
    std::size_t completed = 0;
    for (int i = 0; i < 5; ++i) {
        const auto frame = owner.AdvanceFrame(0, 0, {1, 0, 0}, producer, {});
        CheckFrameWork(frame);
        completed += frame.completed;
        EXPECT_LE(frame.dispatched, 1u);
    }
    EXPECT_EQ(completed, 3u); // Dispatch-rejected results are completions too.
    ASSERT_EQ(called.size(), 3u);
    EXPECT_EQ(called[0].tier, 5);
    EXPECT_EQ(called[1].tier, 4);
    EXPECT_EQ(called[2].tier, 1);
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    owner.AdvanceFrame(0, 0, {3, 0, 0}, producer, {});
    EXPECT_EQ(called.size(), 3u);
    for (const auto& request : requests)
        EXPECT_EQ(Observation(owner, request.identity.key).eligibility,
                  FarVolumeEligibility::RequestRejected);
}

TEST(FarVolumeResidency, ProducerRefusalLatchesUntilMeaningfulRequestOrWantedChange) {
    JobSystem jobs;
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    auto request = Wanted({5, 0, 0});
    ASSERT_TRUE(owner.ReplaceWanted(std::array{request}));
    std::size_t calls = 0;
    FarVolumeAuthorityProducer const failed = [&calls](const auto&,
                                                       auto&) -> std::optional<FarVolumeAuthority> {
        ++calls;
        return {};
    };
    EXPECT_TRUE(owner.AdvanceFrame(0, 0, {1, 0, 0}, failed, {}).horizon_refused);
    for (int i = 0; i < 5; ++i)
        owner.AdvanceFrame(0, 0, {1, 0, 0}, failed, {});
    EXPECT_EQ(calls, 1u);
    ++request.identity.span_generation;
    request.intent.extra_span = FarVolumeCoverageSpan{-512, 256};
    ASSERT_TRUE(owner.ReplaceWanted(std::array{request}));
    owner.AdvanceFrame(0, 0, {1, 0, 0}, failed, {});
    EXPECT_EQ(calls, 2u);
    ASSERT_TRUE(owner.ReplaceWanted(std::array{request, Wanted({5, 1, 0})}));
    owner.AdvanceFrame(0, 0, {1, 0, 0}, failed, {});
    EXPECT_EQ(calls, 3u);
    owner.AdvanceFrame(0, 0, {1, 0, 0}, failed, {});
    EXPECT_EQ(calls, 4u); // failed producer still consumes a frame attempt
}

TEST(FarVolumeResidency, ActualUploadBytesCapDefersReadyAndPreservesOldGpuOnFailure) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    auto requests = std::array{Wanted({5, 0, 0}), Wanted({5, 1, 0})};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    ASSERT_TRUE(WaitReady(owner, requests, Producer(true)));
    const auto bytes = Observation(owner, requests[0].identity.key).ready_upload_bytes;
    ASSERT_GT(bytes, 0u);
    EXPECT_EQ(Observation(owner, requests[1].identity.key).ready_upload_bytes, bytes);
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    const auto uploaded = owner.AdvanceFrame(0, 0, {0, 2, bytes}, {}, backend);
    EXPECT_EQ(uploaded.uploaded, 1u);
    EXPECT_EQ(uploaded.upload_bytes, bytes);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(Observation(owner, requests[1].identity.key).eligibility,
              FarVolumeEligibility::Ready);
    ASSERT_TRUE(owner.Resource(requests[0].identity.key));
    const auto* previous = owner.Resource(requests[0].identity.key);
    ++requests[0].identity.content_hash;
    requests[0].water = std::make_shared<const FarWorldConstantWaterObservation>(
        requests[0].identity.content_hash, false, 0.0f);
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    // Other Ready result is retained but cannot consume this build's dispatch.
    const std::array changed{requests[0]};
    ASSERT_TRUE(WaitReady(owner, changed, Producer(true)));
    FarVolumeUploadBackend failing = [](const auto&) -> std::unique_ptr<FarVolumeGpuAllocation> {
        throw std::runtime_error("partial backend failure");
    };
    std::size_t failed_calls = 0;
    FarVolumeUploadBackend const counted_failure = [&](const auto& mesh) {
        ++failed_calls;
        return failing(mesh);
    };
    const auto failure = owner.AdvanceFrame(0, 0, {0, 2, bytes}, {}, counted_failure);
    CheckFrameWork(failure);
    EXPECT_EQ(failure.tiers[4].upload_attempts, 1u);
    EXPECT_EQ(failure.tiers[4].upload_bytes, bytes);
    EXPECT_EQ(failure.tiers[4].successful_upload_bytes, 0u);
    EXPECT_TRUE(failure.horizon_refused);
    EXPECT_EQ(failure.upload_bytes, bytes);
    EXPECT_EQ(failure.successful_upload_bytes, 0u);
    EXPECT_EQ(failed_calls, 1u);
    EXPECT_EQ(Observation(owner, requests[1].identity.key).eligibility,
              FarVolumeEligibility::Ready);
    EXPECT_EQ(owner.Resource(requests[0].identity.key), previous);
    const auto rejected = Observation(owner, requests[0].identity.key);
    EXPECT_EQ(rejected.eligibility, FarVolumeEligibility::RequestRejected);
    EXPECT_EQ(rejected.gpu_bytes, bytes);
    EXPECT_FALSE(rejected.coverage.current);
    const auto state = owner.Snapshot();
    EXPECT_EQ(state[4].wanted, 2u);
    EXPECT_EQ(state[4].request_rejected, 1u);
    EXPECT_EQ(state[4].ready, 1u);
    EXPECT_EQ(state[4].uploaded_pairs, 1u);
    EXPECT_EQ(state[4].covering, 0u);
    EXPECT_EQ(state[4].retained_gpu_bytes, bytes);
    EXPECT_EQ(state[4].memory.bytes_gpu, bytes);
    EXPECT_GT(state[4].memory.bytes_total, bytes);
    owner.CancelAndDrain();
    EXPECT_FALSE(owner.Observe(requests[0].identity.key));
    ASSERT_TRUE(memory.Pool(5));
    // Only fixed owner/queue controls survive explicit drain, until destruction.
    const auto stats = memory.Stats(5);
    ASSERT_TRUE(stats);
    if (!stats)
        return;
    EXPECT_EQ(stats->bytes_gpu, 0u);
}

TEST(FarVolumeResidency, FourCurrentEmptyChildrenPermitClippedArrivalEachFrame) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    auto requests = std::array{Wanted({5, 0, 0}),
                               Wanted({4, 0, 0}),
                               Wanted({4, 1, 0}),
                               Wanted({4, 0, 1}),
                               Wanted({4, 1, 1})};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    EXPECT_FALSE(owner.CoarseMayYield({5, 0, 0}));
    // Per-tier held-result slots are bounded at two, so upload while building.
    FarVolumeAuthorityProducer const producer = [](const auto& request, auto&) {
        return Authority(request, request.identity.key.tier == 5);
    };
    std::size_t backend_calls = 0;
    const auto backend = Backend(backend_calls);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        owner.AdvanceFrame(0, 0, {5, 5, 4ULL * 1024 * 1024}, producer, backend);
        if (owner.CoarseMayYield({5, 0, 0}) &&
            IsFarTileCovering(Observation(owner, requests[0].identity.key).coverage))
            break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(owner.CoarseMayYield({5, 0, 0}));
    ASSERT_TRUE(IsFarTileCovering(Observation(owner, requests[0].identity.key).coverage));
    const auto settled = owner.Snapshot();
    EXPECT_EQ(settled[3].empty_pairs, 4u);
    EXPECT_EQ(settled[3].covering, 4u);
    EXPECT_EQ(settled[4].uploaded_pairs, 1u);
    EXPECT_GT(settled[4].retained_gpu_bytes, 0u);
    EXPECT_EQ(backend_calls, 1u);
    std::vector<FarVolumeDrawRecord> records;
    const auto collect = [](void* context, const FarVolumeDrawRecord& record) {
        static_cast<std::vector<FarVolumeDrawRecord>*>(context)->push_back(record);
    };
    ASSERT_EQ(owner.VisitDraws(collect, &records), 1u);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_TRUE(records[0].arrival.eligible);
    EXPECT_EQ(records[0].arrival.finer_outer_radius_meters, 8320);
    for (std::size_t i = 0; i < records[0].arrival.children.size(); ++i) {
        const auto& span = records[0].arrival.children[i];
        EXPECT_LT(span.min_y, span.max_y);
        EXPECT_TRUE(FarWorldArrivalReplaces(
            records[0].arrival,
            8192,
            {10, static_cast<float>(span.min_y - records[0].origin_meters.y), 10},
            records[0].origin_meters.y,
            10,
            10));
    }
    // The coarse far corner is outside the finer clip, even with four Empty children.
    EXPECT_FALSE(FarWorldArrivalReplaces(records[0].arrival, 8192, {8191, 0, 8191}, 0, 8191, 8191));
    records.clear();
    EXPECT_FALSE(owner.CoarseMayYield({4, 0, 0}));
    ++requests[4].identity.span_generation;
    requests[4].intent.extra_span = FarVolumeCoverageSpan{-512, 256};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    EXPECT_FALSE(owner.CoarseMayYield({5, 0, 0}));
    EXPECT_FALSE(Observation(owner, requests[4].identity.key).coverage.current);
    const auto stale = owner.Snapshot();
    EXPECT_EQ(stale[3].empty_pairs, 4u);
    EXPECT_EQ(stale[3].covering, 3u);
    ASSERT_EQ(owner.VisitDraws(collect, &records), 1u);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_FALSE(records[0].arrival.eligible);
    EXPECT_EQ(records[0].identity, requests[0].identity);
    EXPECT_EQ(records[0].resource, owner.Resource(requests[0].identity.key));
    EXPECT_EQ(records[0].horizontal_outer_clip_meters, 16384);
    EXPECT_EQ(records[0].view_ray_bias_meters, 32);
    EXPECT_EQ(records[0].origin_meters, (FarVolumePosition{0, records[0].request.span.min_y, 0}));
    EXPECT_THROW(owner.VisitDraws(
                     [](void* context, const auto&) {
                         auto& runtime = *static_cast<FarVolumeResidency*>(context);
                         runtime.CancelAndDrain();
                     },
                     &owner),
                 std::logic_error);
    EXPECT_EQ(owner.VisitDraws(collect, &records), 1u); // exception guard unwound
    ASSERT_TRUE(owner.ReplaceWanted(std::span(requests).first(4)));
    EXPECT_FALSE(owner.CoarseMayYield({5, 0, 0}));
}

TEST(FarVolumeResidency, PendingResultSlotDoesNotReproduceAuthorityEachFrame) {
    JobSystem stopped;
    FarVolumeTierMemory memory(Budgets());
    auto limits = Limits();
    limits.queues[4].result_slots = 1;
    FarVolumeResidency owner(stopped, memory, limits);
    const std::array requests{Wanted({5, 0, 0}), Wanted({5, 1, 0})};
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    std::size_t calls = 0;
    FarVolumeAuthorityProducer const producer = [&calls](const auto& request, auto&) {
        ++calls;
        return Authority(request);
    };
    const auto first = owner.AdvanceFrame(0, 0, {2, 0, 0}, producer, {});
    EXPECT_EQ(first.dispatched, 1u);
    EXPECT_EQ(first.build_attempts, 1u);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(Observation(owner, requests[1].identity.key).eligibility,
              FarVolumeEligibility::Wanted);
    for (int i = 0; i < 3; ++i)
        owner.AdvanceFrame(0, 0, {2, 0, 0}, producer, {});
    EXPECT_EQ(calls, 2u);
    EXPECT_EQ(Observation(owner, requests[1].identity.key).eligibility,
              FarVolumeEligibility::RequestRejected);
}

TEST(FarVolumeResidency, DeferredUploadReservesResultSlotBeforeBuildAdmission) {
    JobSystem jobs;
    jobs.startup(1);
    FarVolumeTierMemory memory(Budgets());
    auto limits = Limits();
    limits.queues[4].result_slots = 1;
    FarVolumeResidency owner(jobs, memory, limits);
    std::array requests{Wanted({5, 0, 0}), Wanted({5, 1, 0})};
    auto* pool = memory.Pool(5);
    requests[1].build_headroom_bytes = pool->limit() / 2;
    ASSERT_TRUE(owner.ReplaceWanted(requests));
    const auto producer = Producer(true);
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, producer, {}).dispatched, 1u);
    ASSERT_TRUE(WaitReady(owner, std::span(requests).first(1), producer, 0));
    const auto ready = Observation(owner, requests[0].identity.key);
    ASSERT_GT(ready.ready_upload_bytes, 0u);
    const auto waiting = owner.AdvanceFrame(0, 0, {2, 0, 0}, producer, {});
    ASSERT_EQ(waiting.dispatched, 0u);
    CheckFrameWork(waiting);
    EXPECT_EQ(waiting.tiers[4].build_attempts, 0u);
    EXPECT_EQ(waiting.build_attempts, 0u);
    EXPECT_EQ(waiting.rejected, 0u);
    ASSERT_LE(ready.ready_upload_bytes, pool->limit() - pool->used());
    FarVolumeMemoryLease pressure(*pool);
    ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used() - ready.ready_upload_bytes));
    for (int frame = 0; frame < 3; ++frame) {
        const auto deferred = owner.AdvanceFrame(0, 0, {2, 0, 0}, producer, {});
        CheckFrameWork(deferred);
        EXPECT_EQ(deferred.tiers[4].build_attempts, 0u);
        EXPECT_EQ(deferred.dispatched, 0u);
        EXPECT_EQ(deferred.build_attempts, 0u);
        EXPECT_EQ(deferred.rejected, 0u);
        EXPECT_EQ(deferred.evicted, 0u);
        EXPECT_EQ(Observation(owner, requests[0].identity.key).cpu_bytes, ready.cpu_bytes);
        EXPECT_EQ(Observation(owner, requests[1].identity.key).eligibility,
                  FarVolumeEligibility::Wanted);
    }
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {0, 1, ready.ready_upload_bytes}, {}, backend).uploaded, 1u);
    pressure.Reset();
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, producer, {}).dispatched, 1u);
    ASSERT_TRUE(WaitReady(owner, std::span(requests).last(1), producer, 0));
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 32ULL * 1024 * 1024}, {}, backend).uploaded, 1u);
    EXPECT_EQ(calls, 2u);
    for (const auto& request : requests)
        EXPECT_TRUE(IsFarTileCovering(Observation(owner, request.identity.key).coverage));
    owner.CancelAndDrain();
    const auto drained = owner.Snapshot()[4];
    EXPECT_EQ(drained.wanted, 0u);
    EXPECT_EQ(drained.building, 0u);
    EXPECT_EQ(drained.ready_cpu_bytes, 0u);
}

TEST(FarVolumeResidency, ProspectiveEvictionRequiresCurrentUnderlayAndKeepsKeyLatch) {
    JobSystem jobs;
    jobs.startup(2);
    FarVolumeTierMemory memory(Budgets());
    FarVolumeResidency owner(jobs, memory, Limits());
    const auto parent = Wanted({5, 0, 0});
    const auto near = Wanted({4, 0, 0});
    auto far = Wanted({4, 1, 0});
    const std::array initial{parent, near, far};
    FarVolumeAuthorityProducer const producer = [](const auto& request, auto&) {
        return Authority(request, request.identity.key.tier == 4);
    };
    ASSERT_TRUE(owner.ReplaceWanted(initial));
    ASSERT_TRUE(WaitReady(owner, initial, producer));
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 3, 8ULL * 1024 * 1024}, {}, backend).uploaded, 3u);
    ASSERT_TRUE(owner.Resource(near.identity.key));
    ASSERT_TRUE(owner.Resource(far.identity.key));
    const auto* near_gpu = owner.Resource(near.identity.key);
    auto* pool = memory.Pool(4);
    ASSERT_TRUE(pool);
    auto added = Wanted({4, 0, -1});
    added.build_headroom_bytes = pool->limit() - pool->used() + 1;
    auto wanted = std::array{parent, near, far, added};
    ASSERT_TRUE(owner.ReplaceWanted(wanted));
    const auto pressure = owner.AdvanceFrame(0, 0, {1, 0, 0}, producer, {});
    CheckFrameWork(pressure);
    EXPECT_EQ(pressure.tiers[3].evicted, 1u);
    EXPECT_EQ(pressure.evicted, 1u);
    EXPECT_FALSE(owner.Resource(far.identity.key));
    EXPECT_EQ(owner.Resource(near.identity.key), near_gpu);
    EXPECT_EQ(Observation(owner, far.identity.key).eligibility,
              FarVolumeEligibility::BudgetEvicted);
    // A new real content identity does not defeat the accepted key-scoped latch.
    ++wanted[2].identity.content_hash;
    wanted[2].water = std::make_shared<const FarWorldConstantWaterObservation>(
        wanted[2].identity.content_hash, false, 0.0f);
    ASSERT_TRUE(owner.ReplaceWanted(wanted));
    EXPECT_EQ(Observation(owner, far.identity.key).eligibility,
              FarVolumeEligibility::BudgetEvicted);
    owner.CancelAndDrain();

    // Without a covering parent, prospective pressure preserves both fine pairs.
    const std::array fine_only{near, far};
    ASSERT_TRUE(owner.ReplaceWanted(fine_only));
    ASSERT_TRUE(WaitReady(owner, fine_only, producer));
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 2, 8ULL * 1024 * 1024}, {}, backend).uploaded, 2u);
    const auto* saved_near = owner.Resource(near.identity.key);
    const auto* saved_far = owner.Resource(far.identity.key);
    added.build_headroom_bytes = pool->limit() - pool->used() + 1;
    ASSERT_TRUE(owner.ReplaceWanted(std::array{near, far, added}));
    const auto refused = owner.AdvanceFrame(0, 0, {1, 0, 0}, producer, {});
    CheckFrameWork(refused);
    EXPECT_EQ(refused.tiers[3].rejected, 1u);
    EXPECT_EQ(refused.evicted, 0u);
    EXPECT_EQ(refused.rejected, 1u);
    EXPECT_EQ(owner.Resource(near.identity.key), saved_near);
    EXPECT_EQ(owner.Resource(far.identity.key), saved_far);
}

TEST(FarVolumeResidency, V2ArrivalMetadataRetainsOriginAndNegativeRadiusCorners) {
    for (const std::int64_t coordinate : {0, -1}) {
        JobSystem jobs;
        jobs.startup(2);
        FarVolumeTierMemory memory(Budgets());
        FarVolumeResidency owner(jobs, memory, Limits());
        auto requests = std::array{Wanted({2, coordinate, coordinate}),
                                   Wanted({1, coordinate * 2, coordinate * 2}),
                                   Wanted({1, coordinate * 2 + 1, coordinate * 2}),
                                   Wanted({1, coordinate * 2, coordinate * 2 + 1}),
                                   Wanted({1, coordinate * 2 + 1, coordinate * 2 + 1})};
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        FarVolumeAuthorityProducer const producer = [](const auto& request, auto&) {
            return Authority(request, request.identity.key.tier == 2);
        };
        std::size_t calls = 0;
        const auto backend = Backend(calls);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        do {
            owner.AdvanceFrame(0, 0, {5, 5, 4ULL * 1024 * 1024}, producer, backend);
            if (owner.CoarseMayYield(requests[0].identity.key) &&
                IsFarTileCovering(Observation(owner, requests[0].identity.key).coverage))
                break;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        ASSERT_TRUE(owner.CoarseMayYield(requests[0].identity.key));
        FarWorldArrival arrival;
        const auto inspect = [](void* context, const FarVolumeDrawRecord& record) {
            *static_cast<FarWorldArrival*>(context) = record.arrival;
        };
        ASSERT_EQ(owner.VisitDraws(inspect, &arrival), 1u);
        ASSERT_TRUE(arrival.eligible);
        EXPECT_EQ(arrival.finer_outer_radius_meters, 1040);
        const double corner = coordinate == 0 ? 1023 : -1023;
        EXPECT_FALSE(FarWorldArrivalReplaces(arrival, 1024, {1, 0, 1}, 0, corner, corner));
        // Partial manifest immediately disables arrival, including Empty coverage.
        ASSERT_TRUE(owner.ReplaceWanted(std::span(requests).first(4)));
        ASSERT_EQ(owner.VisitDraws(inspect, &arrival), 1u);
        EXPECT_FALSE(arrival.eligible);
        owner.AdvanceFrame(0, 0, {}, {}, {});
        ASSERT_EQ(owner.VisitDraws(inspect, &arrival), 1u);
        EXPECT_FALSE(arrival.eligible); // next-frame fallback restoration
    }
}

TEST(FarVolumeResidency, FailedAndBudgetEvictedChildrenRestoreArrivalFallbackNextFrame) {
    for (const bool evict : {false, true}) {
        JobSystem jobs;
        jobs.startup(2);
        FarVolumeTierMemory memory(Budgets());
        FarVolumeResidency owner(jobs, memory, Limits());
        auto requests = std::array{Wanted({2, 0, 0}),
                                   Wanted({1, 0, 0}),
                                   Wanted({1, 1, 0}),
                                   Wanted({1, 0, 1}),
                                   Wanted({1, 1, 1})};
        for (auto& request : requests) {
            request.water =
                std::make_shared<const FarWorldConstantWaterObservation>(42, true, 0.0f);
            request.water_bound = FarWorldWaterBound{false, 0, 0};
        }
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        std::size_t calls = 0;
        const auto backend = Backend(calls);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        do {
            owner.AdvanceFrame(0, 0, {5, 5, 8ULL * 1024 * 1024}, Producer(true), backend);
            if (owner.CoarseMayYield({2, 0, 0}) &&
                IsFarTileCovering(Observation(owner, requests[0].identity.key).coverage))
                break;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        ASSERT_TRUE(owner.CoarseMayYield({2, 0, 0}));
        if (evict) {
            auto pressure = Wanted({1, 2, 0});
            const auto* pool = memory.Pool(1);
            ASSERT_NE(pool, nullptr);
            pressure.build_headroom_bytes = pool->limit() - pool->used() + 1;
            const std::array pressured{
                requests[0], requests[1], requests[2], requests[3], requests[4], pressure};
            ASSERT_TRUE(owner.ReplaceWanted(pressured));
            const auto edge = static_cast<double>(FarTileEdgeMeters(1));
            EXPECT_GE(owner.AdvanceFrame(2.0 * edge, 0, {1, 0, 0}, Producer(true), {}).evicted, 1u);
        } else {
            const auto* retained = owner.Resource(requests[4].identity.key);
            ASSERT_NE(retained, nullptr);
            ++requests[4].identity.content_hash;
            requests[4].water = std::make_shared<const FarWorldConstantWaterObservation>(
                requests[4].identity.content_hash, true, 0.0f);
            ASSERT_TRUE(owner.ReplaceWanted(requests));
            ASSERT_TRUE(WaitReady(owner, std::span(requests).last(1), Producer(true)));
            FarVolumeUploadBackend const failure =
                [](const auto&) -> std::unique_ptr<FarVolumeGpuAllocation> {
                return {};
            };
            const auto combined_bytes =
                Observation(owner, requests[4].identity.key).ready_upload_bytes;
            const auto failed = owner.AdvanceFrame(0, 0, {0, 1, 8ULL * 1024 * 1024}, {}, failure);
            EXPECT_EQ(failed.uploaded, 0u);
            EXPECT_EQ(failed.upload_attempts, 1u);
            EXPECT_EQ(failed.upload_bytes, combined_bytes);
            EXPECT_EQ(failed.successful_upload_bytes, 0u);
            EXPECT_EQ(owner.Resource(requests[4].identity.key), retained);
        }
        owner.AdvanceFrame(0, 0, {}, {}, {});
        EXPECT_FALSE(owner.CoarseMayYield({2, 0, 0}));
        bool parent_drawn = false;
        const auto inspect = [](void* opaque, const FarVolumeDrawRecord& record) {
            if (record.identity.key.tier == 2) {
                *static_cast<bool*>(opaque) = true;
                EXPECT_FALSE(record.arrival.eligible);
                EXPECT_GT(record.terrain_indices, 0u);
                EXPECT_EQ(record.water_indices, 98304u);
            }
        };
        EXPECT_GE(owner.VisitDraws(inspect, &parent_drawn), 1u);
        EXPECT_TRUE(parent_drawn);
    }
}

namespace {
// Blocks an actual worker scratch allocation after its admission, while the
// queue retains immutable inputs. Owner-thread staging is never blocked.
class HandoffWorkerGate final : public std::pmr::memory_resource {
public:
    void Arm() {
        armed_ = true;
    }
    void RefuseNextAllocation(bool value) {
        refuse_ = value;
    }
    bool Entered() const {
        return entered_.try_wait();
    }
    void Release() {
        if (!release_.try_wait())
            release_.count_down();
    }

private:
    std::atomic<bool> armed_{false};
    std::atomic<bool> refuse_{false};
    std::latch entered_{1}, release_{1};
    const std::thread::id owner_ = std::this_thread::get_id();
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (std::this_thread::get_id() != owner_ && armed_.exchange(false)) {
            entered_.count_down();
            release_.wait();
        }
        if (std::this_thread::get_id() != owner_ && refuse_.exchange(false))
            throw std::bad_alloc();
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};
class HandoffGateRelease {
public:
    explicit HandoffGateRelease(HandoffWorkerGate& gate)
        : gate_(gate) {}
    ~HandoffGateRelease() {
        gate_.Release();
    }

private:
    HandoffWorkerGate& gate_;
};
bool HandoffWait(const std::function<bool()>& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        if (predicate())
            return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
TEST_P(FarVolumeResidencyMotion, CancelledWorkerDefersReplacementBudgetLatchUntilReaped) {
    JobSystem jobs;
    jobs.startup(1);
    for (const bool returning_key : {false, true}) {
        for (const bool covered : {false, true}) {
            SCOPED_TRACE(returning_key);
            SCOPED_TRACE(covered);
            HandoffWorkerGate gate;
            AdmissionFixture state(jobs, GetParam().motion, AdmissionLimits(), &gate);
            HandoffGateRelease const release{gate};
            if (covered) {
                const std::array parents{Wanted(FarTileParent(kAdmissionSouthEast))};
                const std::array detail{WetWanted(kAdmissionSouthEast)};
                ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, parents, AdmissionProducer()));
                ASSERT_NO_FATAL_FAILURE(SettleAdmissionTiles(state, detail, AdmissionProducer()));
            }
            const auto* retained = state.owner.Resource(kAdmissionSouthEast);
            const auto lending_bytes = retained ? retained->bytes() : 0;
            auto request = WetWanted(kAdmissionWest);
            ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
            gate.Arm();
            ASSERT_EQ(state.Advance(1, 0, AdmissionProducer()).dispatched, 1u);
            ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
            ASSERT_GT(state.Free(), 0u);
            if (returning_key) {
                state.wanted.pop_back();
                ASSERT_TRUE(state.owner.ReplaceWanted(state.wanted));
            } else {
                ++request.identity.content_hash;
                request.water = std::make_shared<const FarWorldConstantWaterObservation>(
                    request.identity.content_hash, true, 0.0f);
                state.wanted.pop_back();
            }
            request.build_headroom_bytes = state.Free() + 1;
            ASSERT_NO_FATAL_FAILURE(AddAdmissionTiles(state, std::array{request}));
            const auto used = state.pool->used();
            const FarVolumeAuthorityProducer replacement =
                [&](const auto& wanted, auto& pool) -> std::optional<FarVolumeAuthority> {
                auto authority = Authority(wanted);
                if (covered) {
                    auto payload = std::make_shared<FarVolumeMemoryLease>(pool);
                    EXPECT_TRUE(payload->TryCharge(lending_bytes / 2));
                    auto height = std::move(authority.height);
                    authority.height = [payload, height = std::move(height)](std::int64_t x,
                                                                             std::int64_t z) {
                        return payload ? height(x, z) : std::nullopt;
                    };
                }
                return authority;
            };
            const auto held = state.Advance(1, 0, replacement);
            EXPECT_EQ(held.build_attempts, covered ? 1u : 0u);
            EXPECT_EQ(held.rejected, 0u);
            EXPECT_EQ(held.evicted, 0u);
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Wanted);
            EXPECT_EQ(state.owner.Resource(kAdmissionSouthEast), retained);
            EXPECT_EQ(state.pool->used(), used);
            gate.Release();
            ASSERT_TRUE(WaitReady(state.owner, std::array{request}, AdmissionProducer(), 1));
            EXPECT_EQ(state.State(kAdmissionWest), FarVolumeEligibility::Ready);
        }
    }
}

FarHandoffTileInput
HandoffInput(const std::shared_ptr<FarVolumeTierMemory>& memory,
             FarTileKey key,
             std::uint64_t generation,
             bool drawable,
             float min_y = -256,
             float max_y = 64,
             bool solid = false,
             bool wide = false,
             FarFrozenCaptureError* failure = nullptr,
             bool wet = false,
             FarFrozenUse use = FarFrozenUse::Committed,
             FarCaveMode caves = FarCaveMode::BandLimited,
             FarVolumeNumericProfile numeric = FarVolumeNumericProfile::RawFloat,
             float water_height = 0) {
    auto wanted = Wanted(key);
    wanted.identity.cave_policy = static_cast<std::uint8_t>(caves);
    wanted.identity.bake_generation = wanted.identity.span_generation = generation;
    wanted.intent.extra_span = FarVolumeCoverageSpan{min_y, max_y};
    FarFrozenCaptureSource source;
    source.pristine = Authority(wanted, drawable);
    source.pristine.numeric = numeric;
    if (solid)
        source.pristine.density = [](const auto&, float, std::uint32_t, FarCaveMode) {
            return FarVolumeSample{-3, 7};
        };
    if (wide)
        source.pristine.density = [](const auto& p, float, std::uint32_t, FarCaveMode) {
            return FarVolumeSample{float(p.y) + .25f, 7};
        };
    source.use = use;
    source.live = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Present, {-3, 9}};
    };
    source.content_identity = 100 + generation;
    source.pristine.field_identity = source.content_identity;
    source.durable = {generation, FarEditedImageState::Committed};
    source.committed = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Absent, {}};
    };
    source.water = [wet, water_height](std::int64_t, std::int64_t) {
        return FarFrozenWaterSample{wet, water_height};
    };
    FarVolumeRequest request;
    EXPECT_TRUE(ResolveFarVolumeCoverage(wanted.intent,
                                         source.pristine,
                                         Limits().queues[key.tier - 1].compilation.authority,
                                         request));
    auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(key.tier));
    std::shared_ptr<const FarFrozenObservation> image;
    const auto error = CaptureFarVolumeObservation(
        request, source, {1, 100'000, 20'000'000, 100'000, 32ULL * 1024 * 1024}, pool, image);
    if (failure) {
        *failure = error;
    } else {
        EXPECT_EQ(error, FarFrozenCaptureError::None);
    }
    if (!image)
        return {};
    wanted.identity.content_hash = image->content_identity();
    const auto input = MakeFarHandoffTileInput(wanted, image);
    EXPECT_TRUE(input);
    return input.value_or(FarHandoffTileInput{});
}
FarHandoffManifest HandoffManifest(std::uint64_t serial,
                                   std::span<const FarHandoffTileInput> inputs) {
    return {1, serial, serial, FarCaveMode::BandLimited, FarVolumeNumericProfile::RawFloat, inputs};
}
FarHandoffTileObservation HandoffObserve(const FarVolumeHandoff& owner, FarTileKey key) {
    const auto value = owner.Observe(key);
    EXPECT_TRUE(value);
    return value.value_or(FarHandoffTileObservation{});
}
nlohmann::json HandoffTileDiagnosticJson(FarVolumeHandoff& owner, FarTileKey key) {
    auto snapshot = std::make_unique<FarWorldHandoffDiagnosticSnapshot>();
    CaptureFarWorldHandoffDiagnostic(owner, 1, {}, *snapshot);
    EXPECT_TRUE(snapshot->captured);
    EXPECT_TRUE(snapshot->complete);
    for (std::size_t i = 0; i < snapshot->tile_count; ++i) {
        const auto& slot = snapshot->tiles[i];
        if (slot.key != key)
            continue;
        if (slot.observation.serving) {
            EXPECT_EQ(slot.observation.serving->water, nullptr);
        }
        if (slot.observation.target) {
            EXPECT_EQ(slot.observation.target->water, nullptr);
        }
        const auto json = FarWorldHandoffDiagnosticJson(*snapshot);
        EXPECT_EQ(json["tiles"][i]["serving_older_than_target"].get<bool>(),
                  slot.observation.serving_older_than_target);
        return json["tiles"][i];
    }
    ADD_FAILURE() << "Missing tile diagnostic";
    return nlohmann::json{};
}
void CaptureCollidingHandoffInput(const std::shared_ptr<FarVolumeMemoryPool>& pool,
                                  const FarVolumeWantedRequest& wanted,
                                  bool dry_cell,
                                  FarHandoffTileInput& input) {
    const FarVolumeRequest request{wanted.intent.key, {-256, 256}, wanted.identity.content_hash};
    FarFrozenCaptureSource source;
    source.pristine = Authority(wanted);
    source.content_identity = request.field_identity;
    source.force_content_identity_for_testing = request.field_identity;
    source.durable = {1, FarEditedImageState::Committed};
    source.committed = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{};
    };
    source.water = [dry_cell](std::int64_t x, std::int64_t z) {
        const bool corner = (x == 0 || x == 64) && (z == 0 || z == 64);
        return FarFrozenWaterSample{!(dry_cell && corner), 0};
    };
    std::shared_ptr<const FarFrozenObservation> image;
    ASSERT_EQ(CaptureFarVolumeObservation(
                  request, source, {1, 20'000, 500'000, 20'000, 8u << 20}, pool, image),
              FarFrozenCaptureError::None);
    auto tile = MakeFarHandoffTileInput(wanted, image);
    if (!tile)
        FAIL() << "Expected a handoff tile";
    input = std::move(*tile);
}
void CheckRejectedHandoffManifest(FarVolumeHandoff& owner,
                                  const FarHandoffManifest& manifest,
                                  std::uint64_t used,
                                  const FarHandoffTileInput& expected) {
    EXPECT_FALSE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.State().target_serial, 1u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_EQ(owner.Memory()[4].bytes_total, used);
    const auto retained = HandoffObserve(owner, expected.wanted.identity.key);
    ASSERT_TRUE(retained.target.has_value());
    if (retained.target.has_value()) {
        EXPECT_EQ(retained.target->identity, expected.wanted.identity);
    }
}
bool HandoffSettle(FarVolumeHandoff& owner,
                   std::span<const FarHandoffTileInput> inputs,
                   const FarVolumeUploadBackend& backend) {
    return HandoffWait([&] {
        CheckFrameWork(owner.AdvanceFrame(0, 0, {6, 6, 32ULL * 1024 * 1024}, backend));
        return std::all_of(inputs.begin(), inputs.end(), [&](const auto& input) {
            return IsFarTileCovering(
                HandoffObserve(owner, input.wanted.identity.key).target_coverage);
        });
    });
}
void DispatchOneHandoffBuild(JobSystem& jobs, FarVolumeHandoff& owner) {
    jobs.startup(1);
    const auto frame = owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    // Leave a finished result in the queue until the next owner frame.
    jobs.shutdown();
    ASSERT_EQ(frame.dispatched, 1u);
}
struct HandoffDrawSnapshot {
    FarBuildIdentity identity;
    FarVolumeRequest request;
    FarVolumePosition origin_meters;
    FarWorldArrival arrival;
    std::uintptr_t resource = 0;
};
std::vector<HandoffDrawSnapshot> HandoffDraws(FarVolumeHandoff& owner) {
    std::vector<HandoffDrawSnapshot> records;
    owner.VisitServingDraws(
        [](void* p, const FarVolumeDrawRecord& record) {
            // Keep a value fingerprint of the address; no borrowed pointer escapes.
            static_cast<std::vector<HandoffDrawSnapshot>*>(p)->push_back(
                {record.identity,
                 record.request,
                 record.origin_meters,
                 record.arrival,
                 reinterpret_cast<std::uintptr_t>(record.resource)});
        },
        &records);
    return records;
}
void CheckHandoffClip(const FarWorldArrival& arrival, std::int64_t origin_y) {
    const float edge = float(FarTileEdgeMeters(5));
    for (std::size_t i = 0; i < 4; ++i) {
        const auto span = arrival.children[i];
        const float x = (float(i % 2) + .5f) * edge / 2;
        const auto row = i / 2;
        const float z = (float(row) + .5f) * edge / 2;
        const float low = float(span.min_y - origin_y), high = float(span.max_y - origin_y);
        EXPECT_TRUE(FarWorldArrivalReplaces(arrival, edge, {x, low, z}, origin_y, 100, 100));
        EXPECT_TRUE(FarWorldArrivalReplaces(arrival, edge, {x, high, z}, origin_y, 100, 100));
        EXPECT_FALSE(FarWorldArrivalReplaces(arrival, edge, {x, high + 1, z}, origin_y, 100, 100));
        EXPECT_FALSE(FarWorldArrivalReplaces(arrival, edge, {x, low - 1, z}, origin_y, 100, 100));
        const auto radius = arrival.finer_outer_radius_meters;
        EXPECT_TRUE(FarWorldArrivalReplaces(arrival, edge, {x, low, z}, origin_y, radius, 0));
        EXPECT_FALSE(FarWorldArrivalReplaces(arrival, edge, {x, low, z}, origin_y, radius + 1, 0));
    }
    // Half-open horizontal boundaries select the positive-side child.
    const auto span = arrival.children[3];
    EXPECT_TRUE(FarWorldArrivalReplaces(
        arrival, edge, {edge / 2, float(span.max_y - origin_y), edge / 2}, origin_y, 0, 0));
    EXPECT_FALSE(FarWorldArrivalReplaces(
        arrival, edge, {edge / 2 - 1, float(span.max_y - origin_y), edge / 2}, origin_y, 0, 0));
}
} // namespace

class FarVolumeHandoffArrivalTest
    : public ::testing::TestWithParam<std::tuple<std::int64_t, bool, unsigned>> {};

TEST_P(FarVolumeHandoffArrivalTest, ReplacementArrivalMatrixUsesOnlyPublishedManifest) {
    const auto [coordinate, empty_parent, mask] = GetParam();
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const FarTileKey parent{5, coordinate, coordinate};
    std::vector<FarHandoffTileInput> a{HandoffInput(memory, parent, 1, true)};
    for (std::int64_t z = 0; z < 2; ++z)
        for (std::int64_t x = 0; x < 2; ++x) {
            const auto i = x + 2 * z;
            a.push_back(HandoffInput(memory,
                                     {4, coordinate * 2 + x, coordinate * 2 + z},
                                     1,
                                     false,
                                     -256,
                                     64 + float(i) * 128));
        }
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    ASSERT_TRUE(HandoffSettle(owner, a, backend));
    EXPECT_TRUE(HandoffDraws(owner).empty());
    ASSERT_TRUE(owner.TryPromote());
    ASSERT_TRUE(owner.CoarseMayYield(parent, FarHandoffCoverageView::Serving));
    const auto before = HandoffDraws(owner);
    ASSERT_EQ(before.size(), 1u);
    ASSERT_TRUE(before[0].arrival.eligible);
    CheckHandoffClip(before[0].arrival, before[0].origin_meters.y);
    std::vector<FarHandoffTileInput> b{HandoffInput(memory, parent, 2, !empty_parent)};
    for (std::size_t i = 0; i < 4; ++i) {
        b.push_back(HandoffInput(
            memory, a[i + 1].wanted.identity.key, 2, false, -256, 192 + float(i) * 128));
        if (!(mask & (1u << i)))
            b.back().wanted.build_headroom_bytes = memory->Pool(4)->limit();
    }
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    gate.Arm();
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, backend).dispatched, 1u);
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    ASSERT_TRUE(HandoffWait([&] {
        owner.AdvanceFrame(0, 0, {4, 4, 32ULL * 1024 * 1024}, backend);
        for (std::size_t i = 0; i < 4; ++i) {
            const auto value = HandoffObserve(owner, b[i + 1].wanted.identity.key);
            if (mask & (1u << i)) {
                if (!IsFarTileCovering(value.target_coverage))
                    return false;
            } else if (value.target_eligibility != FarVolumeEligibility::RequestRejected)
                return false;
        }
        return true;
    }));
    EXPECT_FALSE(owner.TryPromote());
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_EQ(owner.CoarseMayYield(parent, FarHandoffCoverageView::Target), mask == 15);
    const auto during = HandoffDraws(owner);
    ASSERT_EQ(during.size(), 1u);
    EXPECT_EQ(during[0].identity, before[0].identity);
    EXPECT_EQ(during[0].resource, before[0].resource);
    EXPECT_EQ(during[0].request, before[0].request);
    EXPECT_TRUE(during[0].arrival.eligible);
    EXPECT_EQ(during[0].arrival.children, before[0].arrival.children);
    CheckHandoffClip(during[0].arrival, during[0].origin_meters.y);
    gate.Release();
    ASSERT_TRUE(HandoffWait([&] {
        owner.AdvanceFrame(0, 0, {0, 1, 32ULL * 1024 * 1024}, backend);
        return IsFarTileCovering(HandoffObserve(owner, parent).target_coverage);
    }));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.State().serving_serial, 2u);
    EXPECT_EQ(owner.CoarseMayYield(parent, FarHandoffCoverageView::Serving), mask == 15);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto value = HandoffObserve(owner, b[i + 1].wanted.identity.key);
        EXPECT_EQ(IsFarTileCovering(value.serving_coverage), bool(mask & (1u << i)));
        if (value.serving) {
            EXPECT_EQ(value.serving->identity, b[i + 1].wanted.identity);
        }
    }
    const auto after = HandoffDraws(owner);
    ASSERT_EQ(after.size(), empty_parent ? 0u : 1u);
    const auto parent_value = HandoffObserve(owner, parent);
    ASSERT_TRUE(parent_value.serving);
    if (!parent_value.serving)
        return;
    EXPECT_EQ(parent_value.serving->identity, b[0].wanted.identity);
    EXPECT_TRUE(IsFarTileCovering(parent_value.serving_coverage));
    if (empty_parent) {
        EXPECT_EQ(parent_value.serving_coverage.state, FarTileState::Empty);
        EXPECT_EQ(parent_value.serving_gpu_bytes, 0u);
    } else {
        EXPECT_EQ(after[0].identity, b[0].wanted.identity);
        EXPECT_EQ(after[0].arrival.eligible, mask == 15);
        if (mask == 15) {
            for (std::size_t i = 0; i < 4; ++i)
                EXPECT_EQ(after[0].arrival.children[i],
                          HandoffObserve(owner, b[i + 1].wanted.identity.key).serving_built.span);
            EXPECT_NE(after[0].arrival.children, before[0].arrival.children);
            CheckHandoffClip(after[0].arrival, after[0].origin_meters.y);
        }
    }
    if (mask == 15) {
        FarWorldArrival arrival{true, FarWantedRadiusMeters(4), {}};
        for (std::size_t i = 0; i < 4; ++i)
            arrival.children[i] =
                HandoffObserve(owner, b[i + 1].wanted.identity.key).serving_built.span;
        CheckHandoffClip(arrival, parent_value.serving_built.span.min_y);
    }
}

INSTANTIATE_TEST_SUITE_P(AllChildMasks,
                         FarVolumeHandoffArrivalTest,
                         ::testing::Combine(::testing::Values(std::int64_t{-1}, std::int64_t{1}),
                                            ::testing::Bool(),
                                            ::testing::Range(0u, 16u)));

TEST(FarVolumeHandoff, PreviewUseWithCommittedIdentityIsRefusedTransactionally) {
    // Refuse previews before initial staging, while staging and after publication.
    for (unsigned phase = 0; phase < 3; ++phase) {
        SCOPED_TRACE(phase);
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        const FarTileKey key{5, 0, 0};
        const std::array committed{HandoffInput(memory, key, 1, false)};
        ASSERT_TRUE(committed[0].observation);
        EXPECT_EQ(committed[0].observation->use(), FarFrozenUse::Committed);
        std::size_t calls = 0;
        if (phase > 0) {
            ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, committed)));
        }
        if (phase == 2) {
            ASSERT_TRUE(HandoffSettle(owner, committed, Backend(calls)));
            ASSERT_TRUE(owner.TryPromote());
        }
        const std::array preview{HandoffInput(
            memory, key, 2, false, -256, 64, false, false, nullptr, false, FarFrozenUse::Preview)};
        ASSERT_TRUE(preview[0].observation);
        const auto& image = *preview[0].observation;
        ASSERT_EQ(image.use(), FarFrozenUse::Preview);
        ASSERT_EQ(image.durable_identity().state, FarEditedImageState::Committed);
        ASSERT_EQ(image.durable_identity().generation, 2u);
        const auto edited = image.Sample(key.tier, {0, 0, 0});
        ASSERT_TRUE(edited.has_value());
        if (edited.has_value()) {
            EXPECT_EQ(edited->density, -3);
            EXPECT_EQ(edited->material, 9);
        }
        const auto before = owner.Memory();
        EXPECT_FALSE(owner.StageTarget(HandoffManifest(2, preview)));
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::ImmutableAuthorityUnavailable);
        EXPECT_EQ(owner.State().target_serial, phase > 0 ? 1u : 0u);
        EXPECT_EQ(owner.State().serving_serial, phase == 2 ? 1u : 0u);
        const auto after = owner.Memory();
        for (std::size_t i = 0; i < before.size(); ++i) {
            EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
            EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
        }
        const auto retained = owner.Observe(key);
        if (phase == 0) {
            EXPECT_FALSE(retained.has_value());
        } else {
            ASSERT_TRUE(retained.has_value());
            if (retained.has_value()) {
                ASSERT_TRUE(retained->target.has_value());
                if (retained->target.has_value()) {
                    EXPECT_EQ(retained->target->identity, committed[0].wanted.identity);
                }
            }
        }
        // The same durable generation captured for committed use is admissible.
        const std::array next{HandoffInput(memory, key, 2, false)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, next)));
        ASSERT_TRUE(HandoffSettle(owner, next, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        EXPECT_EQ(owner.State().serving_serial, 2u);
        EXPECT_EQ(calls, 0u);
    }
}

class FarSessionPublicationTest : public testing::Test {
protected:
    using Producer = FarWorldAuthorityProducer;
    using Save = Persistence::WorldSaveService;
    std::filesystem::path root = TestSupport::CreateUniqueTempDirectory("session_handoff_");
    Producer producer{{512,
                       4u * 1024u * 1024u,
                       300'000,
                       std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u)}};
    std::unique_ptr<Systems::SHIELD_WorldSystem> world;
    Producer::FrozenPolicy policy;
    FarFrozenCaptureLimits capture_limits{1, 100'000, 20'000'000, 200'000, 64u * 1024u * 1024u};
    const FarFrozenCaptureWork::Counts transaction_samples{200'000, 20'000'000, 240'000};
    void SetUp() override {
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.caves_enabled = false;
        params.base_amplitude = params.peaks_amplitude = 0;
        params.continental_spline = {{-1, 0}, {1, 0}};
        world = std::make_unique<Systems::SHIELD_WorldSystem>(nullptr, nullptr, params, 1337);
        policy = {WorldFarVolumeIdentity(
                      *world, FarCaveMode::BandLimited, FarVolumeNumericProfile::RawFloat, 4),
                  FarCaveMode::BandLimited,
                  FarVolumeNumericProfile::RawFloat,
                  4};
        WorldStreamingState disk;
        ASSERT_TRUE(Save{}.save_world(disk, root));
        const Save::AuthorityReadLimits reads{
            512, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
        std::string error;
        ASSERT_TRUE(producer.admit_saved_source(root, reads, error)) << error;
        ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
        const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
        ASSERT_TRUE(producer.request_capture(windows));
        producer.pump_capture();
        producer.pump_capture();
        ASSERT_NE(producer.capture(), nullptr);
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    FarSessionHandoffTile Tile(std::int64_t x) const {
        auto wanted = Wanted({1, x, 0});
        wanted.intent.extra_span = FarVolumeCoverageSpan{SEA_LEVEL, SEA_LEVEL};
        return {wanted, {{1, x, 0}, {-256, 16}, policy.pristine_identity}};
    }
    FarSessionHandoffTile Fallback() const {
        auto wanted = Wanted({5, 0, 0});
        wanted.intent.extra_span = FarVolumeCoverageSpan{-256, 512};
        return {wanted, {{5, 0, 0}, {-256, 768}, policy.pristine_identity}};
    }
    void CaptureWindow(const FarVolumeTileKey& key) {
        Save::AuthorityWindow window{};
        ASSERT_TRUE(Producer::source_window(key, window));
        const std::array<Save::AuthorityWindow, 1> windows{window};
        ASSERT_TRUE(producer.request_capture(windows));
        producer.pump_capture();
        producer.pump_capture();
        ASSERT_NE(producer.capture(), nullptr);
        ASSERT_EQ(producer.capture_status().error, Producer::Error::None);
    }
    bool StageSessionBatch(FarVolumeHandoff& owner,
                           std::span<const FarSessionHandoffTile> batch,
                           const std::shared_ptr<FarVolumeTierMemory>& memory,
                           bool synchronous) {
        if (synchronous) {
            return owner.StageSessionTarget(
                producer, *world, 7, batch, policy, capture_limits, transaction_samples, memory);
        }
        const auto producer_handle = std::shared_ptr<Producer>(&producer, [](Producer*) {});
        const auto world_handle =
            std::shared_ptr<const Systems::SHIELD_WorldSystem>(world.get(), [](const auto*) {});
        if (owner.StartSessionTarget(producer_handle,
                                     world_handle,
                                     7,
                                     batch,
                                     policy,
                                     capture_limits,
                                     transaction_samples,
                                     memory) != FarHandoffAdmissionStatus::Pending) {
            return false;
        }
        while (owner.PumpAdmission(8192).status == FarHandoffAdmissionStatus::Pending) {}
        return owner.AdmissionStatus() == FarHandoffAdmissionStatus::Complete;
    }
    FarSessionHandoffTile SessionFallbackTile(std::int64_t tx,
                                              std::uint64_t span_generation = 1,
                                              std::uint64_t build_headroom_bytes = 0) const {
        auto wanted = Wanted({5, tx, 0});
        wanted.identity.world_epoch = 7;
        wanted.identity.bake_generation = 0;
        wanted.identity.span_generation = span_generation;
        wanted.intent.extra_span = FarVolumeCoverageSpan{-512, 512};
        wanted.build_headroom_bytes = build_headroom_bytes;
        return {wanted, {{5, tx, 0}, {-512, 768}, policy.pristine_identity}};
    }
    void StageInitialObservation(FarVolumeHandoff& owner,
                                 const std::shared_ptr<const FarFrozenObservation>& held,
                                 std::uint64_t serial,
                                 FarVolumeCoverageSpan extra_span,
                                 std::uint64_t build_headroom_bytes = 0) const {
        auto wanted = Wanted({5, 0, 0});
        wanted.identity.world_epoch = 7;
        wanted.identity.content_hash = held->content_identity();
        wanted.identity.bake_generation = 0;
        wanted.identity.span_generation = 1;
        wanted.intent.extra_span = extra_span;
        wanted.build_headroom_bytes = build_headroom_bytes;
        auto input = MakeFarHandoffTileInput(wanted, held);
        if (!input)
            FAIL() << "Expected a handoff input";
        const std::array<FarHandoffTileInput, 1> inputs{std::move(*input)};
        const FarHandoffManifest manifest{7, serial, 0, policy.caves, policy.numeric, inputs};
        ASSERT_TRUE(owner.StageTarget(manifest));
    }
    static void BuildAndUploadOne(JobSystem& jobs, FarVolumeHandoff& owner, std::size_t& uploads) {
        ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
        const auto upload = owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads));
        ASSERT_EQ(upload.uploaded, 1u);
    }
};

TEST_F(FarSessionPublicationTest, ElevatedShorelineKeepsDryBedsThroughAdmissionAndMesh) {
    auto params = world->get_params();
    params.height_offset = 512;
    world->set_params(params);
    policy.pristine_identity =
        WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, policy.water_resolution);
    auto chunk = std::make_shared<Chunk>(IVec3{0, 32, 0});
    chunk->set_water_authority();
    chunk->set_state(ChunkState::Idle);
    chunk->current_water_resolution.store(4);
    chunk->water_bed_mm.assign(16, 512'000);
    chunk->water_depth_mm.assign(16, 0);
    chunk->water_depth_mm[0] = 1000;
    producer.changes()->membership(chunk, false, true);
    producer.pump_capture();
    producer.pump_capture();
    auto wanted = Wanted({1, 0, 0});
    const FarVolumeRequest request{{1, 0, 0}, {256, 528}, policy.pristine_identity};
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(1));
    std::shared_ptr<const FarFrozenObservation> image;
    ASSERT_TRUE(producer.compose_frozen(*world, request, policy, capture_limits, pool, image).ok());
    ASSERT_TRUE(image);
    EXPECT_EQ(image->WaterSample(0, 0, 0), (std::optional<FarFrozenWaterSample>{{true, 513}}));
    EXPECT_EQ(image->WaterSample(0, 4, 0), (std::optional<FarFrozenWaterSample>{{false, 512}}));
    EXPECT_EQ(image->WaterSample(0, 100, 100), (std::optional<FarFrozenWaterSample>{{false, 512}}));
    const FarWorldFrozenWaterObservation water(image, {1, 0, 0});
    const auto bound = water.WaterBound({1, 0, 0});
    ASSERT_TRUE(bound.has_value());
    if (!bound) {
        return;
    }
    EXPECT_EQ(bound->min_y, 512);
    EXPECT_EQ(bound->max_y, 513);
    FarVolumeRenderMesh terrain;
    terrain.request = request;
    terrain.request.field_identity = image->content_identity();
    terrain.origin_meters = {0, 256, 0};
    terrain.sampled_max_meters = {512, 528, 512};
    FarVolumeMemoryLease retained(*pool);
    FarVolumeRenderMesh mesh;
    ASSERT_TRUE(BuildFarWorldWaterMesh(terrain,
                                       water,
                                       *bound,
                                       {16641, 16384, 100000, 200000, 4 * 1024 * 1024},
                                       {pool.get(), &retained, nullptr},
                                       mesh));
    ASSERT_FALSE(mesh.vertices.empty());
    bool dry_corner = false, wet_corner = false;
    for (const auto& vertex : mesh.vertices) {
        const auto height = DecodeFarTilePosition(vertex, 512).y + float(mesh.origin_meters.y);
        EXPECT_TRUE(height == 512 || height == 513);
        dry_corner |= height == 512;
        wet_corner |= height == 513;
    }
    EXPECT_TRUE(dry_corner);
    EXPECT_TRUE(wet_corner);
    auto fallback = Fallback();
    fallback.capture.span = {-256, 768};
    const std::array tiles{FarSessionHandoffTile{wanted, request}, fallback};
    JobSystem jobs;
    FarVolumeHandoff owner(jobs, *memory, Limits());
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
}

TEST_F(FarSessionPublicationTest, CompleteManifestUsesSourceSerialAndPerTileFingerprints) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array first{Tile(0), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, first, policy, capture_limits, transaction_samples, memory));
    const auto first_observation = owner.Observe({1, 0, 0});
    ASSERT_TRUE(first_observation.has_value());
    if (first_observation.has_value()) {
        ASSERT_TRUE(first_observation->target.has_value());
        if (first_observation->target.has_value()) {
            EXPECT_NE(first_observation->target->identity.content_hash, policy.pristine_identity);
            EXPECT_EQ(first_observation->target->identity.bake_generation, 0u);
            EXPECT_EQ(first_observation->target->water_bound,
                      (std::optional<FarWorldWaterBound>{{true, 0, 0}}));
        }
        EXPECT_FALSE(first_observation->target_water_complete);
        EXPECT_FALSE(first_observation->target_water_known_dry);
    }
    EXPECT_EQ(owner.State().target_serial, 1u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    // Repeating the same owned source is idempotent despite fresh composition.
    EXPECT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, first, policy, capture_limits, transaction_samples, memory));
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture()->serial, 2u);
    const auto bytes = memory->Pool(1)->used();
    const std::array invalid{Tile(0), Tile(17), Fallback()};
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 7, invalid, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::SpanRejected);
    EXPECT_EQ(owner.State().target_serial, 1u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_EQ(memory->Pool(1)->used(), bytes);
    EXPECT_FALSE(owner.Observe({1, 1, 0}));
    const std::array replacement{Tile(0), Tile(1), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, replacement, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.State().target_serial, 2u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
    const auto a = owner.Observe({1, 0, 0}), b = owner.Observe({1, 1, 0});
    ASSERT_TRUE(a.has_value() && b.has_value());
    if (a.has_value() && b.has_value()) {
        ASSERT_TRUE(a->target.has_value() && b->target.has_value());
        if (a->target.has_value() && b->target.has_value()) {
            EXPECT_NE(a->target->identity.content_hash, b->target->identity.content_hash);
            EXPECT_EQ(a->target->identity.world_epoch, 7u);
            EXPECT_EQ(b->target->identity.bake_generation, 0u);
        }
    }
    owner.CancelAndDrain();
    jobs.shutdown();
}

TEST_F(FarSessionPublicationTest, EmptySavedSourceProjectsOceanAndDryLandThroughUpload) {
    JobSystem jobs;
    jobs.startup(1);
    for (const float height : {-1.0f, 0.0f, 16.0f}) {
        SCOPED_TRACE(height);
        auto params = world->get_params();
        params.height_offset = height;
        world->set_params(params);
        policy.pristine_identity =
            WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, policy.water_resolution);
        EXPECT_EQ(world->GetTerrainHeightAt(0, 0), height);
        EXPECT_EQ(world->WaterLevelAt(0, 0), SEA_LEVEL);
        const bool dry = height >= SEA_LEVEL;
        const float surface = std::max(height, SEA_LEVEL);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        std::array tiles{Tile(0), Fallback()};
        tiles[0].capture.span = {-272, 32};
        tiles[1].capture.span = {-512, 768};
        const bool staged_target = owner.StageSessionTarget(
            producer, *world, 7, tiles, policy, capture_limits, transaction_samples, memory);
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
        ASSERT_TRUE(staged_target);
        const auto staged = owner.Observe({1, 0, 0});
        ASSERT_TRUE(staged.has_value());
        if (staged.has_value()) {
            ASSERT_TRUE(staged->target.has_value());
            if (staged->target.has_value()) {
                EXPECT_EQ(staged->target->water_bound,
                          (std::optional<FarWorldWaterBound>{{dry, surface, surface}}));
            }
            EXPECT_FALSE(staged->target_water_complete);
            EXPECT_FALSE(staged->target_water_known_dry);
        }
        std::size_t uploads = 0;
        const auto backend = Backend(uploads);
        ASSERT_TRUE(HandoffWait([&] {
            CheckFrameWork(owner.AdvanceFrame(0, 0, {6, 6, 32ULL * 1024 * 1024}, backend));
            return IsFarTileCovering(HandoffObserve(owner, {1, 0, 0}).target_coverage);
        }));
        const auto uploaded = HandoffObserve(owner, {1, 0, 0});
        EXPECT_TRUE(uploaded.target_water_complete);
        EXPECT_EQ(uploaded.target_water_known_dry, dry);
        EXPECT_EQ(uploaded.target_water_indices, dry ? 0u : 98304u);
        owner.CancelAndDrain();
    }
    jobs.shutdown();
}

TEST_F(FarSessionPublicationTest, RefusalMatrixPreservesTargetAndClassifiesResources) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array tiles{Tile(0), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    const auto bytes = memory->Pool(1)->used();
    const auto check = [&](FarWorldRefusal reason) {
        EXPECT_EQ(owner.AdmissionRefusal(), reason);
        EXPECT_EQ(owner.State().target_serial, 1u);
        EXPECT_EQ(memory->Pool(1)->used(), bytes);
    };
    auto invalid_policy = policy;
    invalid_policy.caves = static_cast<FarCaveMode>(255);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, invalid_policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::InvalidCavePolicy);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, {}, transaction_samples, memory));
    check(FarWorldRefusal::MissingLimits);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 0, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::InvalidRequests);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, {}, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::InvalidRequests);
    invalid_policy = policy;
    invalid_policy.numeric = static_cast<FarVolumeNumericProfile>(255);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, invalid_policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::InvalidRequests);
    Producer cold({512,
                   4u * 1024u * 1024u,
                   300'000,
                   std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u)});
    EXPECT_FALSE(owner.StageSessionTarget(
        cold, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::ImmutableAuthorityUnavailable);
    auto other = std::make_shared<FarVolumeTierMemory>(Budgets());
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, other));
    check(FarWorldRefusal::AdmissionFailed);
    auto invalid_tile = tiles;
    invalid_tile[0].capture.key.x = 1;
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, invalid_tile, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::InvalidRequests);
    invalid_policy = policy;
    invalid_policy.water_resolution = 0;
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, invalid_policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::WaterUnavailable);
    world->set_seed(19);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::ImmutableAuthorityUnavailable);
    world->set_seed(1337);
    auto small = capture_limits;
    small.max_bytes = 1;
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, small, transaction_samples, memory));
    check(FarWorldRefusal::AdmissionFailed);
    memory->Pool(1)->RefuseAttemptsFrom(memory->Pool(1)->attempts());
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::AdmissionFailed);
    Save::AuthorityReadLimits reads{
        512, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.configure_capture({reads, 1, SourceCaptureClock()}));
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture_status().error, Producer::Error::DeadlineExceeded);
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::AdmissionFailed);
    reads.members = 1;
    ASSERT_TRUE(producer.configure_capture({reads, 4, SourceCaptureClock()}));
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture_status().error, Producer::Error::CommittedReadRefused);
    EXPECT_FALSE(producer.capture_read_error().empty());
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::AdmissionFailed);
    producer.invalidate_source();
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 1, tiles, policy, capture_limits, transaction_samples, memory));
    check(FarWorldRefusal::ImmutableAuthorityUnavailable);
}

TEST_F(FarSessionPublicationTest, ServingSerialBridgesSuccessfulTargetAndSurvivesRefusal) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    std::array original{HandoffInput(memory, {5, 0, 0}, 0, false)};
    original[0].wanted.identity.world_epoch = 7;
    original[0].wanted.identity.span_generation = 1;
    const FarHandoffManifest initial{7, 1, 0, policy.caves, policy.numeric, original};
    ASSERT_TRUE(owner.StageTarget(initial));
    std::size_t uploads = 0;
    const auto backend = Backend(uploads);
    ASSERT_TRUE(HandoffSettle(owner, original, backend));
    ASSERT_TRUE(owner.TryPromote());
    ASSERT_EQ(owner.State().serving_serial, 1u);
    Producer wide({512,
                   4u * 1024u * 1024u,
                   300'000,
                   std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u)});
    const Save::AuthorityReadLimits reads{
        512, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
    std::string error;
    ASSERT_TRUE(wide.admit_saved_source(root, reads, error)) << error;
    ASSERT_TRUE(wide.configure_capture({reads, 4, SourceCaptureClock()}));
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    for (unsigned serial = 0; serial < 2; ++serial) {
        ASSERT_TRUE(wide.request_capture(windows));
        wide.pump_capture();
        wide.pump_capture();
    }
    ASSERT_NE(wide.capture(), nullptr);
    ASSERT_EQ(wide.capture()->serial, 2u);
    auto wanted = Wanted({5, 0, 0});
    wanted.intent.extra_span = FarVolumeCoverageSpan{-256, 512};
    const std::array next{
        FarSessionHandoffTile{wanted, {{5, 0, 0}, {-256, 768}, policy.pristine_identity}}};
    ASSERT_TRUE(owner.StageSessionTarget(
        wide, *world, 7, next, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_EQ(owner.State().target_serial, 2u);
    EXPECT_TRUE(owner.State().awaiting_replacement_fallback);
    const auto bytes = memory->Pool(5)->used();
    auto invalid = next;
    invalid[0].capture.span.min_y = -255;
    EXPECT_FALSE(owner.StageSessionTarget(
        wide, *world, 7, invalid, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::SpanRejected);
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_EQ(owner.State().target_serial, 2u);
    EXPECT_EQ(memory->Pool(5)->used(), bytes);
    owner.CancelAndDrain();
    jobs.shutdown();
}

TEST(FarVolumeHandoff, SessionRenderAdmitsUnsavedTerrainAndWaterAtTheSameDurableGeneration) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const FarTileKey key{5, 0, 0};
    const std::array committed{HandoffInput(memory, key, 1, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, committed)));
    auto session = committed;
    auto source = FarFrozenCaptureSource{};
    source.pristine = Authority(committed[0].wanted, false);
    source.content_identity = source.pristine.field_identity;
    source.durable = {1, FarEditedImageState::Committed};
    source.use = FarFrozenUse::SessionRender;
    source.committed = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{};
    };
    source.live = [](std::uint8_t, const FarVolumePosition&) {
        return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Present, {-3.0f, 9}};
    };
    source.water = [](std::int64_t, std::int64_t) {
        return FarFrozenWaterSample{};
    };
    source.live_water = [](std::int64_t, std::int64_t) {
        return FarFrozenOverride<FarFrozenWaterSample>{FarFrozenPresence::Present, {true, 16.0f}};
    };
    const auto region = committed[0].observation->Region(0);
    ASSERT_TRUE(region);
    if (!region) {
        return;
    }
    std::shared_ptr<const FarFrozenObservation> image;
    ASSERT_EQ(CaptureFarFrozenObservation({&*region, 1},
                                          source,
                                          {1, 100'000, 20'000'000, 100'000, 32ULL * 1024 * 1024},
                                          committed[0].observation->memory_pool_handle(),
                                          image),
              FarFrozenCaptureError::None);
    auto wanted = session[0].wanted;
    wanted.identity.content_hash = image->content_identity();
    const auto input = MakeFarHandoffTileInput(wanted, image);
    ASSERT_TRUE(input);
    if (!input) {
        return;
    }
    session[0] = *input;
    auto manifest = HandoffManifest(2, session);
    manifest.committed_generation = 1;
    ASSERT_TRUE(owner.StageTarget(manifest));
    const auto& diagnostic = std::as_const(owner);
    EXPECT_EQ(diagnostic.AdmissionRefusal(), FarWorldRefusal::None);
    EXPECT_EQ(owner.State().committed_generation, 1u);
    const auto retained = HandoffObserve(owner, key);
    ASSERT_TRUE(retained.target);
    if (!retained.target) {
        return;
    }
    EXPECT_EQ(retained.target->identity, wanted.identity);
    EXPECT_NE(wanted.identity.content_hash, committed[0].wanted.identity.content_hash);
    EXPECT_EQ(image->Sample(5, {0, 0, 0}), (std::optional<FarVolumeSample>{{-3.0f, 9}}));
    EXPECT_EQ(image->WaterSample(0, 0, 0), (std::optional<FarFrozenWaterSample>{{true, 16.0f}}));
}

TEST(FarVolumeHandoff, TypedAdmissionRefusalsPreserveTargetAndChargesAndExistingNames) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = Limits();
    limits.entry_slots.fill(1);
    FarVolumeHandoff owner(jobs, *memory, limits);
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
    const std::array original{HandoffInput(memory, {5, 0, 0}, 1, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    const auto next = HandoffInput(memory, {5, 0, 0}, 2, false);
    const auto outside_water = HandoffInput(memory,
                                            {5, 0, 0},
                                            2,
                                            false,
                                            -256,
                                            64,
                                            false,
                                            false,
                                            nullptr,
                                            true,
                                            FarFrozenUse::Committed,
                                            FarCaveMode::BandLimited,
                                            FarVolumeNumericProfile::RawFloat,
                                            1024.0f);
    const auto other = HandoffInput(memory, {5, 1, 0}, 2, false);
    auto foreign_memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto foreign = HandoffInput(foreign_memory, {5, 0, 0}, 2, false);
    const auto check =
        [&](const FarHandoffManifest& manifest, FarWorldRefusal expected, const char* name) {
            const auto before = owner.Memory();
            EXPECT_FALSE(owner.StageTarget(manifest));
            EXPECT_EQ(std::as_const(owner).AdmissionRefusal(), expected);
            EXPECT_STREQ(FarWorldRefusalName(owner.AdmissionRefusal()), name);
            EXPECT_EQ(owner.State().target_serial, 1u);
            EXPECT_EQ(owner.State().committed_generation, 1u);
            const auto retained = HandoffObserve(owner, {5, 0, 0});
            ASSERT_TRUE(retained.target);
            if (!retained.target) {
                return;
            }
            EXPECT_EQ(retained.target->identity, original[0].wanted.identity);
            EXPECT_EQ(retained.target->intent, original[0].wanted.intent);
            const auto after = owner.Memory();
            for (std::size_t i = 0; i < before.size(); ++i) {
                EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
                EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
                EXPECT_EQ(after[i].bytes_total, before[i].bytes_total);
            }
        };
    std::array inputs{next};
    auto manifest = HandoffManifest(2, inputs);
    manifest.caves = static_cast<FarCaveMode>(255);
    manifest.world_epoch = 0;
    check(manifest, FarWorldRefusal::InvalidCavePolicy, "InvalidCavePolicy");
    manifest = HandoffManifest(2, inputs);
    manifest.world_epoch = 0;
    check(manifest, FarWorldRefusal::InvalidRequests, "InvalidRequests");
    manifest = HandoffManifest(2, inputs);
    manifest.numeric = static_cast<FarVolumeNumericProfile>(255);
    check(manifest, FarWorldRefusal::InvalidRequests, "InvalidRequests");
    manifest = HandoffManifest(2, inputs);
    manifest.tiles = {};
    check(manifest, FarWorldRefusal::InvalidRequests, "InvalidRequests");
    manifest = HandoffManifest(2, inputs);
    ++inputs[0].wanted.identity.content_hash;
    check(
        manifest, FarWorldRefusal::ImmutableAuthorityUnavailable, "ImmutableAuthorityUnavailable");
    inputs[0] = next;
    manifest.committed_generation = 0;
    check(
        manifest, FarWorldRefusal::ImmutableAuthorityUnavailable, "ImmutableAuthorityUnavailable");
    manifest.committed_generation = 3;
    inputs[0].wanted.water.reset();
    check(
        manifest, FarWorldRefusal::ImmutableAuthorityUnavailable, "ImmutableAuthorityUnavailable");
    inputs[0] = next;
    manifest = HandoffManifest(2, inputs);
    manifest.caves = FarCaveMode::BoxFiltered;
    check(manifest, FarWorldRefusal::CavePolicyMismatch, "CavePolicyMismatch");
    manifest = HandoffManifest(2, inputs);
    inputs[0].observation.reset();
    check(
        manifest, FarWorldRefusal::ImmutableAuthorityUnavailable, "ImmutableAuthorityUnavailable");
    inputs[0] = next;
    inputs[0].wanted.water.reset();
    check(manifest, FarWorldRefusal::WaterUnavailable, "WaterUnavailable");
    inputs[0] = next;
    inputs[0].wanted.intent.extra_span = FarVolumeCoverageSpan{64.0f, -256.0f};
    check(manifest, FarWorldRefusal::SpanRejected, "SpanRejected");
    inputs[0].wanted.intent.extra_span =
        FarVolumeCoverageSpan{-256.0f, std::numeric_limits<float>::quiet_NaN()};
    check(manifest, FarWorldRefusal::SpanRejected, "SpanRejected");
    inputs[0].wanted.intent.extra_span = FarVolumeCoverageSpan{-1024.0f, 64.0f};
    check(manifest, FarWorldRefusal::SpanRejected, "SpanRejected");
    inputs[0] = outside_water;
    check(manifest, FarWorldRefusal::WaterSpanRefused, "WaterSpanRefused");
    inputs[0] = foreign;
    check(manifest, FarWorldRefusal::AdmissionFailed, "AdmissionFailed");
    inputs[0] = next;
    const std::array excess{next, other};
    manifest.tiles = excess;
    check(manifest, FarWorldRefusal::AdmissionFailed, "AdmissionFailed");
    manifest.tiles = inputs;
    auto* pool = memory->Pool(5);
    pool->RefuseAttemptsFrom(pool->attempts());
    check(manifest, FarWorldRefusal::AdmissionFailed, "AdmissionFailed");
    pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
    ASSERT_TRUE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
    manifest.publication_serial = 0;
    EXPECT_FALSE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::InvalidRequests);
    owner.CancelAndDrain();
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
}

TEST(FarVolumeHandoff, NewPublicationCannotRegressCommittedGenerationWithinEpoch) {
    for (unsigned phase = 0; phase < 3; ++phase) {
        SCOPED_TRACE(phase);
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        const FarTileKey key{5, -1, 0};
        const std::array current{HandoffInput(memory, key, 2, false)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, current)));
        std::size_t calls = 0;
        if (phase > 0) {
            ASSERT_TRUE(HandoffSettle(owner, current, Backend(calls)));
            ASSERT_TRUE(owner.TryPromote());
        }
        const std::array newer{HandoffInput(memory, key, 3, false)};
        if (phase == 2) {
            ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, newer)));
        }
        // Also refuse a generation equal to serving but older than staged.
        for (std::uint64_t generation = 0; generation < (phase == 2 ? 3u : 2u); ++generation) {
            const std::array stale{HandoffInput(memory, key, generation, false)};
            const auto before = owner.Memory();
            const auto state = owner.State();
            auto manifest = HandoffManifest(10, stale);
            manifest.committed_generation = generation;
            EXPECT_FALSE(owner.StageTarget(manifest));
            EXPECT_EQ(owner.State().target_serial, state.target_serial);
            EXPECT_EQ(owner.State().serving_serial, state.serving_serial);
            EXPECT_EQ(owner.State().committed_generation, state.committed_generation);
            EXPECT_EQ(owner.State().serving_committed_generation,
                      state.serving_committed_generation);
            const auto retained = HandoffObserve(owner, key);
            ASSERT_TRUE(retained.target);
            if (retained.target) {
                EXPECT_EQ(retained.target->identity,
                          phase == 2 ? newer[0].wanted.identity : current[0].wanted.identity);
            }
            const auto after = owner.Memory();
            for (std::size_t i = 0; i < before.size(); ++i) {
                EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
                EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
            }
        }
        // A newer serial at the current generation remains admissible.
        auto same_generation = HandoffManifest(11, phase == 2 ? newer : current);
        same_generation.committed_generation = phase == 2 ? 3 : 2;
        ASSERT_TRUE(owner.StageTarget(same_generation));
        EXPECT_EQ(owner.State().target_serial, 11u);
        // Explicit drain permits a new epoch to start at the legacy base.
        owner.CancelAndDrain();
        auto base = std::array{HandoffInput(memory, key, 0, false)};
        base[0].wanted.identity.world_epoch = 2;
        auto next_world = HandoffManifest(1, base);
        next_world.world_epoch = 2;
        next_world.committed_generation = 0;
        ASSERT_TRUE(owner.StageTarget(next_world));
        EXPECT_EQ(owner.State().world_epoch, 2u);
        EXPECT_EQ(owner.State().committed_generation, 0u);
    }
}

TEST(FarVolumeHandoff, IndexBoundsAndAdmissionRefusalsReleaseAllControlCharges) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    for (unsigned failure = 0; failure < 4; ++failure) {
        auto limits = Limits();
        if (failure == 0)
            limits.entry_slots[0] = 0;
        else if (failure == 1)
            limits.entry_slots[0] = limits.queues[0].descriptor_slots + 1;
        else if (failure == 2)
            limits.queues[0].result_slots = 0;
        else {
            limits.entry_slots[0] = std::numeric_limits<std::size_t>::max();
            limits.queues[0].descriptor_slots = limits.entry_slots[0];
        }
        if (failure < 3) {
            EXPECT_THROW(FarVolumeHandoff(jobs, *memory, limits), std::invalid_argument);
        } else {
            EXPECT_THROW(FarVolumeHandoff(jobs, *memory, limits), FarVolumeMemoryRefused);
        }
        for (std::size_t tier = 1; tier <= kFarTierCount; ++tier)
            EXPECT_EQ(memory->Pool(tier)->used(), 0u);
    }
    auto tiny = Budgets();
    tiny.bytes[0] = 1;
    auto refused = std::make_shared<FarVolumeTierMemory>(tiny);
    EXPECT_THROW(FarVolumeHandoff(jobs, *refused, Limits()), FarVolumeMemoryRefused);
    for (std::size_t tier = 1; tier <= kFarTierCount; ++tier)
        EXPECT_EQ(refused->Pool(tier)->used(), 0u);
}

TEST(FarVolumeHandoff, ObservationVisitsMatchIndexedQueriesAcrossRemovalAndDrain) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    std::vector<FarHandoffTileInput> inputs;
    // Fill every retained slot, with negative keys and several hash collisions.
    for (std::int64_t coordinate = -3; coordinate < 3; ++coordinate)
        inputs.push_back(HandoffInput(memory, {5, coordinate, coordinate}, 1, false));
    const auto check = [](FarVolumeHandoff& handoff, std::size_t expected) {
        struct Context {
            FarVolumeHandoff& owner;
            std::size_t count = 0;
        } context{handoff};
        handoff.VisitObservations(
            [](void* opaque, const FarTileKey& key, const FarHandoffTileObservation& value) {
                auto& c = *static_cast<Context*>(opaque);
                const auto queried = c.owner.Observe(key);
                ASSERT_TRUE(queried);
                if (!queried)
                    return;
                ASSERT_TRUE(value.target);
                ASSERT_TRUE(queried->target);
                if (value.target && queried->target) {
                    EXPECT_EQ(queried->target->identity, value.target->identity);
                    EXPECT_EQ(queried->target->intent, value.target->intent);
                }
                EXPECT_EQ(queried->target_eligibility, value.target_eligibility);
                EXPECT_EQ(queried->target_source_payload_bytes, value.target_source_payload_bytes);
                EXPECT_FALSE(c.owner.CoarseMayYield(key, FarHandoffCoverageView::Target));
                ++c.count;
            },
            &context);
        EXPECT_EQ(context.count, expected);
    };
    check(owner, 0);
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
    check(owner, inputs.size());
    EXPECT_FALSE(owner.Observe({0, 0, 0}));
    EXPECT_FALSE(owner.Observe({6, 0, 0}));
    EXPECT_FALSE(owner.Observe({5, 500, -500}));
    EXPECT_EQ(owner.VisitServingDraws(nullptr, nullptr), 0u);
    owner.VisitObservations(nullptr, nullptr);
    auto subset = HandoffManifest(2, std::span(inputs).last(1));
    subset.committed_generation = 1;
    ASSERT_TRUE(owner.StageTarget(subset));
    check(owner, 1);
    EXPECT_FALSE(owner.Observe(inputs[0].wanted.identity.key));
    owner.CancelAndDrain();
    check(owner, 0);
    for (const auto& input : inputs)
        EXPECT_FALSE(owner.Observe(input.wanted.identity.key));
    // Rebind fills the same index with a different insertion order.
    std::reverse(inputs.begin(), inputs.end());
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
    check(owner, inputs.size());
}

TEST(FarVolumeHandoff, FailedUploadsDebitTheirOriginatingTier) {
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array inputs{HandoffInput(memory, {1, 0, 0}, 1, false),
                            HandoffInput(memory, {2, 0, 0}, 1, true),
                            HandoffInput(memory, {3, 0, 0}, 1, true),
                            HandoffInput(memory, {4, 0, 0}, 1, true),
                            HandoffInput(memory, {5, 0, 0}, 1, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
    const auto dispatched = owner.AdvanceFrame(0, 0, {5, 0, 0}, {});
    CheckFrameWork(dispatched);
    ASSERT_EQ(dispatched.dispatched, 5u);
    std::array<std::size_t, kFarTierCount> completions{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        const auto frame = owner.AdvanceFrame(0, 0, {}, {});
        CheckFrameWork(frame);
        for (std::size_t i = 0; i < completions.size(); ++i)
            completions[i] += frame.tiers[i].completed;
        if (std::all_of(
                completions.begin(), completions.end(), [](auto count) { return count == 1; }))
            break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    std::array<std::uint64_t, kFarTierCount> bytes{};
    for (std::size_t i = 0; i < completions.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(dispatched.tiers[i].build_attempts, 1u);
        EXPECT_EQ(dispatched.tiers[i].dispatched, 1u);
        ASSERT_EQ(completions[i], 1u);
        const auto observed = HandoffObserve(owner, inputs[i].wanted.identity.key);
        ASSERT_EQ(observed.target_eligibility, FarVolumeEligibility::Ready);
        bytes[i] = observed.ready_upload_bytes;
        if (i != 0) {
            ASSERT_GT(bytes[i], 0u);
        }
    }
    std::size_t calls = 0;
    const FarVolumeUploadBackend backend =
        [&](const auto& mesh) -> std::unique_ptr<FarVolumeGpuAllocation> {
        ++calls;
        if (calls == 1)
            throw std::runtime_error("partial backend failure");
        if (calls == 2)
            return {};
        return std::make_unique<Gpu>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                     mesh.indices.size() * sizeof(std::uint32_t));
    };
    // Coarsest first: V5 throws, V4 returns null, V3 succeeds. V1/V2 defer.
    const auto first = owner.AdvanceFrame(0, 0, {0, 3, 32ULL * 1024 * 1024}, backend);
    CheckFrameWork(first);
    EXPECT_EQ(first.upload_attempts, 3u);
    EXPECT_EQ(first.uploaded, 1u);
    EXPECT_EQ(first.rejected, 2u);
    EXPECT_EQ(first.completed, 0u);
    for (std::size_t i = 0; i < first.tiers.size(); ++i) {
        SCOPED_TRACE(i);
        const bool attempted = i >= 2;
        EXPECT_EQ(first.tiers[i].upload_attempts, attempted ? 1u : 0u);
        EXPECT_EQ(first.tiers[i].upload_bytes, attempted ? bytes[i] : 0u);
        EXPECT_EQ(first.tiers[i].successful_upload_bytes, i == 2 ? bytes[i] : 0u);
        EXPECT_EQ(first.tiers[i].rejected, i >= 3 ? 1u : 0u);
    }
    const auto second = owner.AdvanceFrame(0, 0, {5, 5, 32ULL * 1024 * 1024}, backend);
    CheckFrameWork(second);
    EXPECT_EQ(second.build_attempts, 0u);
    EXPECT_EQ(second.upload_attempts, 2u);
    EXPECT_EQ(second.uploaded, 2u);
    EXPECT_EQ(second.completed, 0u);
    EXPECT_EQ(second.tiers[0].uploaded, 1u);
    EXPECT_EQ(second.tiers[0].upload_bytes, 0u);
    EXPECT_EQ(second.tiers[1].successful_upload_bytes, bytes[1]);
    EXPECT_EQ(second.tiers[3].upload_attempts, 0u);
    EXPECT_EQ(second.tiers[4].upload_attempts, 0u);
    EXPECT_EQ(calls, 4u);
}

TEST(FarVolumeHandoff, FailedUploadDebitsOnceAndRetainsServingCoverage) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const FarTileKey key{5, 0, 0};
    const std::array a{HandoffInput(memory, key, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    const auto old = HandoffDraws(owner)[0];
    const auto gpu = owner.Memory()[4].bytes_gpu;
    const std::array b{HandoffInput(memory, key, 2, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    ASSERT_TRUE(HandoffWait([&] {
        owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
        return HandoffObserve(owner, key).target_eligibility == FarVolumeEligibility::Ready;
    }));
    const auto bytes = HandoffObserve(owner, key).ready_upload_bytes;
    ASSERT_GT(bytes, 0u);
    const auto used = memory->Pool(5)->used();
    const auto ready_cpu = HandoffObserve(owner, key).ready_cpu_bytes;
    std::size_t failed_calls = 0;
    const FarVolumeUploadBackend fail =
        [&](const auto&) -> std::unique_ptr<FarVolumeGpuAllocation> {
        ++failed_calls;
        EXPECT_EQ(owner.Memory()[4].bytes_gpu, gpu + bytes);
        EXPECT_EQ(memory->Pool(5)->used(), used + bytes);
        return {};
    };
    const auto first = owner.AdvanceFrame(0, 0, {1, 1, bytes}, fail);
    CheckFrameWork(first);
    EXPECT_EQ(first.tiers[4].upload_attempts, 1u);
    EXPECT_EQ(first.upload_attempts, 1u);
    EXPECT_EQ(first.upload_bytes, bytes);
    EXPECT_EQ(first.successful_upload_bytes, 0u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, gpu);
    EXPECT_EQ(memory->Pool(5)->used(), used - ready_cpu);
    EXPECT_EQ(HandoffObserve(owner, key).target_upload_failure,
              FarVolumeUploadError::BackendFailure);
    EXPECT_FALSE(owner.TryPromote());
    const auto second = owner.AdvanceFrame(0, 0, {1, 1, bytes}, fail);
    EXPECT_EQ(second.upload_attempts, 0u);
    EXPECT_EQ(second.upload_bytes, 0u);
    EXPECT_EQ(failed_calls, 1u);
    const auto draws = HandoffDraws(owner);
    ASSERT_EQ(draws.size(), 1u);
    EXPECT_EQ(draws[0].identity, old.identity);
    EXPECT_EQ(draws[0].resource, old.resource);
    EXPECT_EQ(draws[0].request, old.request);
    EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, key).serving_coverage));
    EXPECT_FALSE(IsFarTileCovering(HandoffObserve(owner, key).target_coverage));
}

TEST(FarVolumeHandoff, PoolRetryWaitsForSiblingScratchAndRetainedResult) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const FarTileKey near_key{2, 0, 0}, far_key{2, -3, -1};
    const std::array inputs{HandoffInput(memory, {5, 0, 0}, 1, false),
                            HandoffInput(memory, near_key, 1, true),
                            HandoffInput(memory, far_key, 1, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, backend).tiers[4].dispatched, 1u);
    jobs.shutdown();
    jobs.startup(2);
    gate.Arm();
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 1, 0}, backend).tiers[1].dispatched, 1u);
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    auto* pool = memory->Pool(2);
    pool->RefuseAttemptsFrom(pool->attempts());
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, backend).dispatched, 1u);
    ASSERT_TRUE(HandoffWait([&] {
        const auto frame = owner.AdvanceFrame(0, 0, {2, 0, 0}, backend);
        EXPECT_EQ(frame.build_attempts, 0u);
        return frame.rejected == 1;
    }));
    EXPECT_EQ(HandoffObserve(owner, far_key).target_eligibility, FarVolumeEligibility::Wanted);
    pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    gate.Release();
    jobs.shutdown();
    jobs.startup(1);
    const auto held = owner.AdvanceFrame(0, 0, {2, 0, 0}, backend);
    EXPECT_EQ(held.completed, 1u);
    EXPECT_EQ(held.build_attempts, 0u);
    EXPECT_EQ(HandoffObserve(owner, near_key).target_eligibility, FarVolumeEligibility::Ready);
    const auto retry = owner.AdvanceFrame(0, 0, {2, 2, 4ULL * 1024 * 1024}, backend);
    EXPECT_EQ(retry.uploaded, 1u);
    ASSERT_EQ(retry.dispatched, 1u);
    jobs.shutdown();
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {2, 2, 4ULL * 1024 * 1024}, backend).uploaded, 1u);
    EXPECT_TRUE(owner.TryPromote());
    EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, far_key).serving_coverage));
}

TEST(FarVolumeHandoff, HeldSupersededWorkerCannotIntegrateAndRetainsInputCharge) {
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const FarTileKey key{5, 0, 0};
    const std::array a{HandoffInput(memory, key, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    auto b = std::array{HandoffInput(memory, key, 2, true)};
    std::weak_ptr<const FarFrozenObservation> const held = b[0].observation;
    const auto held_payload = b[0].observation->payload_bytes();
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    const std::array c{HandoffInput(memory, key, 3, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, c)));
    b = {};
    EXPECT_FALSE(held.expired());
    const auto value = HandoffObserve(owner, key);
    const auto held_used = memory->Pool(5)->used();
    EXPECT_GE(held_used,
              held_payload + value.serving_source_payload_bytes +
                  value.target_source_payload_bytes + value.serving_gpu_bytes);
    EXPECT_FALSE(owner.TryPromote());
    const auto calls_before = calls;
    gate.Release();
    ASSERT_TRUE(HandoffSettle(owner, c, Backend(calls)));
    EXPECT_TRUE(held.expired());
    EXPECT_LE(memory->Pool(5)->used(), held_used - held_payload);
    EXPECT_EQ(calls, calls_before); // C is Empty; B never enters the backend.
    ASSERT_TRUE(owner.TryPromote());
    const auto promoted = HandoffObserve(owner, key);
    ASSERT_TRUE(promoted.serving);
    if (!promoted.serving)
        return;
    EXPECT_EQ(promoted.serving->identity, c[0].wanted.identity);
    EXPECT_TRUE(HandoffDraws(owner).empty());
}

TEST(FarVolumeHandoff, EveryWantedV5PrerequisitePromotesAsOneCohort) {
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true),
                       HandoffInput(memory, {5, 1, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    const std::array b{HandoffInput(memory, {5, 0, 0}, 2, false),
                       HandoffInput(memory, {5, 2, 0}, 2, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    ASSERT_TRUE(HandoffSettle(owner, std::span(b).last(1), Backend(calls)));
    EXPECT_FALSE(owner.TryPromote());
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_EQ(HandoffDraws(owner).size(), 2u);
    gate.Release();
    ASSERT_TRUE(HandoffSettle(owner, b, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.State().serving_serial, 2u);
    EXPECT_FALSE(owner.Observe(a[1].wanted.identity.key));
    EXPECT_TRUE(HandoffDraws(owner).empty());
}

TEST(FarVolumeHandoff, DeferredUploadReservesResultSlotAndPreservesFallbackPromotion) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = Limits();
    limits.queues[4].result_slots = 1;
    FarVolumeHandoff owner(jobs, *memory, limits);
    std::array inputs{HandoffInput(memory, {5, 0, 0}, 1, true),
                      HandoffInput(memory, {5, 1, 0}, 1, true)};
    auto* pool = memory->Pool(5);
    inputs[1].wanted.build_headroom_bytes = pool->limit() / 2;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, {}).dispatched, 1u);
    ASSERT_TRUE(HandoffWait([&] {
        owner.AdvanceFrame(0, 0, {}, {});
        return HandoffObserve(owner, inputs[0].wanted.identity.key).target_eligibility ==
               FarVolumeEligibility::Ready;
    }));
    const auto ready = HandoffObserve(owner, inputs[0].wanted.identity.key);
    ASSERT_GT(ready.ready_upload_bytes, 0u);
    const auto deferred_without_pressure = owner.AdvanceFrame(0, 0, {2, 0, 0}, {});
    ASSERT_EQ(deferred_without_pressure.dispatched, 0u);
    CheckFrameWork(deferred_without_pressure);
    EXPECT_EQ(deferred_without_pressure.tiers[4].build_attempts, 0u);
    EXPECT_EQ(deferred_without_pressure.build_attempts, 0u);
    EXPECT_EQ(deferred_without_pressure.rejected, 0u);
    ASSERT_LE(ready.ready_upload_bytes, pool->limit() - pool->used());
    FarVolumeMemoryLease pressure(*pool);
    ASSERT_TRUE(pressure.TryCharge(pool->limit() - pool->used() - ready.ready_upload_bytes));
    for (int frame = 0; frame < 3; ++frame) {
        const auto deferred = owner.AdvanceFrame(0, 0, {2, 0, 0}, {});
        CheckFrameWork(deferred);
        EXPECT_EQ(deferred.tiers[4].build_attempts, 0u);
        EXPECT_EQ(deferred.dispatched, 0u);
        EXPECT_EQ(deferred.build_attempts, 0u);
        EXPECT_EQ(deferred.rejected, 0u);
        EXPECT_FALSE(deferred.horizon_refused);
        EXPECT_EQ(HandoffObserve(owner, inputs[0].wanted.identity.key).ready_cpu_bytes,
                  ready.ready_cpu_bytes);
        const auto waiting = HandoffObserve(owner, inputs[1].wanted.identity.key);
        EXPECT_EQ(waiting.target_eligibility, FarVolumeEligibility::Wanted);
        EXPECT_FALSE(waiting.target_build_failure);
        EXPECT_FALSE(waiting.target_upload_failure);
        EXPECT_FALSE(owner.TryPromote());
    }
    std::size_t calls = 0;
    const auto backend = Backend(calls);
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {0, 1, ready.ready_upload_bytes}, backend).uploaded, 1u);
    pressure.Reset();
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, {}).dispatched, 1u);
    ASSERT_TRUE(HandoffSettle(owner, inputs, backend));
    EXPECT_EQ(calls, 2u);
    EXPECT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_FALSE(owner.State().awaiting_initial_fallback);
}

TEST(FarVolumeHandoff, DiscardedDeferredUploadReleasesResultSlotForNextFallback) {
    for (const bool byte_refusal : {false, true}) {
        SCOPED_TRACE(byte_refusal);
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        auto limits = Limits();
        limits.queues[4].result_slots = 1;
        FarVolumeHandoff owner(jobs, *memory, limits);
        const std::array inputs{HandoffInput(memory, {5, 0, 0}, 1, true),
                                HandoffInput(memory, {5, 1, 0}, 1, false)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, inputs)));
        ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, {}).dispatched, 1u);
        ASSERT_TRUE(HandoffWait([&] {
            owner.AdvanceFrame(0, 0, {}, {});
            return HandoffObserve(owner, inputs[0].wanted.identity.key).target_eligibility ==
                   FarVolumeEligibility::Ready;
        }));
        const auto bytes = HandoffObserve(owner, inputs[0].wanted.identity.key).ready_upload_bytes;
        ASSERT_GT(bytes, 0u);
        const auto rejected =
            owner.AdvanceFrame(0, 0, {1, 1, byte_refusal ? bytes - 1 : bytes}, {});
        CheckFrameWork(rejected);
        EXPECT_EQ(rejected.tiers[4].upload_attempts, 1u);
        EXPECT_EQ(rejected.tiers[4].upload_bytes, byte_refusal ? 0u : bytes);
        EXPECT_EQ(rejected.tiers[4].rejected, 1u);
        EXPECT_EQ(rejected.rejected, 1u);
        EXPECT_EQ(rejected.dispatched, 1u);
        const auto failed = HandoffObserve(owner, inputs[0].wanted.identity.key);
        EXPECT_EQ(failed.ready_cpu_bytes, 0u);
        EXPECT_EQ(failed.target_upload_failure,
                  byte_refusal ? FarVolumeUploadError::ByteLimit
                               : FarVolumeUploadError::BackendFailure);
        std::size_t calls = 0;
        ASSERT_TRUE(HandoffSettle(owner, std::span(inputs).last(1), Backend(calls)));
        EXPECT_EQ(calls, 0u);
        EXPECT_FALSE(owner.TryPromote());
        owner.CancelAndDrain();
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, std::span(inputs).last(1))));
        ASSERT_TRUE(HandoffSettle(owner, std::span(inputs).last(1), Backend(calls)));
        EXPECT_TRUE(owner.TryPromote());
    }
}

TEST(FarVolumeHandoff, ValidAirAndSolidEmptyCoverWithoutBackendAllocation) {
    for (const bool solid : {false, true}) {
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        const std::array input{HandoffInput(memory, {5, 0, 0}, 0, false, -256, 64, solid)};
        auto manifest = HandoffManifest(1, input);
        manifest.committed_generation = 0; // Explicit legacy committed base.
        ASSERT_TRUE(owner.StageTarget(manifest));
        std::size_t calls = 0;
        ASSERT_TRUE(HandoffSettle(owner, input, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        EXPECT_EQ(calls, 0u);
        EXPECT_EQ(owner.Memory()[4].bytes_gpu, 0u);
        EXPECT_TRUE(HandoffDraws(owner).empty());
        EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).serving_coverage.state, FarTileState::Empty);
    }
}

TEST(FarVolumeHandoff, OverlapHeadroomRefusalRetainsOldGenerationWithoutRaisingLimit) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    auto b = std::array{HandoffInput(memory, {5, 0, 0}, 2, true)};
    const auto old_gpu = owner.Memory()[4].bytes_gpu;
    const auto current = memory->Pool(5)->used();
    // This prospective peak fits after retiring A, but cannot fit while A serves.
    b[0].wanted.build_headroom_bytes = memory->Pool(5)->limit() - current + old_gpu;
    ASSERT_GT(old_gpu, 0u);
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    const auto frame = owner.AdvanceFrame(0, 0, {1, 1, 32ULL * 1024 * 1024}, Backend(calls));
    EXPECT_TRUE(frame.horizon_refused);
    EXPECT_EQ(frame.dispatched, 0u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, old_gpu);
    EXPECT_EQ(memory->Pool(5)->limit(), Budgets().bytes[4]);
    EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, {5, 0, 0}).serving_coverage));
    EXPECT_FALSE(owner.TryPromote());
}

TEST(FarVolumeHandoff, SuccessfulReplacementAccountsOldPlusNewGpuAtPeak) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    const auto old_bytes = owner.Memory()[4].bytes_gpu;
    const std::array b{HandoffInput(memory, {5, 0, 0}, 2, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    const FarVolumeUploadBackend backend = [&](const auto& mesh) {
        const auto bytes = mesh.vertices.size() * sizeof(FarTileVertex) +
                           mesh.indices.size() * sizeof(std::uint32_t);
        EXPECT_EQ(owner.Memory()[4].bytes_gpu, old_bytes + bytes);
        return std::make_unique<Gpu>(bytes);
    };
    ASSERT_TRUE(HandoffSettle(owner, b, backend));
    const auto value = HandoffObserve(owner, {5, 0, 0});
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, value.serving_gpu_bytes + value.staged_gpu_bytes);
    EXPECT_GE(owner.Memory()[4].peak_total, owner.Memory()[4].bytes_total);
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, value.staged_gpu_bytes);
    EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).staged_gpu_bytes, 0u);
}

TEST(FarVolumeHandoff, InvalidManifestAndDuplicatePublicationAreTransactional) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, false)};
    const auto manifest = HandoffManifest(1, a);
    ASSERT_TRUE(owner.StageTarget(manifest));
    const auto used = memory->Pool(5)->used();
    ASSERT_TRUE(owner.StageTarget(manifest));
    auto bad_manifest = manifest;
    bad_manifest.world_epoch = 2;
    CheckRejectedHandoffManifest(owner, bad_manifest, used, a[0]);
    bad_manifest = manifest;
    bad_manifest.committed_generation = 9;
    CheckRejectedHandoffManifest(owner, bad_manifest, used, a[0]);
    bad_manifest = manifest;
    bad_manifest.publication_serial = 0;
    CheckRejectedHandoffManifest(owner, bad_manifest, used, a[0]);
    bad_manifest = manifest;
    bad_manifest.caves = FarCaveMode::BoxFiltered;
    CheckRejectedHandoffManifest(owner, bad_manifest, used, a[0]);
    auto bad = a;
    bad[0].wanted.identity.content_hash ^= 1;
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
    bad = a;
    bad[0].observation.reset();
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
    bad = a;
    bad[0].wanted.build_headroom_bytes = 1;
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
    bad = a;
    auto& extra_span = bad[0].wanted.intent.extra_span;
    ASSERT_TRUE(extra_span.has_value());
    if (!extra_span.has_value())
        return;
    extra_span->max_y -= 1;
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
    bad = a;
    bad[0].wanted.water = std::make_shared<const FarWorldConstantWaterObservation>(
        bad[0].wanted.identity.content_hash, false, 0);
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
    bad = a;
    auto& water_bound = bad[0].wanted.water_bound;
    ASSERT_TRUE(water_bound.has_value());
    if (!water_bound.has_value())
        return;
    water_bound->max_y = 1;
    CheckRejectedHandoffManifest(owner, HandoffManifest(1, bad), used, a[0]);
}

TEST(FarVolumeHandoff, DuplicateKeysWithFreshSerialAreTransactional) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    const std::array duplicates{a[0], a[0]};
    auto manifest = HandoffManifest(2, duplicates);
    manifest.committed_generation = 1;
    const auto before = owner.Memory();
    EXPECT_FALSE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::InvalidRequests);
    EXPECT_EQ(owner.State().target_serial, 1u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_EQ(owner.State().committed_generation, 1u);
    const auto retained = HandoffObserve(owner, {5, 0, 0});
    ASSERT_TRUE(retained.target);
    if (!retained.target)
        return;
    EXPECT_EQ(retained.target->identity, a[0].wanted.identity);
    EXPECT_EQ(retained.target->intent, a[0].wanted.intent);
    EXPECT_FALSE(retained.serving);
    const auto after = owner.Memory();
    for (std::size_t i = 0; i < before.size(); ++i) {
        EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
        EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
        EXPECT_EQ(after[i].bytes_total, before[i].bytes_total);
    }
    manifest.tiles = a;
    ASSERT_TRUE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.State().target_serial, 2u);
}

TEST(FarVolumeHandoff, DistinctValidKeysExceedPerTierManifestCapacityTransactionally) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = Limits();
    limits.entry_slots.fill(1);
    FarVolumeHandoff owner(jobs, *memory, limits);
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    const std::array excess{a[0], HandoffInput(memory, {5, 1, 0}, 1, false)};
    auto manifest = HandoffManifest(2, excess);
    manifest.committed_generation = 1;
    {
        FarVolumeHandoff probe(jobs, *memory, Limits());
        ASSERT_TRUE(probe.StageTarget(manifest));
    }
    const auto before = owner.Memory();
    bool accepted = false;
    EXPECT_NO_THROW(accepted = owner.StageTarget(manifest));
    EXPECT_FALSE(accepted);
    EXPECT_EQ(owner.State().target_serial, 1u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_EQ(owner.State().committed_generation, 1u);
    const auto retained = HandoffObserve(owner, {5, 0, 0});
    ASSERT_TRUE(retained.target);
    if (!retained.target)
        return;
    EXPECT_EQ(retained.target->identity, a[0].wanted.identity);
    EXPECT_EQ(retained.target->intent, a[0].wanted.intent);
    EXPECT_FALSE(retained.serving);
    EXPECT_FALSE(owner.Observe({5, 1, 0}));
    const auto after = owner.Memory();
    for (std::size_t i = 0; i < before.size(); ++i) {
        EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
        EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
        EXPECT_EQ(after[i].bytes_total, before[i].bytes_total);
    }
}

TEST(FarVolumeHandoff, ServingTargetUnionExhaustionIsTransactional) {
    for (const bool retire_old_serving : {false, true}) {
        SCOPED_TRACE(retire_old_serving);
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        auto limits = Limits();
        limits.entry_slots.fill(2);
        FarVolumeHandoff owner(jobs, *memory, limits);
        const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
        const std::array b{HandoffInput(memory, {5, 1, 0}, 2, true)};
        const std::array c{HandoffInput(memory, {5, 2, 0}, 3, false),
                           HandoffInput(memory, {5, 3, 0}, 3, false)};
        {
            FarVolumeHandoff probe(jobs, *memory, limits);
            ASSERT_TRUE(probe.StageTarget(HandoffManifest(3, c)));
        }
        std::size_t calls = 0;
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
        ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
        if (retire_old_serving) {
            ASSERT_TRUE(HandoffSettle(owner, b, Backend(calls)));
            ASSERT_TRUE(owner.TryPromote());
            ASSERT_FALSE(owner.Observe({5, 0, 0}));
        } else {
            EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, {5, 0, 0}).serving_coverage));
        }
        const auto before = owner.Memory();
        const auto draws = HandoffDraws(owner);
        const auto serving_serial = owner.State().serving_serial;
        bool accepted = false;
        EXPECT_NO_THROW(accepted = owner.StageTarget(HandoffManifest(3, c)));
        EXPECT_FALSE(accepted);
        EXPECT_EQ(owner.State().target_serial, 2u);
        EXPECT_EQ(owner.State().serving_serial, serving_serial);
        EXPECT_EQ(owner.State().committed_generation, 2u);
        EXPECT_FALSE(owner.Observe({5, 2, 0}));
        EXPECT_FALSE(owner.Observe({5, 3, 0}));
        const auto retained = HandoffObserve(owner, {5, 1, 0});
        ASSERT_TRUE(retained.target);
        if (!retained.target)
            return;
        EXPECT_EQ(retained.target->identity, b[0].wanted.identity);
        EXPECT_EQ(retained.target->intent, b[0].wanted.intent);
        const auto after_draws = HandoffDraws(owner);
        ASSERT_EQ(after_draws.size(), draws.size());
        for (std::size_t i = 0; i < draws.size(); ++i) {
            EXPECT_EQ(after_draws[i].identity, draws[i].identity);
            EXPECT_EQ(after_draws[i].resource, draws[i].resource);
            EXPECT_EQ(after_draws[i].request, draws[i].request);
            EXPECT_EQ(after_draws[i].arrival.children, draws[i].arrival.children);
        }
        const auto after = owner.Memory();
        for (std::size_t i = 0; i < before.size(); ++i) {
            EXPECT_EQ(after[i].bytes_cpu, before[i].bytes_cpu);
            EXPECT_EQ(after[i].bytes_gpu, before[i].bytes_gpu);
            EXPECT_EQ(after[i].bytes_total, before[i].bytes_total);
        }
    }
}

class FarVolumeHandoffTraversal
    : public ::testing::TestWithParam<
          std::tuple<std::uint8_t, bool, std::size_t, FarCaveMode, FarVolumeNumericProfile>> {};
TEST_P(FarVolumeHandoffTraversal, ReusesRetiredSlotsBeyondCapacityWithoutResettingPublication) {
    const auto [tier, publish, capacity, caves, numeric] = GetParam();
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = Limits();
    limits.entry_slots.fill(capacity);
    FarVolumeHandoff owner(jobs, *memory, limits);
    std::size_t calls = 0;
    const auto input = [&](FarTileKey key) {
        return HandoffInput(memory,
                            key,
                            1,
                            false,
                            -256,
                            64,
                            false,
                            false,
                            nullptr,
                            false,
                            FarFrozenUse::Committed,
                            caves,
                            numeric);
    };
    const auto fallback = input({5, 0, 0});
    ASSERT_TRUE(fallback.observation);
    // Each tier traverses four times its descriptor capacity, including negative
    // keys and repeated reuse of hash buckets. Captures stay at one generation.
    for (std::uint64_t serial = 1; serial <= 4 * capacity; ++serial) {
        SCOPED_TRACE(serial);
        const FarTileKey key{tier, static_cast<std::int64_t>(serial) - 4, 0};
        const auto current = input(key);
        ASSERT_TRUE(current.observation);
        const std::array inputs{current, fallback};
        auto manifest = HandoffManifest(serial, std::span(inputs).first(tier == 5 ? 1 : 2));
        manifest.committed_generation = 1;
        manifest.caves = caves;
        manifest.numeric = numeric;
        const auto previous = owner.State();
        if (serial > 1) {
            // Refusals when reclamation is needed must not retire old entries.
            auto missing = inputs;
            missing[0].observation.reset();
            auto invalid = manifest;
            invalid.tiles = std::span(missing).first(manifest.tiles.size());
            EXPECT_FALSE(owner.StageTarget(invalid));
            invalid.tiles = {};
            EXPECT_FALSE(owner.StageTarget(invalid));
            invalid = manifest;
            invalid.publication_serial = serial - 2;
            EXPECT_FALSE(owner.StageTarget(invalid));
            invalid = manifest;
            invalid.committed_generation = 0;
            EXPECT_FALSE(owner.StageTarget(invalid));
            invalid = manifest;
            invalid.caves = caves == FarCaveMode::BandLimited ? FarCaveMode::BoxFiltered
                                                              : FarCaveMode::BandLimited;
            EXPECT_FALSE(owner.StageTarget(invalid));
            invalid = manifest;
            invalid.numeric = numeric == FarVolumeNumericProfile::RawFloat
                                  ? FarVolumeNumericProfile::LegacySigned16
                                  : FarVolumeNumericProfile::RawFloat;
            EXPECT_FALSE(owner.StageTarget(invalid));
            EXPECT_EQ(owner.State().target_serial, previous.target_serial);
            EXPECT_EQ(owner.State().serving_serial, previous.serving_serial);
            const auto retained = HandoffObserve(owner, {tier, key.tx - 1, 0});
            ASSERT_TRUE(retained.target);
            if (retained.target) {
                EXPECT_EQ(retained.target->identity.key.tx, key.tx - 1);
            }
        }
        ASSERT_TRUE(owner.StageTarget(manifest));
        ASSERT_TRUE(owner.StageTarget(manifest));
        EXPECT_EQ(owner.State().target_serial, serial);
        EXPECT_EQ(owner.State().committed_generation, 1u);
        const auto observed = HandoffObserve(owner, key);
        ASSERT_TRUE(observed.target);
        if (observed.target) {
            EXPECT_EQ(observed.target->identity, current.wanted.identity);
        }
        if (publish) {
            ASSERT_TRUE(HandoffSettle(owner, manifest.tiles, Backend(calls)));
            ASSERT_TRUE(owner.TryPromote());
            EXPECT_EQ(owner.State().serving_serial, serial);
            EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, key).serving_coverage));
        }
        for (const auto& stats : owner.Memory())
            EXPECT_LE(stats.bytes_total, stats.limit);
    }
    EXPECT_EQ(calls, 0u);
    owner.CancelAndDrain();
    EXPECT_EQ(owner.State().target_serial, 0u);
    auto rebound = HandoffManifest(1, std::span(&fallback, 1));
    rebound.caves = caves;
    rebound.numeric = numeric;
    ASSERT_TRUE(owner.StageTarget(rebound));
}
INSTANTIATE_TEST_SUITE_P(
    AllTiers,
    FarVolumeHandoffTraversal,
    ::testing::Combine(::testing::Values(std::uint8_t{1},
                                         std::uint8_t{2},
                                         std::uint8_t{3},
                                         std::uint8_t{4},
                                         std::uint8_t{5}),
                       ::testing::Bool(),
                       ::testing::Values(std::size_t{2}, std::size_t{3}, std::size_t{6}),
                       ::testing::Values(FarCaveMode::BandLimited, FarCaveMode::BoxFiltered),
                       ::testing::Values(FarVolumeNumericProfile::RawFloat,
                                         FarVolumeNumericProfile::LegacySigned16)));

TEST(FarVolumeHandoff, ReclamationPreservesCollidingIncomingKeysAndRetainedSpanHistory) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = Limits();
    limits.entry_slots.fill(2);
    FarVolumeHandoff owner(jobs, *memory, limits);
    // These keys share a bucket in the four-bucket table. Removing the first
    // must leave the second reachable, even before its incoming turn is staged.
    const std::array original{HandoffInput(memory, {5, 0, 0}, 1, false),
                              HandoffInput(memory, {5, 3, 0}, 1, false, -512, 512)};
    auto initial = HandoffManifest(1, original);
    ASSERT_TRUE(owner.StageTarget(initial));
    const std::array incoming{HandoffInput(memory, {5, 4, 0}, 1, false), original[1]};
    auto replacement = HandoffManifest(2, incoming);
    replacement.committed_generation = 1;
    ASSERT_TRUE(owner.StageTarget(replacement));
    ASSERT_TRUE(owner.StageTarget(replacement));
    EXPECT_FALSE(owner.Observe({5, 0, 0}));
    auto retained = HandoffObserve(owner, {5, 3, 0});
    ASSERT_TRUE(retained.target);
    if (retained.target) {
        EXPECT_EQ(retained.target->intent, original[1].wanted.intent);
    }
    // Removing a key does not discard its history while a descriptor is idle.
    replacement.publication_serial = 3;
    replacement.tiles = std::span(incoming).first(1);
    ASSERT_TRUE(owner.StageTarget(replacement));
    const std::array narrower{HandoffInput(memory, {5, 3, 0}, 2, false)};
    auto regression = HandoffManifest(4, narrower);
    regression.committed_generation = 2;
    const auto used = memory->Pool(5)->used();
    EXPECT_FALSE(owner.StageTarget(regression));
    EXPECT_EQ(owner.State().target_serial, 3u);
    EXPECT_EQ(memory->Pool(5)->used(), used);
    // Retained history also forbids changed metadata under an equal identity.
    auto changed = original;
    changed[1].wanted.build_headroom_bytes = 1;
    regression.tiles = std::span(changed).last(1);
    regression.committed_generation = 1;
    EXPECT_FALSE(owner.StageTarget(regression));
    EXPECT_EQ(owner.State().target_serial, 3u);
    regression.tiles = std::span(original).last(1);
    ASSERT_TRUE(owner.StageTarget(regression));
    retained = HandoffObserve(owner, {5, 3, 0});
    ASSERT_TRUE(retained.target);
    if (retained.target) {
        EXPECT_EQ(retained.target->intent, original[1].wanted.intent);
    }
}

TEST(FarVolumeHandoff, ReclaimedDescriptorCannotIntegrateCancelledWorkerFromPreviousKey) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    auto limits = Limits();
    limits.entry_slots.fill(1);
    FarVolumeHandoff owner(jobs, *memory, limits, &gate);
    HandoffGateRelease const release{gate};
    auto original = std::array{HandoffInput(memory, {5, -1, 0}, 1, true)};
    std::weak_ptr<const FarFrozenObservation> const held = original[0].observation;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    const std::array replacement{HandoffInput(memory, {5, 1, 0}, 2, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, replacement)));
    original = {};
    EXPECT_FALSE(held.expired());
    EXPECT_FALSE(owner.Observe({5, -1, 0}));
    EXPECT_FALSE(owner.TryPromote());
    gate.Release();
    std::size_t calls = 0;
    ASSERT_TRUE(HandoffSettle(owner, replacement, Backend(calls)));
    EXPECT_TRUE(held.expired());
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(calls, 0u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, 0u);
    EXPECT_TRUE(HandoffDraws(owner).empty());
    EXPECT_FALSE(owner.Observe({5, -1, 0}));
    EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, {5, 1, 0}).serving_coverage));
}

TEST(FarVolumeHandoff, ExplicitRetirementDoesNotWaitForOrResurrectCancelledAuthority) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    auto original = std::array{HandoffInput(memory, {5, -1, 0}, 1, true, -512, 512)};
    std::weak_ptr<const FarFrozenObservation> const held = original[0].observation;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    const std::array replacement{HandoffInput(memory, {5, 1, 0}, 2, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, replacement)));
    original = {};
    EXPECT_FALSE(held.expired());
    EXPECT_EQ(owner.RetireIdleHistory(), 1u); // Returns while the cancelled worker is held.
    EXPECT_FALSE(held.expired());
    const std::array returned{HandoffInput(memory, {5, -1, 0}, 3, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, returned)));
    gate.Release();
    std::size_t calls = 0;
    ASSERT_TRUE(HandoffSettle(owner, returned, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_TRUE(held.expired());
    EXPECT_EQ(calls, 0u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, 0u);
    EXPECT_TRUE(HandoffDraws(owner).empty());
    const auto observed = HandoffObserve(owner, {5, -1, 0});
    ASSERT_TRUE(observed.serving);
    if (observed.serving) {
        EXPECT_EQ(observed.serving->identity, returned[0].wanted.identity);
    }
}

TEST(FarVolumeHandoff, RetiredIdentityCanReturnWithNarrowerIntentBeforeCancelledWorkerDrains) {
    for (const std::size_t result_slots : {1u, 2u}) {
        SCOPED_TRACE(result_slots);
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        HandoffWorkerGate gate;
        auto limits = Limits();
        limits.queues[4].result_slots = result_slots;
        FarVolumeHandoff owner(jobs, *memory, limits, &gate);
        HandoffGateRelease const release{gate};
        const std::array original{HandoffInput(memory, {5, -1, 0}, 1, false, -512, 512)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
        gate.Arm();
        ASSERT_EQ(owner.AdvanceFrame(0, 0, {1, 0, 0}, {}).dispatched, 1u);
        ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
        const std::array replacement{HandoffInput(memory, {5, 1, 0}, 1, false)};
        auto manifest = HandoffManifest(2, replacement);
        manifest.committed_generation = 1;
        ASSERT_TRUE(owner.StageTarget(manifest));
        ASSERT_EQ(owner.RetireIdleHistory(), 1u);
        auto returned = original;
        returned[0].wanted.intent.extra_span = FarVolumeCoverageSpan{-256, 64};
        ASSERT_EQ(returned[0].wanted.identity, original[0].wanted.identity);
        ASSERT_NE(returned[0].wanted.intent, original[0].wanted.intent);
        manifest = HandoffManifest(3, returned);
        manifest.committed_generation = 1;
        ASSERT_TRUE(owner.StageTarget(manifest));
        const auto waiting = owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
        EXPECT_EQ(waiting.build_attempts, result_slots == 1 ? 0u : 1u);
        EXPECT_EQ(waiting.dispatched, 0u);
        EXPECT_EQ(waiting.rejected, 0u);
        const auto pending = HandoffObserve(owner, {5, -1, 0});
        EXPECT_EQ(pending.target_eligibility,
                  result_slots == 1 ? FarVolumeEligibility::Wanted : FarVolumeEligibility::Pending);
        EXPECT_FALSE(pending.target_build_failure);
        EXPECT_FALSE(owner.TryPromote());
        gate.Release();
        std::size_t calls = 0;
        ASSERT_TRUE(HandoffSettle(owner, returned, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        EXPECT_EQ(owner.State().serving_serial, 3u);
        EXPECT_EQ(calls, 0u);
        const auto serving = HandoffObserve(owner, {5, -1, 0});
        ASSERT_TRUE(serving.serving);
        if (serving.serving) {
            EXPECT_EQ(serving.serving->identity, returned[0].wanted.identity);
            EXPECT_EQ(serving.serving->intent, returned[0].wanted.intent);
        }
        EXPECT_TRUE(IsFarTileCovering(serving.serving_coverage));
    }
}

TEST(FarVolumeHandoff, SpanHistorySurvivesRangeRemovalAndRefusesRegression) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, false, -512, 512)};
    const std::array b{HandoffInput(memory, {5, 1, 0}, 2, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    std::size_t calls = 0;
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    EXPECT_TRUE(IsFarTileCovering(HandoffObserve(owner, {5, 0, 0}).serving_coverage));
    EXPECT_EQ(owner.RetireIdleHistory(), 0u); // Serving-only and target-only keys both survive.
    ASSERT_TRUE(HandoffSettle(owner, b, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_FALSE(owner.Observe({5, 0, 0}));
    const std::array c{HandoffInput(memory, {5, 0, 0}, 3, false)};
    const auto used = memory->Pool(5)->used();
    EXPECT_FALSE(owner.StageTarget(HandoffManifest(3, c)));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::SpanRejected);
    EXPECT_EQ(owner.State().serving_serial, 2u);
    EXPECT_EQ(owner.State().target_serial, 2u);
    EXPECT_EQ(memory->Pool(5)->used(), used);
    EXPECT_EQ(owner.RetireIdleHistory(), 1u);
    EXPECT_EQ(owner.RetireIdleHistory(), 0u);
    EXPECT_EQ(memory->Pool(5)->used(), used);
    auto invalid = HandoffManifest(1, c);
    EXPECT_FALSE(owner.StageTarget(invalid));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::InvalidRequests);
    invalid = HandoffManifest(3, c);
    invalid.world_epoch = 2;
    EXPECT_FALSE(owner.StageTarget(invalid));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::InvalidRequests);
    invalid = HandoffManifest(3, c);
    invalid.committed_generation = 1;
    EXPECT_FALSE(owner.StageTarget(invalid));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::ImmutableAuthorityUnavailable);
    EXPECT_EQ(owner.State().serving_serial, 2u);
    EXPECT_EQ(owner.State().target_serial, 2u);
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, c)));
    ASSERT_TRUE(HandoffSettle(owner, c, Backend(calls)));
    EXPECT_TRUE(owner.TryPromote());
    const auto returned = HandoffObserve(owner, {5, 0, 0});
    ASSERT_TRUE(returned.serving);
    if (returned.serving) {
        EXPECT_EQ(returned.serving->identity, c[0].wanted.identity);
    }
}

TEST(FarVolumeHandoff, ExpiredFrozenObserverRetainsControlChargeUntilItsOwnRelease) {
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto input = HandoffInput(memory, {5, 0, 0}, 1, false);
    ASSERT_TRUE(input.observation);
    if (!input.observation)
        return;
    const auto payload = input.observation->payload_bytes();
    const auto used = memory->Pool(5)->used();
    std::weak_ptr<const FarFrozenObservation> observer = input.observation;
    input = {};
    EXPECT_TRUE(observer.expired());
    EXPECT_GT(memory->Pool(5)->used(), 0u);
    EXPECT_LT(memory->Pool(5)->used(), used - payload);
    observer.reset();
    for (std::size_t tier = 1; tier <= kFarTierCount; ++tier)
        EXPECT_EQ(memory->Pool(tier)->used(), 0u);
}

TEST(FarVolumeHandoff, WorldSwapDrainsServingStagedAndHeldAuthorityExactlyOnce) {
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    auto owner = std::make_unique<FarVolumeHandoff>(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    auto a = std::array{HandoffInput(memory, {5, 0, 0}, 1, true),
                        HandoffInput(memory, {5, 1, 0}, 1, true)};
    std::size_t creates = 0, destroys = 0;
    class Counted final : public FarVolumeGpuAllocation {
    public:
        Counted(std::uint64_t n, std::size_t& d)
            : count_(n)
            , destroys_(d) {}
        ~Counted() override {
            ++destroys_;
        }
        std::uint64_t bytes() const noexcept override {
            return count_;
        }

    private:
        std::uint64_t count_;
        std::size_t& destroys_;
    };
    const FarVolumeUploadBackend backend = [&](const auto& mesh) {
        ++creates;
        return std::make_unique<Counted>(mesh.vertices.size() * sizeof(FarTileVertex) +
                                             mesh.indices.size() * sizeof(std::uint32_t),
                                         destroys);
    };
    ASSERT_TRUE(owner->StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(*owner, a, backend));
    ASSERT_TRUE(owner->TryPromote());
    auto b = std::array{HandoffInput(memory, {5, 0, 0}, 2, true),
                        HandoffInput(memory, {5, 1, 0}, 2, true)};
    std::weak_ptr<const FarFrozenObservation> held = b[0].observation;
    ASSERT_TRUE(owner->StageTarget(HandoffManifest(2, b)));
    gate.Arm();
    owner->AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    ASSERT_TRUE(HandoffSettle(*owner, std::span(b).last(1), backend));
    EXPECT_GT(HandoffObserve(*owner, {5, 1, 0}).staged_gpu_bytes, 0u);
    EXPECT_GT(HandoffObserve(*owner, {5, 0, 0}).serving_gpu_bytes, 0u);
    a = {};
    b = {};
    EXPECT_FALSE(held.expired());
    // A helper releases the admitted scratch barrier so drain can join it.
    // Authority remains owned until every queue has joined.
    std::jthread const releaser([&] { gate.Release(); });
    owner->CancelAndDrain();
    EXPECT_TRUE(held.expired());
    EXPECT_EQ(destroys, creates);
    EXPECT_EQ(owner->State().target_serial, 0u);
    EXPECT_TRUE(HandoffDraws(*owner).empty());
    owner.reset();
    // The expired observer still owns the charged shared control allocation.
    // Release it only after checking that drain destroyed the image itself.
    held.reset();
    for (std::size_t i = 1; i <= kFarTierCount; ++i)
        EXPECT_EQ(memory->Pool(i)->used(), 0u);
}

TEST(FarVolumeHandoff, BuildAndConversionFailuresKeepServingAndLatchUntilNewPublication) {
    for (const bool conversion : {false, true}) {
        JobSystem jobs;
        jobs.startup(1);
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        HandoffWorkerGate upstream;
        auto limits = Limits();
        limits.queues[4].max_converted_bytes = 128ULL * 1024;
        FarVolumeHandoff owner(jobs, *memory, limits, &upstream);
        const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
        std::size_t calls = 0;
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
        ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        const auto before = HandoffDraws(owner);
        const std::array b{HandoffInput(memory, {5, 0, 0}, 2, true, -256, 64, false, conversion)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
        upstream.RefuseNextAllocation(!conversion);
        std::size_t completed = 0;
        ASSERT_TRUE(HandoffWait([&] {
            const auto frame =
                owner.AdvanceFrame(0, 0, {1, 1, 32ULL * 1024 * 1024}, Backend(calls));
            CheckFrameWork(frame);
            completed += frame.tiers[4].completed;
            return HandoffObserve(owner, {5, 0, 0}).target_eligibility ==
                   FarVolumeEligibility::RequestRejected;
        }));
        EXPECT_EQ(completed, 1u); // Compile/conversion failure is collected once.
        EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).target_build_failure,
                  conversion ? FarVolumeBuildStatus::ConvertRefused
                             : FarVolumeBuildStatus::CompileRefused);
        EXPECT_FALSE(owner.TryPromote());
        const auto after = HandoffDraws(owner);
        ASSERT_EQ(after.size(), 1u);
        EXPECT_EQ(after[0].identity, before[0].identity);
        EXPECT_EQ(after[0].request, before[0].request);
        EXPECT_EQ(after[0].resource, before[0].resource);
        EXPECT_EQ(
            owner.AdvanceFrame(0, 0, {1, 1, 32ULL * 1024 * 1024}, Backend(calls)).build_attempts,
            0u);
        EXPECT_TRUE(owner.StageTarget(HandoffManifest(2, b))); // Idempotence never retries.
        EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).target_eligibility,
                  FarVolumeEligibility::RequestRejected);
        if (!conversion) {
            auto retry = HandoffManifest(3, b);
            retry.committed_generation = 2;
            ASSERT_TRUE(owner.StageTarget(retry));
            ASSERT_TRUE(HandoffSettle(owner, b, Backend(calls)));
            ASSERT_TRUE(owner.TryPromote());
            EXPECT_EQ(owner.State().serving_serial, 3u);
        }
    }
}

TEST(FarVolumeHandoff, UnchargedOrForeignWaterAndForeignCapturePoolsAreRefused) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    auto input = std::array{HandoffInput(memory, {5, 0, 0}, 1, false)};
    auto original = input;
    input[0].wanted.water = std::make_shared<const FarWorldFrozenWaterObservation>(
        input[0].observation, input[0].wanted.identity.key);
    EXPECT_FALSE(owner.StageTarget(HandoffManifest(1, input)));
    input = original;
    auto foreign_memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto foreign = HandoffInput(foreign_memory, {5, 0, 0}, 1, false);
    input[0].wanted.water = foreign.wanted.water;
    EXPECT_FALSE(owner.StageTarget(HandoffManifest(1, input)));
    input[0] = foreign;
    EXPECT_FALSE(owner.StageTarget(HandoffManifest(1, input)));
    EXPECT_EQ(owner.State().target_serial, 0u);
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
}

TEST(FarVolumeHandoff, IdenticalImmutableWorkSurvivesPublicationSerialOnlySupersession) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    auto next = HandoffManifest(2, a);
    next.committed_generation = 1;
    ASSERT_TRUE(owner.StageTarget(next));
    EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).target_eligibility, FarVolumeEligibility::Building);
    gate.Release();
    std::size_t calls = 0;
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    EXPECT_EQ(calls, 1u);
    ASSERT_TRUE(owner.TryPromote());
    next.publication_serial = 3;
    const auto used = memory->Pool(5)->used();
    ASSERT_TRUE(owner.StageTarget(next));
    EXPECT_EQ(memory->Pool(5)->used(), used);
    EXPECT_EQ(owner.AdvanceFrame(0, 0, {1, 1, 32ULL * 1024 * 1024}, Backend(calls)).build_attempts,
              0u);
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, HandoffObserve(owner, {5, 0, 0}).serving_gpu_bytes);
}

TEST(FarVolumeHandoff, CollidingObservationsDiscardQueuedCompletedAndStagedMeshes) {
    JobSystem jobs;
    const auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
    const FarTileKey key{5, 0, 0};
    const auto wanted = Wanted(key);
    FarHandoffTileInput wet, changed;
    ASSERT_NO_FATAL_FAILURE(CaptureCollidingHandoffInput(pool, wanted, false, wet));
    ASSERT_NO_FATAL_FAILURE(CaptureCollidingHandoffInput(pool, wanted, true, changed));
    ASSERT_EQ(wet.wanted.identity, changed.wanted.identity);
    ASSERT_EQ(wet.wanted.water_bound, changed.wanted.water_bound);
    ASSERT_NE(wet.observation->WaterSample(0, 0, 0), changed.observation->WaterSample(0, 0, 0));
    const auto first = HandoffManifest(1, {&wet, 1});
    auto next = HandoffManifest(1, {&changed, 1});
    next.publication_serial = 2;
    for (const auto prior : {FarVolumeEligibility::Building,
                             FarVolumeEligibility::Ready,
                             FarVolumeEligibility::Settled}) {
        SCOPED_TRACE(static_cast<int>(prior));
        FarVolumeHandoff owner(jobs, *memory, Limits());
        std::size_t uploads = 0;
        ASSERT_TRUE(owner.StageTarget(first));
        ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
        if (prior == FarVolumeEligibility::Ready) {
            ASSERT_EQ(owner.AdvanceFrame(0, 0, {}, {}).completed, 1u);
        }
        if (prior == FarVolumeEligibility::Settled) {
            ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads)).uploaded, 1u);
        }
        ASSERT_EQ(HandoffObserve(owner, key).target_eligibility, prior);
        ASSERT_TRUE(owner.StageTarget(next));
        const auto pending = HandoffObserve(owner, key);
        EXPECT_EQ(pending.target_eligibility, FarVolumeEligibility::Wanted);
        EXPECT_EQ(pending.ready_upload_bytes, 0u);
        EXPECT_EQ(pending.staged_gpu_bytes, 0u);
        EXPECT_FALSE(owner.TryPromote());
        ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
        ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads)).uploaded, 1u);
        ASSERT_TRUE(owner.TryPromote());
        EXPECT_EQ(HandoffObserve(owner, key).serving_water_indices, (kFarWorldWaterCells - 1) * 6);
    }
}

TEST(FarVolumeHandoff, CollisionReplacementDiagnosticsReportStaleServingUntilPromotion) {
    JobSystem jobs;
    const auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
    const FarTileKey key{5, 0, 0};
    const auto wanted = Wanted(key);
    FarHandoffTileInput wet, changed;
    ASSERT_NO_FATAL_FAILURE(CaptureCollidingHandoffInput(pool, wanted, false, wet));
    ASSERT_NO_FATAL_FAILURE(CaptureCollidingHandoffInput(pool, wanted, true, changed));
    ASSERT_EQ(wet.wanted.identity, changed.wanted.identity);
    ASSERT_EQ(wet.wanted.water_bound, changed.wanted.water_bound);
    ASSERT_NE(wet.observation->WaterSample(0, 0, 0), changed.observation->WaterSample(0, 0, 0));

    FarVolumeHandoff owner(jobs, *memory, Limits());
    std::size_t uploads = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, {&wet, 1})));
    ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads)).uploaded, 1u);
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_FALSE(HandoffTileDiagnosticJson(owner, key)["serving_older_than_target"].get<bool>());

    auto next = HandoffManifest(1, {&changed, 1});
    next.publication_serial = 2;
    ASSERT_TRUE(owner.StageTarget(next));
    // Equal identities with different water geometry must report stale serving
    // throughout build and staged upload until promotion replaces the mesh.
    const auto wanted_json = HandoffTileDiagnosticJson(owner, key);
    EXPECT_EQ(wanted_json["serving"], wanted_json["target"]);
    EXPECT_TRUE(wanted_json["serving_older_than_target"].get<bool>());
    ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {}, {}).completed, 1u);
    EXPECT_TRUE(HandoffTileDiagnosticJson(owner, key)["serving_older_than_target"].get<bool>());
    ASSERT_EQ(owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads)).uploaded, 1u);
    const auto staged_json = HandoffTileDiagnosticJson(owner, key);
    EXPECT_TRUE(staged_json["serving_older_than_target"].get<bool>());
    EXPECT_EQ(staged_json["serving_water_indices"], kFarWorldWaterCells * 6);
    EXPECT_EQ(staged_json["target_water_indices"], (kFarWorldWaterCells - 1) * 6);

    ASSERT_TRUE(owner.TryPromote());
    const auto promoted_json = HandoffTileDiagnosticJson(owner, key);
    EXPECT_FALSE(promoted_json["serving_older_than_target"].get<bool>());
    EXPECT_EQ(promoted_json["serving_water_indices"], (kFarWorldWaterCells - 1) * 6);
    EXPECT_EQ(uploads, 2u);
}

TEST(FarVolumeHandoff, ChangedFinerAllocationRetiresAtFallbackThenArrivesWithoutResurrection) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true),
                       HandoffInput(memory, {4, 0, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_GT(owner.Memory()[3].bytes_gpu, 0u);
    const std::array b{HandoffInput(memory, {5, 0, 0}, 2, false),
                       HandoffInput(memory, {4, 0, 0}, 2, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] {
        owner.AdvanceFrame(0, 0, {0, 1, 32ULL * 1024 * 1024}, Backend(calls));
        return IsFarTileCovering(HandoffObserve(owner, {5, 0, 0}).target_coverage);
    }));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_FALSE(HandoffObserve(owner, {4, 0, 0}).serving);
    EXPECT_EQ(owner.Memory()[3].bytes_gpu, 0u);
    EXPECT_TRUE(HandoffDraws(owner).empty());
    gate.Release();
    ASSERT_TRUE(HandoffSettle(owner, std::span(b).last(1), Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.State().last_promotion, FarHandoffPromotion::FinerArrival);
    EXPECT_EQ(owner.State().serving_serial, 2u);
    const auto draws = HandoffDraws(owner);
    ASSERT_EQ(draws.size(), 1u);
    EXPECT_EQ(draws[0].identity, b[1].wanted.identity);
    EXPECT_NE(draws[0].identity, a[1].wanted.identity);
}

TEST(FarVolumeHandoff, MeasuredSingleGenerationBudgetRefusesCaptureOverlapAndKeepsServing) {
    JobSystem jobs;
    jobs.startup(1);
    std::uint64_t single_peak = 0;
    {
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true)};
        std::size_t calls = 0;
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
        ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
        ASSERT_TRUE(owner.TryPromote());
        single_peak = memory->Pool(5)->peak();
    }
    auto budgets = Budgets();
    budgets.bytes[4] = single_peak;
    auto memory = std::make_shared<FarVolumeTierMemory>(budgets);
    FarVolumeHandoff owner(jobs, *memory, Limits());
    auto a = std::array{HandoffInput(memory, {5, 0, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    a = {}; // The serving manifest is the remaining authority owner.
    const auto before = HandoffDraws(owner);
    const auto used = memory->Pool(5)->used();
    FarFrozenCaptureError error = FarFrozenCaptureError::None;
    const std::array b{HandoffInput(memory, {5, 0, 0}, 2, true, -256, 64, false, false, &error)};
    EXPECT_EQ(error, FarFrozenCaptureError::ByteLimit);
    EXPECT_FALSE(b[0].observation);
    EXPECT_FALSE(owner.StageTarget(HandoffManifest(2, b)));
    EXPECT_EQ(memory->Pool(5)->limit(), single_peak);
    EXPECT_EQ(memory->Pool(5)->used(), used);
    EXPECT_EQ(owner.State().serving_serial, 1u);
    EXPECT_EQ(owner.State().target_serial, 1u);
    const auto after = HandoffDraws(owner);
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after[0].identity, before[0].identity);
    EXPECT_EQ(after[0].resource, before[0].resource);
    EXPECT_EQ(calls, 1u);
}

TEST(FarVolumeHandoff, SupersededStagedPairsReleaseWhileServingAndRunningInputsStay) {
    JobSystem jobs;
    jobs.startup(2);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    HandoffWorkerGate gate;
    FarVolumeHandoff owner(jobs, *memory, Limits(), &gate);
    HandoffGateRelease const release{gate};
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, true),
                       HandoffInput(memory, {5, 1, 0}, 1, true)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    const auto serving = HandoffDraws(owner);
    const auto gpu = owner.Memory()[4].bytes_gpu;
    auto b = std::array{HandoffInput(memory, {5, 0, 0}, 2, true),
                        HandoffInput(memory, {5, 1, 0}, 2, true)};
    std::weak_ptr<const FarFrozenObservation> const held = b[0].observation;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    gate.Arm();
    owner.AdvanceFrame(0, 0, {1, 0, 0}, {});
    ASSERT_TRUE(HandoffWait([&] { return gate.Entered(); }));
    ASSERT_TRUE(HandoffSettle(owner, std::span(b).last(1), Backend(calls)));
    EXPECT_GT(owner.Memory()[4].bytes_gpu, gpu);
    const std::array c{HandoffInput(memory, {5, 0, 0}, 3, false),
                       HandoffInput(memory, {5, 1, 0}, 3, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, c)));
    b = {};
    EXPECT_FALSE(held.expired());
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, gpu);
    EXPECT_FALSE(owner.TryPromote());
    const auto during = HandoffDraws(owner);
    ASSERT_EQ(during.size(), serving.size());
    for (std::size_t i = 0; i < during.size(); ++i) {
        EXPECT_EQ(during[i].identity, serving[i].identity);
        EXPECT_EQ(during[i].resource, serving[i].resource);
    }
    const auto before = calls;
    gate.Release();
    ASSERT_TRUE(HandoffSettle(owner, c, Backend(calls)));
    EXPECT_TRUE(held.expired());
    EXPECT_EQ(calls, before);
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, 0u);
    EXPECT_TRUE(HandoffDraws(owner).empty());
}

TEST(FarVolumeHandoff, EmptyTerrainWithWetWaterCoversOnlyAsCombinedUploadedPair) {
    JobSystem jobs;
    jobs.startup(1);
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array a{HandoffInput(memory, {5, 0, 0}, 1, false)};
    std::size_t calls = 0;
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, a)));
    ASSERT_TRUE(HandoffSettle(owner, a, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    const std::array b{
        HandoffInput(memory, {5, 0, 0}, 2, false, -256, 64, false, false, nullptr, true)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(2, b)));
    ASSERT_TRUE(HandoffSettle(owner, b, Backend(calls)));
    EXPECT_EQ(calls, 1u);
    EXPECT_TRUE(HandoffDraws(owner).empty());
    const auto staged = HandoffObserve(owner, {5, 0, 0});
    EXPECT_EQ(staged.target_coverage.state, FarTileState::Uploaded);
    EXPECT_TRUE(staged.target_water_complete);
    EXPECT_FALSE(staged.target_water_known_dry);
    EXPECT_EQ(staged.target_terrain_indices, 0u);
    EXPECT_GT(staged.target_water_indices, 0u);
    ASSERT_TRUE(owner.TryPromote());
    const auto wet = HandoffObserve(owner, {5, 0, 0});
    EXPECT_EQ(wet.serving_water_indices, staged.target_water_indices);
    EXPECT_EQ(HandoffDraws(owner).size(), 1u);
    const std::array c{HandoffInput(memory, {5, 0, 0}, 3, false)};
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(3, c)));
    ASSERT_TRUE(HandoffSettle(owner, c, Backend(calls)));
    ASSERT_TRUE(owner.TryPromote());
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(owner.Memory()[4].bytes_gpu, 0u);
    EXPECT_TRUE(HandoffObserve(owner, {5, 0, 0}).serving_water_known_dry);
    EXPECT_TRUE(HandoffDraws(owner).empty());
}

namespace {
// Capacities below are stress inputs within the existing 512-entry renderer
// contract. Image/pool limits and the established capture helpers stay intact.
FarVolumeResidencyLimits AdmissionLimits(std::size_t count) {
    auto limits = Limits();
    limits.entry_slots.fill(count);
    for (auto& queue : limits.queues)
        queue.descriptor_slots = count;
    return limits;
}
void CheckAdmissionWork(const FarVolumeAdmissionWork& work, std::size_t count) {
    // A deterministic comparison envelope, not a time or production work limit.
    // Pairwise validation/retirement at 512 keys exceeds this envelope.
    const auto levels = static_cast<std::size_t>(std::bit_width(count)) + 1;
    EXPECT_LE(work.key_comparisons, 12 * count * levels);
    EXPECT_LE(work.descriptor_visits, 12 * count);
}
class AdmissionAllocationObserver final : public std::pmr::memory_resource {
public:
    std::size_t Allocations() const noexcept {
        return allocations_;
    }

private:
    std::size_t allocations_ = 0;
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        ++allocations_;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override {
        std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};
std::vector<FarTileKey> HandoffTargetOrder(FarVolumeHandoff& owner) {
    std::vector<FarTileKey> keys;
    owner.VisitObservations(
        [](void* context, const FarTileKey& key, const FarHandoffTileObservation& observation) {
            if (observation.target)
                static_cast<std::vector<FarTileKey>*>(context)->push_back(key);
        },
        &keys);
    return keys;
}
std::vector<FarTileKey> AdmissionCollisionKeys() {
    const auto mix = [](std::uint64_t value) {
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    };
    std::vector<FarTileKey> keys;
    // Fixed candidate bound; all 16 keys collide in the former 16-bucket
    // eight-entry index. Coordinates include both signs and remain exact.
    for (std::int64_t candidate = 0; candidate < 2048 && keys.size() < 16; ++candidate) {
        const auto x = candidate % 32 - 16, z = candidate / 32 - 32;
        if (((mix(static_cast<std::uint64_t>(x)) ^
              mix(static_cast<std::uint64_t>(z) + 0x9e3779b97f4a7c15ULL)) %
             16) == 0)
            keys.push_back({5, x, z});
    }
    return keys;
}
} // namespace

TEST(FarVolumeResidency, AdmissionScalePreservesOrderIdentityAndRefusalWithoutScratchGrowth) {
    for (const std::size_t count : {32u, 128u, 512u}) {
        SCOPED_TRACE(count);
        JobSystem jobs;
        FarVolumeTierMemory memory(Budgets());
        AdmissionAllocationObserver allocator;
        FarVolumeResidency owner(jobs, memory, AdmissionLimits(count), &allocator);
        EXPECT_FALSE(owner.Observe({0, 0, 0}));
        EXPECT_FALSE(owner.Observe({6, 0, 0}));
        EXPECT_FALSE(owner.Observe({5, 0, 0}));
        std::vector<FarVolumeWantedRequest> requests;
        for (std::uint8_t tier = 1; tier <= kFarTierCount; ++tier)
            for (std::size_t i = 0; i < count; ++i)
                requests.push_back(Wanted({tier, static_cast<std::int64_t>(i) - 256, -1}));
        const auto allocations = allocator.Allocations();
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        CheckAdmissionWork(owner.AdmissionWork(), requests.size());
        for (const auto& request : requests)
            EXPECT_EQ(Observation(owner, request.identity.key).desired, request.identity);
        std::reverse(requests.begin(), requests.end());
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        CheckAdmissionWork(owner.AdmissionWork(), requests.size());
        const auto before = owner.Snapshot();
        auto bad = requests;
        bad.back() = bad.front();
        EXPECT_FALSE(owner.ReplaceWanted(bad));
        CheckAdmissionWork(owner.AdmissionWork(), requests.size());
        bad = requests;
        bad.back().identity.key.tier = 0;
        EXPECT_FALSE(owner.ReplaceWanted(bad));
        bad = requests;
        bad.back().build_headroom_bytes = 1;
        EXPECT_FALSE(owner.ReplaceWanted(bad));
        for (std::size_t i = 0; i < before.size(); ++i) {
            const auto after = owner.Snapshot()[i];
            EXPECT_EQ(after.wanted, before[i].wanted);
            EXPECT_EQ(after.memory.bytes_total, before[i].memory.bytes_total);
        }
        for (auto& request : requests) {
            request.identity.key.tz = 1;
            request.intent.key.z = 1;
            ++request.identity.bake_generation;
        }
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        CheckAdmissionWork(owner.AdmissionWork(), requests.size());
        for (const auto& request : requests) {
            EXPECT_EQ(Observation(owner, request.identity.key).desired, request.identity);
            auto absent = request.identity.key;
            absent.tz = -1;
            EXPECT_FALSE(owner.Observe(absent));
        }
        EXPECT_EQ(allocator.Allocations(), allocations);
        ASSERT_TRUE(owner.ReplaceWanted({}));
        EXPECT_FALSE(owner.Observe(requests.front().identity.key));
        owner.CancelAndDrain();
        EXPECT_FALSE(owner.Observe(requests.back().identity.key));
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        CheckAdmissionWork(owner.AdmissionWork(), requests.size());
        EXPECT_EQ(allocator.Allocations(), allocations);
    }
}

TEST(FarVolumeResidency, AdmissionIndexSizeRefusalsUnwindBeforeAnyTierStorageEscapes) {
    JobSystem jobs;
    for (unsigned failure = 0; failure < 4; ++failure) {
        auto limits = AdmissionLimits(1);
        if (failure == 0)
            limits.entry_slots[0] = 0;
        else if (failure == 1)
            limits.queues[0].descriptor_slots = 0;
        else if (failure == 2)
            limits.queues[0].result_slots = 0;
        else {
            limits.entry_slots[0] = std::numeric_limits<std::size_t>::max();
            limits.queues[0].descriptor_slots = limits.entry_slots[0];
        }
        FarVolumeTierMemory memory(Budgets());
        if (failure < 3) {
            EXPECT_THROW(FarVolumeResidency(jobs, memory, limits), std::invalid_argument);
        } else {
            EXPECT_THROW(FarVolumeResidency(jobs, memory, limits), FarVolumeMemoryRefused);
        }
        for (std::size_t tier = 1; tier <= kFarTierCount; ++tier)
            EXPECT_EQ(memory.Pool(tier)->used(), 0u);
    }
}

TEST(FarVolumeHandoff, ExplicitRetirementBoundsAllTierHistoryWithoutAllocatingOrRemovingTargets) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    const auto limits = Limits();
    AdmissionAllocationObserver allocator;
    FarVolumeHandoff owner(jobs, *memory, limits, &allocator);
    const auto allocations = allocator.Allocations();
    EXPECT_EQ(owner.RetireIdleHistory(), 0u);
    // Traverse four times the per-tier capacity. No builds are dispatched: this
    // also covers retirement of omitted, never-published target descriptors.
    for (std::uint64_t serial = 1; serial <= 4 * limits.entry_slots[0]; ++serial) {
        SCOPED_TRACE(serial);
        std::array<FarHandoffTileInput, kFarTierCount> inputs{};
        for (std::uint8_t tier = 1; tier <= kFarTierCount; ++tier) {
            inputs[tier - 1] = HandoffInput(
                memory, {tier, -static_cast<std::int64_t>(serial), 0}, 1, false, -256, 128);
        }
        auto manifest = HandoffManifest(serial, inputs);
        manifest.committed_generation = 1;
        ASSERT_TRUE(owner.StageTarget(manifest));
        const auto before = owner.Memory();
        EXPECT_EQ(owner.RetireIdleHistory(), serial == 1 ? 0u : kFarTierCount);
        EXPECT_EQ(owner.RetireIdleHistory(), 0u);
        EXPECT_EQ(owner.State().target_serial, serial);
        EXPECT_EQ(owner.State().serving_serial, 0u);
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
        ASSERT_TRUE(owner.StageTarget(manifest)); // Sorted index still finds every target.
        for (std::uint8_t tier = 1; tier <= kFarTierCount; ++tier) {
            const auto observed = HandoffObserve(owner, inputs[tier - 1].wanted.identity.key);
            ASSERT_TRUE(observed.target);
            if (observed.target) {
                EXPECT_EQ(observed.target->identity, inputs[tier - 1].wanted.identity);
                EXPECT_EQ(observed.target->intent, inputs[tier - 1].wanted.intent);
            }
            EXPECT_EQ(owner.Memory()[tier - 1].bytes_total, before[tier - 1].bytes_total);
            EXPECT_LE(owner.Memory()[tier - 1].bytes_total, before[tier - 1].limit);
        }
        EXPECT_EQ(allocator.Allocations(), allocations);
    }
    // The first tile's wider span has been retired in every tier, so neither
    // its old intent nor resolved span can reject a fresh, narrower residency.
    std::array<FarHandoffTileInput, kFarTierCount> returned{};
    for (std::uint8_t tier = 1; tier <= kFarTierCount; ++tier) {
        returned[tier - 1] = HandoffInput(memory, {tier, -1, 0}, 1, false);
    }
    auto manifest = HandoffManifest(4 * limits.entry_slots[0] + 1, returned);
    manifest.committed_generation = 1;
    EXPECT_TRUE(owner.StageTarget(manifest));
    EXPECT_EQ(owner.RetireIdleHistory(), kFarTierCount);
    EXPECT_EQ(allocator.Allocations(), allocations);
    owner.CancelAndDrain();
    EXPECT_EQ(owner.RetireIdleHistory(), 0u);
}

TEST(FarVolumeHandoff, AdmissionCollisionSupersessionKeepsSlotsAndIdempotenceWithoutScratchGrowth) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    auto limits = AdmissionLimits(8);
    AdmissionAllocationObserver allocator;
    FarVolumeHandoff owner(jobs, *memory, limits, &allocator);
    EXPECT_FALSE(owner.Observe({0, 0, 0}));
    EXPECT_FALSE(owner.Observe({6, 0, 0}));
    EXPECT_FALSE(owner.Observe({5, 0, 0}));
    const auto keys = AdmissionCollisionKeys();
    ASSERT_EQ(keys.size(), 16u);
    std::vector<FarHandoffTileInput> original, replacement;
    for (std::size_t i = 0; i < 8; ++i) {
        original.push_back(HandoffInput(memory, keys[i], 1, false));
        replacement.push_back(HandoffInput(memory, keys[i + 8], 1, false));
        ASSERT_TRUE(original.back().observation);
        ASSERT_TRUE(replacement.back().observation);
    }
    const auto allocations = allocator.Allocations();
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    CheckAdmissionWork(owner.AdmissionWork(), std::size_t{5} * 8);
    const auto order = HandoffTargetOrder(owner);
    ASSERT_EQ(order.size(), original.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        EXPECT_EQ(order[i], original[i].wanted.identity.key);
    std::reverse(original.begin(), original.end());
    const auto before = owner.Memory();
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    EXPECT_EQ(HandoffTargetOrder(owner), order);
    EXPECT_EQ(owner.State().target_serial, 1u);
    auto bad = replacement;
    bad.back().observation.reset();
    auto next = HandoffManifest(2, bad);
    next.committed_generation = 1;
    EXPECT_FALSE(owner.StageTarget(next));
    EXPECT_EQ(HandoffTargetOrder(owner), order);
    bad = replacement;
    bad.back() = bad.front();
    next.tiles = bad;
    EXPECT_FALSE(owner.StageTarget(next));
    EXPECT_EQ(HandoffTargetOrder(owner), order);
    for (std::size_t i = 0; i < before.size(); ++i)
        EXPECT_EQ(owner.Memory()[i].bytes_total, before[i].bytes_total);
    std::rotate(replacement.begin(), replacement.begin() + 3, replacement.end());
    next.tiles = replacement;
    ASSERT_TRUE(owner.StageTarget(next));
    CheckAdmissionWork(owner.AdmissionWork(), std::size_t{5} * 8);
    EXPECT_EQ(owner.State().target_serial, 2u);
    const auto replaced_order = HandoffTargetOrder(owner);
    ASSERT_EQ(replaced_order.size(), replacement.size());
    for (std::size_t i = 0; i < replaced_order.size(); ++i)
        EXPECT_EQ(replaced_order[i], replacement[i].wanted.identity.key);
    for (const auto& input : original)
        EXPECT_FALSE(owner.Observe(input.wanted.identity.key));
    std::reverse(replacement.begin(), replacement.end());
    next.tiles = replacement;
    ASSERT_TRUE(owner.StageTarget(next));
    EXPECT_EQ(HandoffTargetOrder(owner), replaced_order);
    next.publication_serial = 1;
    EXPECT_FALSE(owner.StageTarget(next));
    EXPECT_EQ(HandoffTargetOrder(owner), replaced_order);
    next.publication_serial = 3;
    next.tiles = {};
    EXPECT_FALSE(owner.StageTarget(next));
    EXPECT_EQ(owner.State().target_serial, 2u);
    EXPECT_EQ(allocator.Allocations(), allocations);
    owner.CancelAndDrain();
    EXPECT_TRUE(HandoffTargetOrder(owner).empty());
    EXPECT_FALSE(owner.Observe(keys.front()));
    ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, replacement)));
    EXPECT_EQ(allocator.Allocations(), allocations);
}

TEST(FarVolumeHandoff, AdmissionScaleLateDuplicatesAndInvalidSupportLeavePublishedTargetUntouched) {
    for (const std::size_t count : {8u, 64u, 512u}) {
        SCOPED_TRACE(count);
        JobSystem jobs;
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, AdmissionLimits(count));
        const std::array original{HandoffInput(memory, {5, 0, 0}, 1, false)};
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
        std::vector<FarHandoffTileInput> inputs(count, original[0]);
        // Only one captured image is retained. Incompatible support is refused;
        // the duplicate pass must still be bounded before authority admission.
        for (std::size_t i = 0; i < count; ++i) {
            const auto x = static_cast<std::int64_t>((i * 17) % count) - 256;
            inputs[i].wanted.identity.key.tx = x;
            inputs[i].wanted.intent.key.x = x;
        }
        const auto used = owner.Memory()[4].bytes_total;
        auto manifest = HandoffManifest(2, inputs);
        manifest.committed_generation = 1;
        EXPECT_FALSE(owner.StageTarget(manifest));
        CheckAdmissionWork(owner.AdmissionWork(), 5 * count);
        inputs.back() = inputs.front();
        EXPECT_FALSE(owner.StageTarget(manifest));
        EXPECT_GE(owner.AdmissionWork().key_comparisons, count - 1);
        EXPECT_LE(owner.AdmissionWork().key_comparisons,
                  12 * count * (static_cast<std::size_t>(std::bit_width(count)) + 1));
        CheckAdmissionWork(owner.AdmissionWork(), 5 * count);
        EXPECT_EQ(owner.State().target_serial, 1u);
        EXPECT_EQ(owner.Memory()[4].bytes_total, used);
        const auto retained = HandoffObserve(owner, {5, 0, 0});
        ASSERT_TRUE(retained.target);
        if (retained.target) {
            EXPECT_EQ(retained.target->identity, original[0].wanted.identity);
        }
        inputs.push_back(original[0]);
        manifest.tiles = inputs;
        EXPECT_FALSE(owner.StageTarget(manifest));
        EXPECT_EQ(owner.State().target_serial, 1u);
        EXPECT_EQ(owner.Memory()[4].bytes_total, used);
        ASSERT_TRUE(owner.StageTarget(HandoffManifest(1, original)));
    }
}

TEST_F(FarSessionPublicationTest, AggregateSamplingCapsRefuseWithoutReplacingCohorts) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array accepted{Tile(0), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, accepted, policy, capture_limits, transaction_samples, memory));
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture()->serial, 2u);
    const auto before = owner.Memory();
    const auto tier = FarTierAt(5);
    ASSERT_TRUE(tier.has_value());
    if (!tier.has_value()) {
        return;
    }
    const std::uint64_t side = tier->tile_edge_meters / tier->sample_spacing_meters + 3;
    const auto columns = side * side;
    const std::uint64_t vertical = 1024 / tier->sample_spacing_meters + 3;
    const FarFrozenCaptureWork::Counts first_tile{2 * columns, 4 * columns * vertical, 4 * columns};
    const std::array replacement{Fallback(), Tile(1)};
    for (unsigned cap = 0; cap < 3; ++cap) {
        auto aggregate = transaction_samples;
        if (cap == 0) {
            aggregate.height = first_tile.height;
        } else if (cap == 1) {
            aggregate.density = first_tile.density;
        } else {
            aggregate.water = first_tile.water;
        }
        EXPECT_FALSE(owner.StageSessionTarget(
            producer, *world, 7, replacement, policy, capture_limits, aggregate, memory));
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
        EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
        EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::WorkLimit);
        EXPECT_EQ(owner.State().target_serial, 1u);
        EXPECT_EQ(owner.State().serving_serial, 0u);
        EXPECT_FALSE(owner.Observe({1, 1, 0}).has_value());
        const auto after = owner.Memory();
        for (std::size_t tier_index = 0; tier_index < before.size(); ++tier_index) {
            EXPECT_EQ(after[tier_index].bytes_cpu, before[tier_index].bytes_cpu);
            EXPECT_EQ(after[tier_index].bytes_gpu, before[tier_index].bytes_gpu);
        }
    }
    for (unsigned missing = 0; missing < 3; ++missing) {
        auto aggregate = transaction_samples;
        if (missing == 0) {
            aggregate.height = 0;
        } else if (missing == 1) {
            aggregate.density = 0;
        } else {
            aggregate.water = 0;
        }
        EXPECT_FALSE(owner.StageSessionTarget(
            producer, *world, 7, replacement, policy, capture_limits, aggregate, memory));
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::MissingLimits);
        EXPECT_TRUE(owner.SessionCaptureFailure().ok());
        EXPECT_EQ(owner.State().target_serial, 1u);
    }
    EXPECT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, replacement, policy, capture_limits, transaction_samples, memory));
    EXPECT_TRUE(owner.SessionCaptureFailure().ok());
    EXPECT_EQ(owner.State().target_serial, 2u);
}

TEST_F(FarSessionPublicationTest, ParentSamplingCapsRefuseWithoutReplacingCohorts) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array accepted{Tile(0), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, accepted, policy, capture_limits, transaction_samples, memory));
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture()->serial, 2u);
    const auto before = owner.Memory();
    const auto tier = FarTierAt(5);
    ASSERT_TRUE(tier.has_value());
    if (!tier.has_value()) {
        return;
    }
    const std::uint64_t side = tier->tile_edge_meters / tier->sample_spacing_meters + 3;
    const auto columns = side * side;
    const std::uint64_t vertical = 1024 / tier->sample_spacing_meters + 3;
    const FarFrozenCaptureWork::Counts first_tile{2 * columns, 4 * columns * vertical, 4 * columns};
    const std::array replacement{Fallback(), Tile(1)};
    // The caller's transaction can already have spent its allowance before
    // this manifest, or have enough remaining for only the first tile.
    for (unsigned cap = 0; cap < 3; ++cap) {
        for (const bool exhausted : {true, false}) {
            auto parent_caps = transaction_samples;
            const auto remaining = cap == 0   ? first_tile.height
                                   : cap == 1 ? first_tile.density
                                              : first_tile.water;
            if (cap == 0) {
                parent_caps.height = exhausted ? 1 : remaining;
            } else if (cap == 1) {
                parent_caps.density = exhausted ? 1 : remaining;
            } else {
                parent_caps.water = exhausted ? 1 : remaining;
            }
            FarFrozenCaptureWork parent(parent_caps);
            if (exhausted) {
                ASSERT_TRUE(cap == 0   ? parent.ChargeHeight()
                            : cap == 1 ? parent.ChargeDensity()
                                       : parent.ChargeWater());
            }
            auto bounded = capture_limits;
            bounded.work = &parent;
            EXPECT_FALSE(owner.StageSessionTarget(
                producer, *world, 7, replacement, policy, bounded, transaction_samples, memory));
            EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
            EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
            EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::WorkLimit);
            const auto charged = parent.counts();
            EXPECT_EQ(cap == 0   ? charged.height
                      : cap == 1 ? charged.density
                                 : charged.water,
                      exhausted ? 1 : remaining);
            EXPECT_EQ(owner.State().target_serial, 1u);
            EXPECT_EQ(owner.State().serving_serial, 0u);
            EXPECT_FALSE(owner.Observe({1, 1, 0}).has_value());
            const auto retained = HandoffObserve(owner, {1, 0, 0});
            ASSERT_TRUE(retained.target.has_value());
            if (retained.target.has_value()) {
                EXPECT_EQ(retained.target->identity.key, accepted[0].wanted.identity.key);
            }
            const auto after = owner.Memory();
            for (std::size_t tier_index = 0; tier_index < before.size(); ++tier_index) {
                EXPECT_EQ(after[tier_index].bytes_cpu, before[tier_index].bytes_cpu);
                EXPECT_EQ(after[tier_index].bytes_gpu, before[tier_index].bytes_gpu);
            }
        }
    }
    FarFrozenCaptureWork parent(transaction_samples);
    auto bounded = capture_limits;
    bounded.work = &parent;
    EXPECT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, replacement, policy, bounded, transaction_samples, memory));
    EXPECT_GT(parent.counts().height, 2 * first_tile.height);
    EXPECT_GT(parent.counts().density, 0u);
    EXPECT_GT(parent.counts().water, 0u);
    EXPECT_TRUE(owner.SessionCaptureFailure().ok());
    EXPECT_EQ(owner.State().target_serial, 2u);
}

TEST_F(FarSessionPublicationTest, SamplingExpiryRemainsAdmissionFailureWithPreciseDetail) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array tiles{Tile(0), Fallback()};
    ASSERT_TRUE(owner.StageSessionTarget(
        producer, *world, 7, tiles, policy, capture_limits, transaction_samples, memory));
    const auto before = owner.Memory();
    struct Clock {
        mutable std::uint64_t ticks = 0;
        static std::uint64_t Now(const void* context) noexcept {
            return static_cast<const Clock*>(context)->ticks++;
        }
    } clock;
    auto bounded = capture_limits;
    bounded.deadline = {Clock::Now, &clock, 100};
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 7, tiles, policy, bounded, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
    EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
    EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_EQ(owner.State().target_serial, 1u);
    const auto after = owner.Memory();
    for (std::size_t tier_index = 0; tier_index < before.size(); ++tier_index) {
        EXPECT_EQ(after[tier_index].bytes_cpu, before[tier_index].bytes_cpu);
        EXPECT_EQ(after[tier_index].bytes_gpu, before[tier_index].bytes_gpu);
    }
    // A caller deadline remains binding even when the per-image deadline
    // allows more time. Cover expiry before sampling and during sampling.
    for (const std::uint64_t expiry : {0u, 100u}) {
        Clock parent_clock;
        FarFrozenCaptureWork parent(
            transaction_samples, nullptr, {Clock::Now, &parent_clock, expiry});
        bounded.work = &parent;
        bounded.deadline.expires_at = std::numeric_limits<std::uint64_t>::max();
        EXPECT_FALSE(owner.StageSessionTarget(
            producer, *world, 7, tiles, policy, bounded, transaction_samples, memory));
        EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
        EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
        EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::DeadlineExceeded);
        EXPECT_TRUE(parent.deadline_exceeded());
        EXPECT_EQ(owner.State().target_serial, 1u);
        EXPECT_EQ(owner.State().serving_serial, 0u);
        const auto retained = HandoffObserve(owner, {1, 0, 0});
        ASSERT_TRUE(retained.target.has_value());
        if (retained.target.has_value()) {
            EXPECT_EQ(retained.target->identity.key, tiles[0].wanted.identity.key);
        }
        const auto unchanged = owner.Memory();
        for (std::size_t tier_index = 0; tier_index < before.size(); ++tier_index) {
            EXPECT_EQ(unchanged[tier_index].bytes_cpu, before[tier_index].bytes_cpu);
            EXPECT_EQ(unchanged[tier_index].bytes_gpu, before[tier_index].bytes_gpu);
        }
        if (expiry == 0) {
            EXPECT_EQ(parent.counts().height, 0u);
            EXPECT_EQ(parent.counts().density, 0u);
            EXPECT_EQ(parent.counts().water, 0u);
        } else {
            EXPECT_GT(parent.counts().height, 0u);
        }
    }
    const Save::AuthorityReadLimits reads{
        512, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072};
    ASSERT_TRUE(producer.configure_capture({reads, 4, {Clock::Now, &clock, 1}}));
    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 7, tiles, policy, capture_limits, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
    EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::SourceReadExpired);
    EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::None);
    owner.CancelAndDrain();
    EXPECT_TRUE(owner.SessionCaptureFailure().ok());
}

TEST_F(FarSessionPublicationTest, DiscoveryUsesRemainingTransactionAllowance) {
    JobSystem jobs;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    const std::array tiles{Tile(0), Fallback()};
    auto bounded = transaction_samples;
    // Both captures consume two heights for each 131 by 131 halo. Discovery
    // must then refuse before its first immutable-image height callback.
    bounded.height = 4u * 131u * 131u;
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 7, tiles, policy, capture_limits, bounded, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
    EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
    EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::WorkLimit);
    EXPECT_EQ(owner.State().target_serial, 0u);
    EXPECT_EQ(owner.State().serving_serial, 0u);
    EXPECT_FALSE(owner.Observe({1, 0, 0}).has_value());
}

TEST_F(FarSessionPublicationTest, DeadlineExpiresBeforeManifestCommitAfterSamplingCompletes) {
    JobSystem jobs;
    const std::array tiles{Fallback()};
    struct Clock {
        mutable std::uint64_t ticks = 0;
        static std::uint64_t Now(const void* context) noexcept {
            return static_cast<const Clock*>(context)->ticks++;
        }
    } clock;
    auto bounded = capture_limits;
    bounded.deadline = {Clock::Now, &clock, std::numeric_limits<std::uint64_t>::max()};
    {
        auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
        FarVolumeHandoff owner(jobs, *memory, Limits());
        ASSERT_TRUE(owner.StageSessionTarget(
            producer, *world, 7, tiles, policy, bounded, transaction_samples, memory));
    }
    ASSERT_GT(clock.ticks, 1u);
    bounded.deadline.expires_at = clock.ticks - 1;
    clock.ticks = 0;
    auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
    FarVolumeHandoff owner(jobs, *memory, Limits());
    EXPECT_FALSE(owner.StageSessionTarget(
        producer, *world, 7, tiles, policy, bounded, transaction_samples, memory));
    EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::AdmissionFailed);
    EXPECT_EQ(owner.SessionCaptureFailure().source, Producer::Error::None);
    EXPECT_EQ(owner.SessionCaptureFailure().capture, FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_EQ(owner.State().target_serial, 0u);
    EXPECT_FALSE(owner.Observe({5, 0, 0}).has_value());
}

TEST_F(FarSessionPublicationTest,
       ForcedHashCollisionWithDifferentFactsDoesNotReuseHeldObservation) {
    auto params = world->get_params();
    params.height_offset = -1.0f;
    world->set_params(params);
    policy.pristine_identity =
        WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, policy.water_resolution);

    const FarVolumeRequest fresh_request{{5, 0, 0}, {-512, 768}, policy.pristine_identity};
    std::shared_ptr<const FarFrozenObservation> expected;
    {
        auto probe_pool = std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u);
        ASSERT_TRUE(
            producer
                .compose_frozen(*world, fresh_request, policy, capture_limits, probe_pool, expected)
                .ok());
        ASSERT_TRUE(expected);
        const auto bound = expected->WaterBound(0);
        if (!bound)
            FAIL() << "Expected a water bound";
        ASSERT_FALSE(bound->known_dry);
    }
    const auto expected_hash = expected->content_identity();
    const auto expected_bytes = expected->payload_bytes();
    const auto sand = expected->Sample(5, {0, 0, 0});
    if (!sand)
        FAIL() << "Expected a sand sample";
    ASSERT_EQ(sand->material, static_cast<std::uint8_t>(MaterialType::Sand));

    const std::array<Save::AuthorityWindow, 1> windows{{{-6, 518, -6, 518}}};
    ASSERT_TRUE(producer.request_capture(windows));
    producer.pump_capture();
    producer.pump_capture();
    ASSERT_EQ(producer.capture()->serial, 2u);

    const auto producer_handle = std::shared_ptr<Producer>(&producer, [](Producer*) {});
    const auto world_handle =
        std::shared_ptr<const Systems::SHIELD_WorldSystem>(world.get(), [](const auto*) {});
    const auto stage = [&](FarVolumeHandoff& owner,
                           const FarSessionHandoffTile& tile,
                           const std::shared_ptr<FarVolumeTierMemory>& memory,
                           bool synchronous) {
        const std::array<FarSessionHandoffTile, 1> batch{tile};
        if (synchronous) {
            return owner.StageSessionTarget(
                producer, *world, 7, batch, policy, capture_limits, transaction_samples, memory);
        }
        if (owner.StartSessionTarget(producer_handle,
                                     world_handle,
                                     7,
                                     batch,
                                     policy,
                                     capture_limits,
                                     transaction_samples,
                                     memory) != FarHandoffAdmissionStatus::Pending) {
            return false;
        }
        while (owner.PumpAdmission(8192).status == FarHandoffAdmissionStatus::Pending) {}
        return owner.AdmissionStatus() == FarHandoffAdmissionStatus::Complete;
    };
    enum class Edit {
        Stone,
        Dry,
        DryCell,
        None
    };
    const auto make_held = [&](const std::shared_ptr<FarVolumeTierMemory>& memory,
                               std::span<const FarFrozenRegion> regions,
                               Edit edit,
                               FarFrozenUse use,
                               bool force_hash = true) {
        FarFrozenCaptureSource source;
        source.pristine = expected->Authority(5);
        source.pristine.field_identity = policy.pristine_identity;
        if (edit == Edit::Stone) {
            source.live = [sample = *sand](std::uint8_t, const FarVolumePosition& p) {
                if (p != FarVolumePosition{0, 0, 0})
                    return FarFrozenOverride<FarVolumeSample>{};
                return FarFrozenOverride<FarVolumeSample>{
                    FarFrozenPresence::Present,
                    {sample.density, static_cast<std::uint8_t>(MaterialType::Stone)}};
            };
        }
        source.content_identity = policy.pristine_identity;
        source.durable = {0, FarEditedImageState::Committed};
        source.use = use;
        source.committed = [](std::uint8_t, const FarVolumePosition&) {
            return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Absent, {}};
        };
        source.water = [edit](std::int64_t x, std::int64_t z) {
            const bool corner = (x == 0 || x == 64) && (z == 0 || z == 64);
            const bool dry = edit == Edit::Dry || (edit == Edit::DryCell && corner);
            return FarFrozenWaterSample{!dry, 0.0f};
        };
        if (force_hash)
            source.force_content_identity_for_testing = expected_hash;
        const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
        std::shared_ptr<const FarFrozenObservation> held;
        const auto err = CaptureFarFrozenObservation(
            regions, source, {2, 200'000, 20'000'000, 200'000, 64u * 1024u * 1024u}, pool, held);
        EXPECT_EQ(err, FarFrozenCaptureError::None);
        EXPECT_TRUE(held);
        if (held && force_hash) {
            EXPECT_EQ(held->content_identity(), expected_hash);
        }
        return held;
    };
    const auto stage_initial = [&](FarVolumeHandoff& owner,
                                   const std::shared_ptr<const FarFrozenObservation>& held,
                                   FarVolumeCoverageSpan extra_span) {
        auto wanted = Wanted({5, 0, 0});
        wanted.identity.world_epoch = 7;
        wanted.identity.content_hash = held->content_identity();
        wanted.identity.bake_generation = 0;
        wanted.identity.span_generation = 1;
        wanted.intent.extra_span = extra_span;
        auto input = MakeFarHandoffTileInput(wanted, held);
        if (!input)
            FAIL() << "Expected a handoff input";
        const std::array<FarHandoffTileInput, 1> inputs{std::move(*input)};
        const FarHandoffManifest manifest{7, 1, 0, policy.caves, policy.numeric, inputs};
        ASSERT_TRUE(owner.StageTarget(manifest));
    };
    const auto fresh_tile = [&](std::uint64_t span_generation) {
        auto wanted = Wanted({5, 0, 0});
        wanted.identity.world_epoch = 7;
        wanted.identity.bake_generation = 0;
        wanted.identity.span_generation = span_generation;
        wanted.intent.extra_span = FarVolumeCoverageSpan{-512, 512};
        return FarSessionHandoffTile{wanted, fresh_request};
    };

    const FarFrozenRegion short_region{5, {{0, -512, 0}, {8192, 256, 8192}}};
    const FarFrozenRegion full_region{5, {{0, -512, 0}, {8192, 768, 8192}}};
    // Both regions, including their halos, fit in the captured terrain authority.
    const std::array<FarFrozenRegion, 2> two_regions{
        full_region, FarFrozenRegion{5, {{8192, -512, 0}, {8192, 768, 8192}}}};

    for (const bool synchronous : {false, true}) {
        SCOPED_TRACE(synchronous ? "StageSessionTarget" : "PumpAdmission");
        JobSystem jobs;

        // Recompose in the target tier's pool so the held image really matches.
        {
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
            std::shared_ptr<const FarFrozenObservation> held;
            ASSERT_TRUE(
                producer.compose_frozen(*world, fresh_request, policy, capture_limits, pool, held)
                    .ok());
            ASSERT_TRUE(held);
            ASSERT_EQ(held->Sample(5, {0, 0, 0}), sand);
            ASSERT_EQ(held->content_identity(), expected_hash);
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            ASSERT_FALSE(held_weak.expired());
            ASSERT_TRUE(stage(owner, fresh_tile(1), memory, synchronous));
            EXPECT_FALSE(held_weak.expired());
        }

        // The live material edit changes the natural fingerprint. Force a collision
        // as well, keeping even the pristine terrain and the water bounds identical.
        for (const bool force_hash : {false, true}) {
            SCOPED_TRACE(force_hash);
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            auto held = make_held(
                memory, {&full_region, 1}, Edit::Stone, FarFrozenUse::SessionRender, force_hash);
            ASSERT_TRUE(held);
            ASSERT_EQ(held->payload_bytes(), expected_bytes);
            ASSERT_EQ(held->WaterBound(0), expected->WaterBound(0));
            ASSERT_EQ(held->Sample(5, {0, 0, 0}, true), sand);
            const auto stone = held->Sample(5, {0, 0, 0});
            if (!stone)
                FAIL() << "Expected a stone sample";
            ASSERT_EQ(stone->density, sand->density);
            ASSERT_EQ(stone->material, static_cast<std::uint8_t>(MaterialType::Stone));
            ASSERT_EQ(held->content_identity() == expected_hash, force_hash);
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            ASSERT_TRUE(stage(owner, fresh_tile(1), memory, synchronous));
            EXPECT_TRUE(held_weak.expired());
            const auto observed = HandoffObserve(owner, {5, 0, 0});
            if (!observed.target)
                FAIL() << "Expected a target tile";
            EXPECT_EQ(observed.target->identity.content_hash, expected_hash);
        }

        // Reusing the shorter image would reject the expanded span.
        {
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            auto held =
                make_held(memory, {&short_region, 1}, Edit::None, FarFrozenUse::SessionRender);
            ASSERT_TRUE(held);
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 0}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            ASSERT_TRUE(stage(owner, fresh_tile(2), memory, synchronous));
            EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::None);
            EXPECT_TRUE(held_weak.expired());
            const auto request = owner.TargetCoverageRequest({5, 0, 0});
            if (!request)
                FAIL() << "Expected a coverage request";
            EXPECT_EQ(request->span, (FarVolumeSpan{-512, 768}));
            EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).target_source_payload_bytes, expected_bytes);
        }

        // A matching hash and span cannot justify replacing fresh wet data with dry data.
        {
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            auto held =
                make_held(memory, {&full_region, 1}, Edit::Dry, FarFrozenUse::SessionRender);
            ASSERT_TRUE(held);
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            // Same identity with different water bound fails closed instead of silently aliasing.
            EXPECT_FALSE(stage(owner, fresh_tile(1), memory, synchronous));
            EXPECT_EQ(owner.AdmissionRefusal(), FarWorldRefusal::InvalidRequests);
            // New span generation adopts fresh wet water bound and drops stale dry held image.
            ASSERT_TRUE(stage(owner, fresh_tile(2), memory, synchronous));
            EXPECT_TRUE(held_weak.expired());
            const auto observed = HandoffObserve(owner, {5, 0, 0});
            if (!observed.target)
                FAIL() << "Expected a target tile";
            EXPECT_EQ(observed.target->water_bound,
                      (std::optional<FarWorldWaterBound>{{false, 0.0f, 0.0f}}));
        }

        // The extra region rules out observation reuse even before sample comparison.
        // The four dry corners remove exactly one water cell without changing the bound.
        {
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            auto held = make_held(memory, two_regions, Edit::DryCell, FarFrozenUse::SessionRender);
            ASSERT_TRUE(held);
            ASSERT_GT(held->payload_bytes(), expected_bytes);
            ASSERT_EQ(held->WaterBound(0), expected->WaterBound(0));
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            std::size_t uploads = 0;
            const auto build = [&] {
                ASSERT_NO_FATAL_FAILURE(DispatchOneHandoffBuild(jobs, owner));
                const auto upload = owner.AdvanceFrame(0, 0, {0, 1, 4u << 20}, Backend(uploads));
                ASSERT_EQ(upload.uploaded, 1u);
            };
            ASSERT_NO_FATAL_FAILURE(build());
            ASSERT_TRUE(owner.TryPromote());
            constexpr auto ocean = kFarWorldWaterCells * 6;
            const auto original = HandoffObserve(owner, {5, 0, 0});
            if (!original.serving)
                FAIL() << "Expected a serving tile";
            ASSERT_EQ(original.serving_water_indices, ocean - 6);
            EXPECT_FALSE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                             .get<bool>());
            ASSERT_TRUE(stage(owner, fresh_tile(1), memory, synchronous));
            const auto pending = HandoffObserve(owner, {5, 0, 0});
            if (!pending.target)
                FAIL() << "Expected a pending target";
            EXPECT_EQ(pending.target->identity, original.serving->identity);
            EXPECT_EQ(pending.target_source_payload_bytes, expected_bytes);
            EXPECT_EQ(pending.target_eligibility, FarVolumeEligibility::Wanted);
            EXPECT_FALSE(IsFarTileCovering(pending.target_coverage));
            EXPECT_TRUE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                            .get<bool>());
            EXPECT_FALSE(owner.TryPromote());
            EXPECT_EQ(owner.State().serving_serial, 1u);
            EXPECT_EQ(owner.State().target_serial, 2u);
            EXPECT_FALSE(held_weak.expired());
            ASSERT_NO_FATAL_FAILURE(build());
            const auto staged = HandoffObserve(owner, {5, 0, 0});
            EXPECT_EQ(staged.serving_water_indices, ocean - 6);
            EXPECT_EQ(staged.target_water_indices, ocean);
            EXPECT_TRUE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                            .get<bool>());
            ASSERT_TRUE(owner.TryPromote());
            EXPECT_EQ(owner.State().serving_serial, 2u);
            EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).serving_water_indices, ocean);
            EXPECT_FALSE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                             .get<bool>());
            EXPECT_EQ(uploads, 2u);
            EXPECT_TRUE(held_weak.expired());
        }

        // Committed and session images have different uses even when their hashes match.
        {
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            auto held = make_held(memory, {&full_region, 1}, Edit::None, FarFrozenUse::Committed);
            ASSERT_TRUE(held);
            ASSERT_NO_FATAL_FAILURE(stage_initial(owner, held, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            ASSERT_TRUE(stage(owner, fresh_tile(1), memory, synchronous));
            EXPECT_TRUE(held_weak.expired());
        }
    }
}

TEST_F(FarSessionPublicationTest,
       ReturningToUnchangedServingTileReusesBridgeObservationWithoutRebuild) {
    auto params = world->get_params();
    params.height_offset = -1.0f;
    world->set_params(params);
    policy.pristine_identity =
        WorldFarVolumeIdentity(*world, policy.caves, policy.numeric, policy.water_resolution);

    const FarVolumeRequest request_a{{5, 0, 0}, {-512, 768}, policy.pristine_identity};
    std::shared_ptr<const FarFrozenObservation> expected;
    {
        auto probe_pool = std::make_shared<FarVolumeMemoryPool>(64u * 1024u * 1024u);
        ASSERT_TRUE(
            producer.compose_frozen(*world, request_a, policy, capture_limits, probe_pool, expected)
                .ok());
        ASSERT_TRUE(expected);
        const auto bound = expected->WaterBound(0);
        if (!bound)
            FAIL() << "Expected a water bound";
        ASSERT_FALSE(bound->known_dry);
    }
    const auto expected_hash = expected->content_identity();

    for (const bool synchronous : {false, true}) {
        SCOPED_TRACE(synchronous ? "StageSessionTarget" : "PumpAdmission");
        JobSystem jobs;

        // Promote tile A, stage replacement B omitting A, then return to unchanged A
        // before B promotes under tight overlap headroom: require zero extra builds/uploads.
        {
            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 0, 0}));
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
            std::shared_ptr<const FarFrozenObservation> held;
            ASSERT_TRUE(
                producer.compose_frozen(*world, request_a, policy, capture_limits, pool, held)
                    .ok());
            ASSERT_TRUE(held);
            ASSERT_GT(pool->limit(), pool->used() + 16384u);
            const auto tight_headroom = pool->limit() - pool->used() - 16384u;
            const auto serial_a1 = producer.capture()->serial;
            ASSERT_NO_FATAL_FAILURE(StageInitialObservation(
                owner, held, serial_a1, FarVolumeCoverageSpan{-512, 512}, tight_headroom));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            std::size_t uploads = 0;
            ASSERT_NO_FATAL_FAILURE(BuildAndUploadOne(jobs, owner, uploads));
            ASSERT_TRUE(owner.TryPromote());
            ASSERT_EQ(owner.State().serving_serial, serial_a1);
            const auto original = HandoffObserve(owner, {5, 0, 0});
            if (!original.serving)
                FAIL() << "Expected a serving tile";
            ASSERT_GT(original.serving_gpu_bytes, 16384u);
            ASSERT_GT(pool->used(), pool->limit() - tight_headroom);
            const auto draws_before = HandoffDraws(owner);
            ASSERT_EQ(draws_before.size(), 1u);
            ASSERT_NE(draws_before[0].resource, 0u);

            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 1, 0}));
            const auto serial_b = producer.capture()->serial;
            const std::array tile_b{SessionFallbackTile(1)};
            ASSERT_TRUE(StageSessionBatch(owner, tile_b, memory, synchronous));
            EXPECT_EQ(owner.State().serving_serial, serial_a1);
            EXPECT_EQ(owner.State().target_serial, serial_b);
            const auto omitted = HandoffObserve(owner, {5, 0, 0});
            EXPECT_TRUE(omitted.serving.has_value());
            EXPECT_FALSE(omitted.target.has_value());
            EXPECT_FALSE(held_weak.expired());

            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 0, 0}));
            const auto serial_a2 = producer.capture()->serial;
            const std::array tile_a{SessionFallbackTile(0, 1, tight_headroom)};
            ASSERT_TRUE(StageSessionBatch(owner, tile_a, memory, synchronous));
            const auto returned = HandoffObserve(owner, {5, 0, 0});
            if (!returned.serving)
                FAIL() << "Expected the serving tile to return";
            if (!returned.target)
                FAIL() << "Expected a new target";
            EXPECT_EQ(returned.target->identity, original.serving->identity);
            EXPECT_EQ(returned.target_eligibility, FarVolumeEligibility::Settled);
            EXPECT_TRUE(IsFarTileCovering(returned.target_coverage));
            EXPECT_TRUE(returned.target_water_complete);
            EXPECT_EQ(returned.staged_gpu_bytes, 0u);
            EXPECT_EQ(returned.ready_upload_bytes, 0u);
            EXPECT_FALSE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                             .get<bool>());
            EXPECT_GT(pool->used(), pool->limit() - tight_headroom);
            jobs.startup(1);
            const auto frame = owner.AdvanceFrame(0, 0, {1, 1, 32ULL << 20}, Backend(uploads));
            jobs.shutdown();
            EXPECT_EQ(frame.build_attempts, 0u);
            EXPECT_EQ(frame.dispatched, 0u);
            EXPECT_EQ(frame.completed, 0u);
            EXPECT_EQ(frame.upload_attempts, 0u);
            EXPECT_EQ(frame.uploaded, 0u);
            EXPECT_EQ(frame.rejected, 0u);
            EXPECT_EQ(uploads, 1u);
            ASSERT_TRUE(owner.TryPromote());
            EXPECT_EQ(owner.State().serving_serial, serial_a2);
            EXPECT_EQ(owner.State().last_promotion, FarHandoffPromotion::ReplacementFallback);
            EXPECT_EQ(uploads, 1u);
            EXPECT_FALSE(held_weak.expired());
            const auto draws_after = HandoffDraws(owner);
            ASSERT_EQ(draws_after.size(), 1u);
            EXPECT_EQ(draws_after[0].resource, draws_before[0].resource);
            EXPECT_EQ(draws_after[0].identity, draws_before[0].identity);
            EXPECT_EQ(owner.Memory()[4].bytes_gpu,
                      HandoffObserve(owner, {5, 0, 0}).serving_gpu_bytes);
        }

        // Negative control: returning to a serving tile whose samples differ under
        // a hash collision must reject bridge reuse and rebuild before promoting.
        {
            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 0, 0}));
            auto memory = std::make_shared<FarVolumeTierMemory>(Budgets());
            FarVolumeHandoff owner(jobs, *memory, Limits());
            const auto pool = std::shared_ptr<FarVolumeMemoryPool>(memory, memory->Pool(5));
            FarFrozenCaptureSource source;
            source.pristine = expected->Authority(5);
            source.pristine.field_identity = policy.pristine_identity;
            source.content_identity = policy.pristine_identity;
            source.durable = {0, FarEditedImageState::Committed};
            source.use = FarFrozenUse::SessionRender;
            source.committed = [](std::uint8_t, const FarVolumePosition&) {
                return FarFrozenOverride<FarVolumeSample>{FarFrozenPresence::Absent, {}};
            };
            source.water = [](std::int64_t x, std::int64_t z) {
                const bool corner = (x == 0 || x == 64) && (z == 0 || z == 64);
                return FarFrozenWaterSample{!corner, 0.0f};
            };
            source.force_content_identity_for_testing = expected_hash;
            const FarFrozenRegion full_region{5, {{0, -512, 0}, {8192, 768, 8192}}};
            std::shared_ptr<const FarFrozenObservation> held;
            ASSERT_EQ(
                CaptureFarFrozenObservation({&full_region, 1},
                                            source,
                                            {1, 200'000, 20'000'000, 200'000, 64u * 1024u * 1024u},
                                            pool,
                                            held),
                FarFrozenCaptureError::None);
            ASSERT_TRUE(held);
            ASSERT_EQ(held->content_identity(), expected_hash);
            ASSERT_EQ(held->WaterBound(0), expected->WaterBound(0));
            const auto serial_a1 = producer.capture()->serial;
            ASSERT_NO_FATAL_FAILURE(
                StageInitialObservation(owner, held, serial_a1, FarVolumeCoverageSpan{-512, 512}));
            const std::weak_ptr<const FarFrozenObservation> held_weak = held;
            held.reset();
            std::size_t uploads = 0;
            ASSERT_NO_FATAL_FAILURE(BuildAndUploadOne(jobs, owner, uploads));
            ASSERT_TRUE(owner.TryPromote());
            constexpr auto ocean = kFarWorldWaterCells * 6;
            ASSERT_EQ(HandoffObserve(owner, {5, 0, 0}).serving_water_indices, ocean - 6);

            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 1, 0}));
            const std::array tile_b{SessionFallbackTile(1)};
            ASSERT_TRUE(StageSessionBatch(owner, tile_b, memory, synchronous));
            ASSERT_FALSE(HandoffObserve(owner, {5, 0, 0}).target.has_value());

            ASSERT_NO_FATAL_FAILURE(CaptureWindow({5, 0, 0}));
            const std::array tile_a{SessionFallbackTile(0)};
            ASSERT_TRUE(StageSessionBatch(owner, tile_a, memory, synchronous));
            const auto returned = HandoffObserve(owner, {5, 0, 0});
            if (!returned.serving)
                FAIL() << "Expected the serving tile to return";
            if (!returned.target)
                FAIL() << "Expected a new target";
            EXPECT_EQ(returned.target->identity, returned.serving->identity);
            EXPECT_EQ(returned.target_eligibility, FarVolumeEligibility::Wanted);
            EXPECT_FALSE(IsFarTileCovering(returned.target_coverage));
            EXPECT_TRUE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                            .get<bool>());
            EXPECT_FALSE(owner.TryPromote());
            EXPECT_FALSE(held_weak.expired());
            ASSERT_NO_FATAL_FAILURE(BuildAndUploadOne(jobs, owner, uploads));
            EXPECT_TRUE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                            .get<bool>());
            ASSERT_TRUE(owner.TryPromote());
            EXPECT_FALSE(HandoffTileDiagnosticJson(owner, {5, 0, 0})["serving_older_than_target"]
                             .get<bool>());
            EXPECT_EQ(HandoffObserve(owner, {5, 0, 0}).serving_water_indices, ocean);
            EXPECT_EQ(uploads, 2u);
            EXPECT_TRUE(held_weak.expired());
        }
    }
}
