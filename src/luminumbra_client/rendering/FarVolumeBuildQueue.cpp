#include "FarVolumeBuildQueue.h"
#include "FarVolumeRenderMesh.h"
#include "FarWorldWaterMesh.h"
#include "core/JobSystem.h"
#include "world/FarVolume.h"
#include "world/FarVolumeMemory.h"
#include "world/FarVolumeRuntime.h"
#include "world/FarVolumeTile.h"
#include "world/FarWantedSet.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace {
bool Valid(const FarVolumeQueueRequest& request) {
    World::FarTileKey key;
    const auto& authority = request.authority;
    if (!World::ToFarTileKey(request.intent.key, key) || key != request.identity.key ||
        request.identity.content_hash != authority.field_identity ||
        request.identity.cave_policy != static_cast<std::uint8_t>(authority.caves) ||
        (authority.caves != World::FarCaveMode::BandLimited &&
         authority.caves != World::FarCaveMode::BoxFiltered) ||
        (authority.numeric != World::FarVolumeNumericProfile::RawFloat &&
         authority.numeric != World::FarVolumeNumericProfile::LegacySigned16) ||
        !authority.height || !authority.density)
        return false;
    if (request.intent.extra_span) {
        const auto& span = *request.intent.extra_span;
        constexpr auto guard = World::kFarVolumeExactCoordinateLimitMeters - 1024;
        if (!std::isfinite(span.min_y) || !std::isfinite(span.max_y) || span.min_y > span.max_y ||
            span.min_y <= -guard || span.max_y >= guard)
            return false;
    }
    return true;
}
bool Finished(const JobHandle& handle) {
    return !handle.counter || handle.counter->load(std::memory_order_acquire) == 0;
}
void Increment(std::uint64_t& counter) {
    if (counter != std::numeric_limits<std::uint64_t>::max())
        ++counter;
}
bool Successful(FarVolumeBuildStatus status) {
    return status == FarVolumeBuildStatus::Ready || status == FarVolumeBuildStatus::ReadyEmpty;
}
bool Covers(const FarVolumeRenderMesh& mesh, const World::FarVolumeCoverageIntent& intent) {
    if (mesh.request.key != intent.key)
        return false;
    return !intent.extra_span ||
           (static_cast<double>(mesh.request.span.min_y) <= double(intent.extra_span->min_y) &&
            static_cast<double>(mesh.request.span.max_y) >= double(intent.extra_span->max_y));
}
} // namespace

FarVolumeQueueCompletion&
FarVolumeQueueCompletion::operator=(FarVolumeQueueCompletion&& other) noexcept {
    if (this != &other) {
        // Free old buffers while their charge remains held, then replace it.
        mesh_ = std::move(other.mesh_);
        retained_ = std::move(other.retained_);
        identity_ = other.identity_;
        status_ = other.status_;
        compilation_failure_ = other.compilation_failure_;
        memory_refusal_ = other.memory_refusal_;
        conversion_failure_ = other.conversion_failure_;
        water_failure_ = other.water_failure_;
    }
    return *this;
}

FarVolumeBuildQueue::Slot::Slot(Slot&& other) noexcept
    : occupied(other.occupied)
    , ready(other.ready)
    , descriptor(other.descriptor)
    , pool(other.pool)
    , upstream(other.upstream)
    , limits(other.limits)
    , request(std::move(other.request))
    , result(std::move(other.result))
    , cancelled(other.cancelled.load(std::memory_order_relaxed))
    , published(other.published.load(std::memory_order_relaxed))
    , handle(std::move(other.handle))
    , prepaid(std::move(other.prepaid)) {}

FarVolumeBuildQueue::FarVolumeBuildQueue(JobSystem& jobs,
                                         World::FarVolumeMemoryPool& pool,
                                         const FarVolumeQueueLimits& limits,
                                         std::pmr::memory_resource* upstream)
    : jobs_(jobs)
    , pool_(pool)
    , limits_(limits)
    , upstream_(upstream)
    , control_(pool)
    , resource_(control_, upstream)
    , descriptors_(&resource_)
    , slots_(&resource_) {
    if (limits.descriptor_slots == 0 || limits.result_slots == 0)
        throw std::invalid_argument("Far-volume queue needs explicit nonzero control counts");
    descriptors_.resize(limits.descriptor_slots);
    // Slots are stable for the whole queue lifetime; no worker sees relocation.
    slots_.reserve(limits.result_slots);
    for (std::size_t i = 0; i < limits.result_slots; ++i)
        slots_.emplace_back();
}
FarVolumeBuildQueue::~FarVolumeBuildQueue() {
    try {
        CancelAndDrain();
    } catch (...) {
        std::terminate();
    }
}
void FarVolumeBuildQueue::CheckOwner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("Far-volume queue called outside its owner thread");
}
std::optional<std::size_t> FarVolumeBuildQueue::Find(const World::FarTileKey& key) const {
    for (std::size_t i = 0; i < descriptors_.size(); ++i) {
        const auto& descriptor = descriptors_[i];
        if (descriptor.desired && descriptor.desired->identity.key == key)
            return i;
    }
    return std::nullopt;
}

FarVolumeSubmitStatus FarVolumeBuildQueue::Submit(const FarVolumeQueueRequest& request) {
    CheckOwner();
    if (!Valid(request))
        return FarVolumeSubmitStatus::Invalid;
    const auto existing = Find(request.identity.key);
    auto index = existing;
    if (existing) {
        const auto& held = descriptors_[*existing].desired;
        if (!held)
            return FarVolumeSubmitStatus::Invalid;
        const auto& previous = *held;
        // Forgotten descriptors retain only the cancelled worker's storage.
        // A returning key starts a fresh contract, even under an equal identity.
        if (!descriptors_[*existing].forget && previous.identity == request.identity) {
            if (previous.intent != request.intent ||
                previous.authority.numeric != request.authority.numeric ||
                bool(previous.water) != bool(request.water) ||
                previous.water_bound != request.water_bound ||
                (previous.water && request.water &&
                 previous.water->content_identity() != request.water->content_identity()))
                return FarVolumeSubmitStatus::Invalid;
            // Equal live requests cannot restart/retry completed work.
            return FarVolumeSubmitStatus::Duplicate;
        }
    } else {
        for (std::size_t i = 0; i < descriptors_.size(); ++i)
            if (!descriptors_[i].desired) {
                index = i;
                break;
            }
        if (!index)
            return FarVolumeSubmitStatus::Full;
    }
    if (!index)
        return FarVolumeSubmitStatus::Full;
    // Authority copies can allocate; finish them before replacing desired work.
    std::optional<FarVolumeQueueRequest> staged;
    try {
        staged.emplace(request);
    } catch (const std::bad_alloc&) {
        return FarVolumeSubmitStatus::AllocationFailure;
    } catch (...) {
        return FarVolumeSubmitStatus::Invalid;
    }
    auto& descriptor = descriptors_[*index];
    descriptor.desired.swap(staged);
    descriptor.pending = true;
    descriptor.forget = false;
    if (descriptor.slot) {
        auto& slot = slots_[*descriptor.slot];
        slot.cancelled.store(true, std::memory_order_release);
        if (slot.ready)
            ClearSlot(*descriptor.slot);
    }
    return existing ? FarVolumeSubmitStatus::Coalesced : FarVolumeSubmitStatus::Queued;
}

void FarVolumeBuildQueue::Run(Slot* slot) noexcept {
    if (!slot || !slot->request || !slot->result) {
        if (slot)
            slot->published.store(true, std::memory_order_release);
        return;
    }
    const auto* request = &*slot->request;
    auto& result = *slot->result;
    // Enqueue has succeeded before Run can begin. Expose unused collateral
    // before compilation, just as ordinary successful eviction would do.
    slot->prepaid.Reset();
    World::FarVolumeMemoryPool::RefusalScope const capture(*slot->pool, result.memory_refusal_);
    try {
        if (slot->cancelled.load(std::memory_order_acquire))
            result.status_ = FarVolumeBuildStatus::Cancelled;
        else {
            // Callbacks stay in the stable slot. The dispatched Job captures
            // only slot*; all worker-local cleanup finishes before the counter drops.
            World::FarVolumeAuthority authority;
            authority.field_identity = request->authority.field_identity;
            authority.caves = request->authority.caves;
            authority.numeric = request->authority.numeric;
            authority.height = [slot, request](std::int64_t x,
                                               std::int64_t z) -> std::optional<float> {
                if (slot->cancelled.load(std::memory_order_acquire))
                    return std::nullopt;
                return request->authority.height(x, z);
            };
            authority.density =
                [slot, request](const World::FarVolumePosition& p,
                                float height,
                                std::uint32_t spacing,
                                World::FarCaveMode caves) -> std::optional<World::FarVolumeSample> {
                if (slot->cancelled.load(std::memory_order_acquire))
                    return std::nullopt;
                return request->authority.density(p, height, spacing, caves);
            };
            World::FarVolumeMemoryLease compilation_charge(*slot->pool);
            World::FarVolumeCompilation compilation;
            const auto compiled =
                World::CompileFarVolumeCharged(request->intent,
                                               authority,
                                               slot->limits.compilation,
                                               {slot->pool, &compilation_charge, slot->upstream},
                                               compilation,
                                               &result.compilation_failure_);
            if (slot->cancelled.load(std::memory_order_acquire))
                result.status_ = FarVolumeBuildStatus::Cancelled;
            else if (!compiled)
                result.status_ = FarVolumeBuildStatus::CompileRefused;
            else if (!AdaptFarVolumeRenderMesh(compilation.mesh,
                                               slot->limits.max_converted_bytes,
                                               {slot->pool, &result.retained_, slot->upstream},
                                               result.mesh_,
                                               &result.conversion_failure_))
                result.status_ = FarVolumeBuildStatus::ConvertRefused;
            else {
                if (slot->cancelled.load(std::memory_order_acquire))
                    result.status_ = FarVolumeBuildStatus::Cancelled;
                else if (!request->water || !request->water_bound ||
                         request->water->content_identity() != request->identity.content_hash) {
                    result.water_failure_ = FarWorldWaterError::Unavailable;
                    result.status_ = FarVolumeBuildStatus::WaterRefused;
                } else {
                    const auto& mesh_limits = slot->limits.compilation.mesh;
                    // Keep converted terrain and its charge through combined conversion.
                    World::FarVolumeMemoryLease combined_charge(*slot->pool);
                    FarVolumeRenderMesh combined;
                    if (!BuildFarWorldWaterMesh(result.mesh_,
                                                *request->water,
                                                *request->water_bound,
                                                {kFarWorldWaterSamples,
                                                 kFarWorldWaterCells,
                                                 mesh_limits.max_vertices,
                                                 mesh_limits.max_indices,
                                                 slot->limits.max_converted_bytes},
                                                {slot->pool, &combined_charge, slot->upstream},
                                                combined,
                                                &result.water_failure_))
                        result.status_ = FarVolumeBuildStatus::WaterRefused;
                    else {
                        result.mesh_ = std::move(combined);
                        result.retained_ = std::move(combined_charge);
                        result.status_ = result.mesh_.indices.empty()
                                             ? FarVolumeBuildStatus::ReadyEmpty
                                             : FarVolumeBuildStatus::Ready;
                    }
                }
                if (slot->cancelled.load(std::memory_order_acquire))
                    result.status_ = FarVolumeBuildStatus::Cancelled;
            }
        }
    } catch (...) {
        result.status_ = FarVolumeBuildStatus::Failed;
    }
    // Owner consumption additionally waits for JobSystem's completion counter.
    slot->published.store(true, std::memory_order_release);
}

void FarVolumeBuildQueue::ClearSlot(std::size_t index) {
    auto& slot = slots_[index];
    auto& descriptor = descriptors_[slot.descriptor];
    descriptor.slot.reset();
    slot.result.reset();
    slot.request.reset();
    slot.handle = {};
    slot.occupied = false;
    --occupied_results_;
    slot.ready = false;
    if (descriptor.forget) {
        descriptor.desired.reset();
        descriptor.pending = false;
        descriptor.forget = false;
    }
}
void FarVolumeBuildQueue::Reap() {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        auto& slot = slots_[i];
        if (!slot.occupied || slot.ready || !Finished(slot.handle))
            continue;
        jobs_.wait(slot.handle);
        if (!slot.result) {
            ClearSlot(i);
            continue;
        }
        auto& descriptor = descriptors_[slot.descriptor];
        if (!slot.published.load(std::memory_order_acquire)) {
            slot.result->status_ = FarVolumeBuildStatus::DispatchRejected;
            Increment(rejected_);
        }
        if (slot.cancelled.load(std::memory_order_acquire) || descriptor.forget ||
            !descriptor.desired || descriptor.desired->identity != slot.result->identity_) {
            if (descriptor.forget || !descriptor.desired ||
                descriptor.desired->identity != slot.result->identity_)
                Increment(stale_);
            ClearSlot(i);
        } else {
            // All job-local cleanup completed; retained bindings can now drop.
            slot.request.reset();
            slot.ready = true;
        }
    }
}
std::size_t FarVolumeBuildQueue::Pump(std::size_t max_dispatches,
                                      std::span<const World::FarTileKey> order,
                                      std::size_t retained_results,
                                      World::FarVolumeMemoryLease* prepaid) {
    CheckOwner();
    Reap();
    std::size_t dispatched = 0;
    const auto candidates = order.empty() ? descriptors_.size() : order.size();
    for (std::size_t rank = 0;
         rank < candidates && dispatched < max_dispatches && ResultCapacity(retained_results) != 0;
         ++rank) {
        const auto selected = order.empty() ? std::optional<std::size_t>(rank) : Find(order[rank]);
        if (!selected)
            continue;
        const auto d = *selected;
        auto& descriptor = descriptors_[d];
        const auto& desired = descriptor.desired;
        if (!desired || !descriptor.pending || descriptor.slot)
            continue;
        const auto& request = *desired;
        const auto available = [this]() -> std::optional<std::size_t> {
            for (std::size_t i = 0; i < slots_.size(); ++i)
                if (!slots_[i].occupied)
                    return i;
            return std::nullopt;
        }();
        if (!available)
            break;
        const auto slot_index = *available;
        auto& slot = slots_[slot_index];
        slot.descriptor = d;
        slot.pool = &pool_;
        slot.upstream = upstream_;
        slot.limits = limits_;
        slot.cancelled.store(false, std::memory_order_release);
        slot.published.store(false, std::memory_order_release);
        try {
            slot.result.emplace(FarVolumeQueueCompletion(pool_, request.identity));
            slot.request.emplace(request);
            const std::vector<Job> batch{[pointer = &slot]() {
                Run(pointer);
            }};
            // Exactly one job: an accepted enqueue cannot throw after publishing
            // it. A shutdown refusal is detected separately below.
            if (prepaid) {
                slot.prepaid = World::FarVolumeMemoryLease(pool_);
                if (!prepaid->TransferTo(slot.prepaid, prepaid->bytes()))
                    throw World::FarVolumeMemoryRefused();
            }
            slot.handle = jobs_.dispatch_batch(batch, JobPriority::Normal);
            // Shutdown refusal returns a completed handle without running Run.
            // An accepted job publishes before completing, even if it is fast.
            if (prepaid && Finished(slot.handle) && !slot.published.load(std::memory_order_acquire))
                throw World::FarVolumeMemoryRefused();
            slot.occupied = true;
            ++occupied_results_;
            descriptor.slot = slot_index;
            descriptor.pending = false;
            ++dispatched;
            Increment(dispatched_);
        } catch (...) {
            if (prepaid && slot.prepaid.bytes() != 0 &&
                !slot.prepaid.TransferTo(*prepaid, slot.prepaid.bytes()))
                std::terminate();
            slot.request.reset();
            if (slot.result) {
                slot.result->status_ = FarVolumeBuildStatus::Failed;
                slot.occupied = true;
                ++occupied_results_;
                slot.ready = true;
                descriptor.slot = slot_index;
                descriptor.pending = false;
            }
            // No automatic retry loop after dispatch/callback-copy failure.
            break;
        }
    }
    return dispatched;
}

std::size_t FarVolumeBuildQueue::ResultCapacity(std::size_t retained_results) const {
    CheckOwner();
    if (retained_results >= limits_.result_slots)
        return 0;
    const auto available = limits_.result_slots - retained_results;
    return occupied_results_ >= available ? 0 : available - occupied_results_;
}

bool FarVolumeBuildQueue::WaitingForWorker(const World::FarTileKey& key) const {
    CheckOwner();
    const auto index = Find(key);
    if (!index)
        return false;
    const auto& descriptor = descriptors_[*index];
    return descriptor.pending && descriptor.slot && !slots_[*descriptor.slot].ready;
}

bool FarVolumeBuildQueue::WorkerRunning(const World::FarTileKey& key) const {
    CheckOwner();
    const auto index = Find(key);
    if (!index)
        return false;
    const auto& descriptor = descriptors_[*index];
    return descriptor.slot && !slots_[*descriptor.slot].ready;
}

void FarVolumeBuildQueue::Cancel(const World::FarTileKey& key) {
    CheckOwner();
    const auto index = Find(key);
    if (!index)
        return;
    CancelAt(*index);
}
void FarVolumeBuildQueue::CancelAt(std::size_t index) {
    auto& descriptor = descriptors_[index];
    descriptor.pending = false;
    if (descriptor.slot) {
        auto& slot = slots_[*descriptor.slot];
        slot.cancelled.store(true, std::memory_order_release);
        if (slot.ready)
            ClearSlot(*descriptor.slot);
    }
}
void FarVolumeBuildQueue::Forget(const World::FarTileKey& key) {
    CheckOwner();
    const auto index = Find(key);
    if (!index)
        return;
    ForgetAt(*index);
}
void FarVolumeBuildQueue::ForgetAt(std::size_t index) {
    descriptors_[index].forget = true;
    CancelAt(index);
    if (!descriptors_[index].slot) {
        descriptors_[index].desired.reset();
        descriptors_[index].forget = false;
    } else {
        // Only the key is needed to find a forgotten descriptor. The stable
        // worker slot already owns its immutable inputs; discard a superseding
        // producer's payload now so a failed admission can return its charge.
        auto& desired = descriptors_[index].desired;
        if (desired) {
            desired->authority = {};
            desired->water.reset();
        }
    }
}
bool FarVolumeBuildQueue::Retry(const World::FarTileKey& key) {
    CheckOwner();
    Reap();
    const auto index = Find(key);
    if (!index || descriptors_[*index].slot || descriptors_[*index].pending ||
        descriptors_[*index].forget)
        return false;
    descriptors_[*index].pending = true;
    return true;
}
std::optional<FarVolumeQueueCompletion>
FarVolumeBuildQueue::TakeCompleted(const World::FarBuildIdentity& expected,
                                   const World::FarVolumeCoverageIntent& current_intent) {
    CheckOwner();
    Reap();
    const auto index = Find(expected.key);
    if (!index || !descriptors_[*index].slot)
        return std::nullopt;
    auto& descriptor = descriptors_[*index];
    if (!descriptor.slot)
        return std::nullopt;
    const auto slot_index = *descriptor.slot;
    auto& slot = slots_[slot_index];
    if (!slot.ready || !slot.result || !descriptor.desired)
        return std::nullopt;
    if (descriptor.desired->identity != expected || slot.result->identity_ != expected ||
        descriptor.desired->intent != current_intent ||
        (Successful(slot.result->status_) && !Covers(slot.result->mesh_, current_intent))) {
        Increment(stale_);
        ClearSlot(slot_index);
        return std::nullopt;
    }
    auto taken = std::move(slot.result);
    ClearSlot(slot_index);
    return taken;
}
void FarVolumeBuildQueue::CancelAndDrain() {
    CheckOwner();
    for (auto& descriptor : descriptors_)
        descriptor.pending = false;
    for (auto& slot : slots_)
        if (slot.occupied)
            slot.cancelled.store(true, std::memory_order_release);
    for (std::size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i].occupied) {
            jobs_.wait(slots_[i].handle);
            ClearSlot(i);
        }
    for (auto& descriptor : descriptors_) {
        descriptor.desired.reset();
        descriptor.slot.reset();
        descriptor.forget = false;
    }
}
FarVolumeQueueStats FarVolumeBuildQueue::Stats() const {
    CheckOwner();
    FarVolumeQueueStats stats;
    for (const auto& descriptor : descriptors_)
        if (descriptor.desired) {
            ++stats.descriptors;
            stats.pending += descriptor.pending;
        }
    for (const auto& slot : slots_)
        if (slot.occupied) {
            if (slot.ready && slot.result) {
                ++stats.ready;
                stats.retained_bytes += slot.result->retained_.bytes();
            } else
                ++stats.running;
        }
    stats.control_bytes = control_.bytes();
    stats.dispatched = dispatched_;
    stats.stale = stale_;
    stats.rejected = rejected_;
    return stats;
}

} // namespace Luminumbra::Rendering
