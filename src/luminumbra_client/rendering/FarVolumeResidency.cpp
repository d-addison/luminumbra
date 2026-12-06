#include "FarVolumeResidency.h"
#include "FarVolumeBuildQueue.h"
#include "FarVolumeRenderMesh.h"
#include "FarVolumeUpload.h"
#include "core/JobSystem.h"
#include "world/Chunk.h"
#include "world/FarTierTable.h"
#include "world/FarVolume.h"
#include "world/FarVolumeMemory.h"
#include "world/FarVolumeRuntime.h"
#include "world/FarVolumeTierMemory.h"
#include "world/FarWantedSet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory_resource>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

namespace Luminumbra::Rendering {
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
// Defined by the residency tests only; production builds have no checkpoint calls.
void FarVolumeResidencyAdmissionCheckpoint(std::size_t tier,
                                           bool build,
                                           bool rejection,
                                           unsigned phase = 0);
#endif
namespace {
// Construction and residency selection guarantee these values are present.
template<typename Optional>
auto& RequireEngaged(Optional& value) {
    if (!value)
        throw std::logic_error("Far-volume residency missing required state");
    return *value;
}
// Canonical order: geometric distance, then key. Motion never enters it.
template<typename Entry>
bool GeometricallyBefore(const Entry& a, const Entry& b) {
    return a.eviction_distance != b.eviction_distance
               ? a.eviction_distance < b.eviction_distance
               : RequireEngaged(a.desired).identity.key < RequireEngaged(b.desired).identity.key;
}
// Canonically nearest matching entry after `after`: one entry_slots scan.
template<typename Tier, typename Predicate>
auto* NextNearest(Tier& tier, decltype(tier.entries.data()) after, const Predicate& matches) {
    decltype(tier.entries.data()) best = nullptr;
    for (const auto i : tier.order) {
        auto& entry = tier.entries[i];
        if ((after && !GeometricallyBefore(*after, entry)) || !matches(entry))
            continue;
        if (!best || GeometricallyBefore(entry, *best))
            best = &entry;
    }
    return best;
}
bool Valid(const FarVolumeWantedRequest& request) {
    World::FarTileKey key;
    if (!World::ToFarTileKey(request.intent.key, key) || key != request.identity.key)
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
std::optional<std::uint64_t> UploadBytes(const FarVolumeRenderMesh& mesh) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    if (mesh.vertices.size() > max / sizeof(FarTileVertex) ||
        mesh.indices.size() > max / sizeof(std::uint32_t))
        return {};
    const auto vertices = std::uint64_t(mesh.vertices.size()) * sizeof(FarTileVertex);
    const auto indices = std::uint64_t(mesh.indices.size()) * sizeof(std::uint32_t);
    if (indices > max - vertices)
        return {};
    return vertices + indices;
}
} // namespace
class FarVolumeResidency::Guard {
public:
    explicit Guard(FarVolumeResidency& owner)
        : owner_(owner) {
        owner.CheckOwner();
        if (owner.active_)
            throw std::logic_error("Far-volume residency reentrancy");
        owner.active_ = true;
    }
    ~Guard() {
        owner_.active_ = false;
    }

private:
    FarVolumeResidency& owner_;
};
std::size_t FarVolumeResidency::Tier::IndexSize(std::size_t count,
                                                const FarVolumeQueueLimits& limits) {
    if (count == 0 || count > limits.descriptor_slots || limits.result_slots == 0)
        throw std::invalid_argument("Far-volume residency needs bounded nonzero entries");
    constexpr auto bytes_per_entry = std::max(sizeof(Entry), 2 * sizeof(std::size_t));
    if (count > std::numeric_limits<std::size_t>::max() / bytes_per_entry)
        throw World::FarVolumeMemoryRefused();
    return count * 2;
}
FarVolumeResidency::Tier::Tier(JobSystem& jobs,
                               World::FarVolumeMemoryPool& pool,
                               std::size_t count,
                               const FarVolumeQueueLimits& limits,
                               std::pmr::memory_resource* upstream)
    : control(pool)
    , resource(control, upstream)
    , entries(&resource)
    , key_index(IndexSize(count, limits), 0, &resource)
    , order(&resource)
    , queue(jobs, pool, limits, upstream)
    , completion_slots(limits.result_slots) {
    entries.resize(count);
    order.reserve(count);
}
void FarVolumeResidency::Tier::RebuildIndex(FarVolumeAdmissionWork& work) {
    index_count = 0;
    // At most entry_slots descriptors and O(entry_slots * log(entry_slots))
    // comparisons, independent of coordinates or hash collisions. No allocation.
    for (std::size_t index = 0; index < entries.size(); ++index) {
        ++work.descriptor_visits;
        if (entries[index].desired)
            key_index[index_count++] = index;
    }
    std::sort(key_index.begin(),
              key_index.begin() + static_cast<std::ptrdiff_t>(index_count),
              [&](std::size_t a, std::size_t b) {
                  ++work.key_comparisons;
                  return entries[a].desired->identity.key < entries[b].desired->identity.key;
              });
}
FarVolumeResidency::FarVolumeResidency(JobSystem& jobs,
                                       World::FarVolumeTierMemory& memory,
                                       const FarVolumeResidencyLimits& limits,
                                       std::pmr::memory_resource* upstream)
    : memory_(memory) {
    for (std::size_t i = 0; i < tiers_.size(); ++i) {
        auto* pool = memory.Pool(i + 1);
        if (!pool)
            throw std::invalid_argument("Far-volume residency tier binding");
        tiers_[i].emplace(jobs, *pool, limits.entry_slots[i], limits.queues[i], upstream);
    }
}
FarVolumeResidency::~FarVolumeResidency() {
    try {
        CancelAndDrain();
    } catch (...) {
        std::terminate();
    }
}
void FarVolumeResidency::CheckOwner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("Far-volume residency outside owner thread");
}
const FarVolumeResidency::Entry* FarVolumeResidency::Find(const World::FarTileKey& key,
                                                          FarVolumeAdmissionWork* work) const {
    if (key.tier == 0 || key.tier > tiers_.size())
        return nullptr;
    const auto& tier = tiers_[key.tier - 1];
    if (!tier)
        return nullptr;
    const auto end = tier->key_index.begin() + static_cast<std::ptrdiff_t>(tier->index_count);
    const auto found = std::lower_bound(
        tier->key_index.begin(), end, key, [&](std::size_t index, const World::FarTileKey& sought) {
            if (work)
                ++work->key_comparisons;
            const auto& entry = tier->entries[index];
            return RequireEngaged(entry.desired).identity.key < sought;
        });
    if (found == end)
        return nullptr;
    if (work)
        ++work->key_comparisons;
    const auto& entry = tier->entries[*found];
    return entry.desired && entry.desired->identity.key == key ? &entry : nullptr;
}
FarVolumeResidency::Entry* FarVolumeResidency::Find(const World::FarTileKey& key,
                                                    FarVolumeAdmissionWork* work) {
    return const_cast<Entry*>(std::as_const(*this).Find(key, work));
}
FarVolumeAdmissionWork FarVolumeResidency::AdmissionWork() const {
    CheckOwner();
    return admission_work_;
}
bool FarVolumeResidency::ReplaceWanted(std::span<const FarVolumeWantedRequest> requests) {
    Guard const guard(*this);
    admission_work_ = {};
    auto& work = admission_work_;
    std::array<std::size_t, World::kFarTierCount> counts{}, next_free{};
    for (auto& tier : tiers_) {
        auto& value = RequireEngaged(tier);
        value.order.assign(value.entries.size(), 0);
    }
    // Each tier admits at most entry_slots input positions into charged scratch.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto& request = requests[i];
        if (!Valid(request))
            return false;
        const auto number = std::size_t(request.identity.key.tier - 1);
        auto& tier = RequireEngaged(tiers_[number]);
        auto& count = counts[number];
        if (count == tier.entries.size())
            return false;
        tier.key_index[tier.entries.size() + count++] = i;
    }
    for (std::size_t i = 0; i < tiers_.size(); ++i) {
        auto& tier = RequireEngaged(tiers_[i]);
        auto incoming = std::span(tier.key_index).subspan(tier.entries.size(), counts[i]);
        std::sort(incoming.begin(), incoming.end(), [&](std::size_t a, std::size_t b) {
            ++work.key_comparisons;
            return requests[a].identity.key < requests[b].identity.key;
        });
        for (std::size_t j = 1; j < incoming.size(); ++j) {
            ++work.key_comparisons;
            if (requests[incoming[j - 1]].identity.key == requests[incoming[j]].identity.key)
                return false;
        }
    }
    for (const auto& request : requests) {
        const auto* old = Find(request.identity.key, &work);
        if (old) {
            auto& tier = RequireEngaged(tiers_[request.identity.key.tier - 1]);
            tier.order[static_cast<std::size_t>(old - tier.entries.data())] = 1;
        }
        if (old && old->desired && old->desired->identity == request.identity &&
            (old->desired->intent != request.intent ||
             old->desired->build_headroom_bytes != request.build_headroom_bytes ||
             bool(old->desired->water) != bool(request.water) ||
             old->desired->water_bound != request.water_bound ||
             (old->desired->water && request.water &&
              old->desired->water->content_identity() != request.water->content_identity())))
            return false;
        if (old && old->desired &&
            old->desired->identity.world_epoch == request.identity.world_epoch &&
            old->desired->intent.extra_span &&
            (!request.intent.extra_span ||
             request.intent.extra_span->min_y > old->desired->intent.extra_span->min_y ||
             request.intent.extra_span->max_y < old->desired->intent.extra_span->max_y))
            return false;
    }
    bool keys_changed = false;
    std::size_t old_count = 0;
    for (const auto& slot : tiers_) {
        const auto& tier = RequireEngaged(slot);
        for (std::size_t index = 0; index < tier.entries.size(); ++index) {
            ++work.descriptor_visits;
            if (tier.entries[index].desired) {
                ++old_count;
                keys_changed |= tier.order[index] == 0;
            }
        }
    }
    keys_changed = keys_changed || old_count != requests.size();
    // Validation is complete. Batch queue retirement avoids a descriptor search
    // for every removed/replaced key. Scratch and entries never grow here.
    for (std::size_t i = 0; i < tiers_.size(); ++i) {
        auto& tier = RequireEngaged(tiers_[i]);
        const auto incoming = std::span(tier.key_index).subspan(tier.entries.size(), counts[i]);
        work.descriptor_visits +=
            tier.queue.ForgetMatching([&](const World::FarTileKey& key) noexcept {
                const auto found =
                    std::lower_bound(incoming.begin(),
                                     incoming.end(),
                                     key,
                                     [&](std::size_t index, const World::FarTileKey& sought) {
                                         ++work.key_comparisons;
                                         return requests[index].identity.key < sought;
                                     });
                if (found == incoming.end())
                    return true;
                ++work.key_comparisons;
                if (requests[*found].identity.key != key)
                    return true;
                const auto* entry = Find(key, &work);
                return !entry || !entry->desired ||
                       entry->desired->identity != requests[*found].identity ||
                       (keys_changed &&
                        (entry->eligibility == FarVolumeEligibility::RequestRejected ||
                         entry->eligibility == FarVolumeEligibility::BudgetEvicted));
            });
        for (std::size_t index = 0; index < tier.entries.size(); ++index) {
            ++work.descriptor_visits;
            auto& entry = tier.entries[index];
            if (entry.desired && tier.order[index] == 0)
                entry = Entry{};
        }
        if (keys_changed)
            tier.RebuildIndex(work);
    }
    for (const auto& request : requests) {
        const auto number = std::size_t(request.identity.key.tier - 1);
        auto& tier = RequireEngaged(tiers_[number]);
        auto* entry = Find(request.identity.key, &work);
        if (!entry) {
            // Monotonic per-tier cursor: at most entry_slots visits in total.
            auto& cursor = next_free[number];
            while (cursor < tier.entries.size()) {
                ++work.descriptor_visits;
                if (!tier.entries[cursor].desired)
                    break;
                ++cursor;
            }
            if (cursor == tier.entries.size())
                throw std::logic_error("Far-volume residency missing admitted entry");
            entry = &tier.entries[cursor++];
        }
        const bool changed = !entry->desired || entry->desired->identity != request.identity;
        if (changed) {
            entry->completion.reset();
            if (entry->eligibility != FarVolumeEligibility::BudgetEvicted || keys_changed)
                entry->eligibility = FarVolumeEligibility::Wanted;
            entry->desired = request;
        } else if (keys_changed && (entry->eligibility == FarVolumeEligibility::RequestRejected ||
                                    entry->eligibility == FarVolumeEligibility::BudgetEvicted)) {
            entry->eligibility = FarVolumeEligibility::Wanted;
        }
    }
    if (keys_changed)
        for (auto& tier : tiers_)
            RequireEngaged(tier).RebuildIndex(work);
    return true;
}
void FarVolumeResidency::Reject(Entry& entry, FarVolumeFrameResult& result) {
    const auto& desired = RequireEngaged(entry.desired);
    auto& tier = RequireEngaged(tiers_[desired.identity.key.tier - 1]);
    tier.queue.Forget(desired.identity.key);
    entry.completion.reset();
    entry.eligibility = FarVolumeEligibility::RequestRejected;
    ++result.rejected;
    ++result.tiers[desired.identity.key.tier - 1].rejected;
    if (desired.identity.key.tier == World::kFarTierCount)
        result.horizon_refused = true;
}
std::span<const std::size_t> FarVolumeResidency::Tier::EvictionOrder() {
    // Farthest first by geometric distance, then smaller canonical key. Sorted at
    // most once per frame into the admission scratch half; no allocation.
    const auto scratch = std::span(key_index).subspan(entries.size(), order.size());
    if (!eviction_sorted) {
        std::copy(order.begin(), order.end(), scratch.begin());
        std::sort(scratch.begin(), scratch.end(), [&](std::size_t a, std::size_t b) {
            const auto& ea = entries[a];
            const auto& eb = entries[b];
            return ea.eviction_distance != eb.eviction_distance
                       ? ea.eviction_distance > eb.eviction_distance
                       : RequireEngaged(ea.desired).identity.key <
                             RequireEngaged(eb.desired).identity.key;
        });
        eviction_sorted = true;
    }
    return scratch;
}
template<typename Operation>
bool FarVolumeResidency::Headroom(std::size_t number,
                                  std::uint64_t bytes,
                                  const Entry& target,
                                  FarVolumeFrameResult* result,
                                  std::uint64_t expected,
                                  const Operation& operation) {
    auto* pool = memory_.Pool(number);
    auto used = pool->used();
    const auto fits = [&] {
        return bytes <= pool->limit() && used <= pool->limit() - bytes;
    };
    if (fits() && !result)
        return true;
    if ((!fits() && number == World::kFarTierCount) || bytes > pool->limit())
        return false;
    auto& tier = RequireEngaged(tiers_[number - 1]);
    const auto& preserve = RequireEngaged(target.desired).identity.key;
    // Only settled residents farther than the target by geometric distance, then
    // key, are victims, so membership cannot depend on motion-driven order. A
    // retained completion leaves only through its own upload or rejection.
    // Other tiers cannot free this pool.
    const auto victim = [&](const Entry& entry) {
        const auto& key = RequireEngaged(entry.desired).identity.key;
        if (entry.completion || entry.uploaded.gpu_bytes() == 0 ||
            entry.eligibility == FarVolumeEligibility::BudgetEvicted ||
            entry.eviction_distance < target.eviction_distance ||
            (entry.eviction_distance == target.eviction_distance && !(preserve < key)))
            return false;
        const auto* parent = Find(World::FarTileParent(key));
        return parent && World::IsFarTileCovering(parent->uploaded.Status(parent->desired->identity,
                                                                          parent->desired->intent));
    };
    // Selection runs against one charge snapshot and changes nothing. Both walks
    // visit at most entry_slots candidates and need no allocated victim list.
    const auto order = tier.EvictionOrder();
    std::size_t selected = 0;
    bool admitted = fits();
    for (const auto index : order) {
        if (admitted)
            break;
        const auto& entry = tier.entries[index];
        if (!victim(entry))
            continue;
        const auto released = std::min(used, entry.uploaded.gpu_bytes());
        used -= released;
        ++selected;
        if (fits()) {
            admitted = true;
            break;
        }
    }
    if (!admitted || !result)
        return admitted;
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
    FarVolumeResidencyAdmissionCheckpoint(number, false, false, 1);
#endif
    World::FarVolumeMemoryLease reservation(*pool);
    // Validate the canonical snapshot atomically before lending any charge.
    // The operation's own reservation spends collateral first, then live pool
    // headroom. No estimate-sized reservation hides otherwise fitting work.
    if (!reservation.TryChargeIfUnchanged(0, expected))
        return false;
    const auto funded = [&] {
        const auto live = pool->used();
        const auto credited = std::min(live, reservation.bytes());
        return bytes <= pool->limit() && live - credited <= pool->limit() - bytes;
    };
    // A victim stays charged until its GPU object is destroyed, and lent bytes
    // are spent only after that. The first spend commits the transaction: it
    // destroys every lent victim before the spender allocates, so live memory
    // never exceeds the charged bytes. Until then a refusal restores everything.
    struct Retire {
        std::span<const std::size_t> order;
        Tier& tier;
        static void Run(void* self) noexcept {
            auto& retire = *static_cast<Retire*>(self);
            for (const auto index : retire.order) {
                auto& entry = retire.tier.entries[index];
                if (entry.lent_gpu_bytes != 0)
                    entry.uploaded.DestroyLentResource();
            }
        }
    } retire{order, tier};
    bool success = false;
    {
        auto prepayment = reservation.Prepay();
        prepayment.Pin(expected);
        prepayment.OnCommit(&Retire::Run, &retire);
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
        FarVolumeResidencyAdmissionCheckpoint(number, false, false, 2);
#endif
        std::size_t remaining = selected;
        for (const auto index : order) {
            // A release between selection and this walk can remove the need for
            // the next victim. The operation still reserves its actual bytes.
            if (funded() || remaining == 0)
                break;
            auto& entry = tier.entries[index];
            if (!victim(entry))
                continue;
            entry.lent_gpu_bytes = entry.uploaded.gpu_bytes();
            if (!entry.uploaded.LendGpuCharge(reservation))
                std::terminate();
            // Preserve the established callback observation during admission;
            // eligibility rolls back with the charge while nothing was spent.
            entry.eligibility_before_lending = entry.eligibility;
            entry.eligibility = FarVolumeEligibility::BudgetEvicted;
            if (--remaining == 0)
                break;
        }
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
        FarVolumeResidencyAdmissionCheckpoint(number, false, false, 3);
#endif
        if (funded() && pool->TryReserveIfUnchanged(0, expected))
            success = operation(reservation, prepayment);
        // A successful operation holds the new memory, so the victims must go
        // even if it never needed their bytes.
        if (success)
            prepayment.Commit();
        const bool spent = prepayment.committed();
        // Each walk is bounded by entry_slots. Before the commit a failure returns
        // the original charges without admission; the GPU objects were never
        // destroyed. After it the victims are gone and only their unspent bytes
        // return to the pool, with the reservation.
        auto lent = selected - remaining;
        for (const auto index : order) {
            if (lent == 0)
                break;
            auto& entry = tier.entries[index];
            if (entry.lent_gpu_bytes == 0)
                continue;
            if (spent) {
                tier.queue.Forget(RequireEngaged(entry.desired).identity.key);
                entry.uploaded = FarVolumeUploadedTile{};
                entry.eligibility = FarVolumeEligibility::BudgetEvicted;
                ++result->evicted;
                ++result->tiers[number - 1].evicted;
            } else {
                if (!entry.uploaded.RestoreGpuCharge(reservation, entry.lent_gpu_bytes))
                    std::terminate();
                entry.eligibility = entry.eligibility_before_lending;
            }
            entry.lent_gpu_bytes = 0;
            --lent;
        }
    }
    return success;
}
bool FarVolumeResidency::StartBuild(Entry& entry,
                                    std::size_t held,
                                    const FarVolumeAuthorityProducer& producer,
                                    FarVolumeFrameResult& result,
                                    World::FarVolumeMemoryLease* prepaid,
                                    World::FarVolumeMemoryPool::Prepayment* prepayment) {
    const auto& desired = RequireEngaged(entry.desired);
    const auto n = desired.identity.key.tier;
    auto& tier = RequireEngaged(tiers_[n - 1]);
    const auto fail_start = [&] {
        if (prepayment && prepayment->changed()) {
            tier.queue.Forget(desired.identity.key);
            entry.eligibility = FarVolumeEligibility::Wanted;
        } else {
            Reject(entry, result);
        }
        return false;
    };
    // A replacement waits for its cancelled predecessor's worker. Decide that
    // before the producer allocates: a spend commits the lent victims, and they
    // must not die for a build that cannot dispatch yet.
    if (prepaid && tier.queue.WorkerRunning(desired.identity.key)) {
        entry.eligibility = FarVolumeEligibility::Wanted;
        return false;
    }
    std::optional<World::FarVolumeAuthority> authority;
    try {
        authority = producer(desired, *memory_.Pool(n));
    } catch (...) {
        return fail_start();
    }
    if (!authority) {
        return fail_start();
    }
    FarVolumeSubmitStatus submitted;
    try {
        submitted = tier.queue.Submit(
            {desired.identity, desired.intent, *authority, desired.water, desired.water_bound});
    } catch (...) {
        return fail_start();
    }
    if (submitted != FarVolumeSubmitStatus::Queued &&
        submitted != FarVolumeSubmitStatus::Coalesced &&
        submitted != FarVolumeSubmitStatus::Duplicate) {
        // Full includes forgotten running descriptors: terminal refusal,
        // not repeated producer allocations while drain catches up.
        return fail_start();
    }
    const std::array key{desired.identity.key};
    if (prepayment && !prepayment->Admit())
        return fail_start();
    const auto count = tier.queue.Pump(1, key, held, prepaid);
    result.dispatched += count;
    result.tiers[n - 1].dispatched += count;
    const bool dispatched = count != 0;
    entry.eligibility = dispatched ? FarVolumeEligibility::Building : FarVolumeEligibility::Pending;
    if (!dispatched && prepaid) {
        if (tier.queue.WaitingForWorker(desired.identity.key)) {
            tier.queue.Forget(desired.identity.key);
            entry.eligibility = FarVolumeEligibility::Wanted;
            return false;
        }
        return fail_start();
    }
    return dispatched;
}
FarVolumeFrameResult FarVolumeResidency::AdvanceFrame(double x,
                                                      double z,
                                                      const FarVolumeFrameLimits& limits,
                                                      const FarVolumeAuthorityProducer& producer,
                                                      const FarVolumeUploadBackend& backend) {
    Guard const guard(*this);
    FarVolumeFrameResult result;
    if (!std::isfinite(x))
        x = 0;
    if (!std::isfinite(z))
        z = 0;
    for (auto& tier : tiers_) {
        if (!tier)
            throw std::logic_error("Far-volume residency missing tier");
        tier->queue.Pump(0);
        tier->order.clear();
        tier->eviction_sorted = false;
        std::size_t held = 0;
        for (const auto& entry : tier->entries)
            held += entry.completion.has_value();
        for (std::size_t i = 0; i < tier->entries.size(); ++i) {
            auto& entry = tier->entries[i];
            if (!entry.desired)
                continue;
            tier->order.push_back(i);
            // Eviction remains geometric; motion only orders builds and uploads.
            entry.eviction_distance =
                World::FarTileNearestDistance(entry.desired->identity.key, x, z);
            entry.distance = World::FarTilePriorityDistance(
                entry.desired->identity.key, x, z, limits.motion, entry.eviction_distance);
            if ((entry.eligibility == FarVolumeEligibility::Building ||
                 entry.eligibility == FarVolumeEligibility::Pending) &&
                held < tier->completion_slots) {
                auto completed =
                    tier->queue.TakeCompleted(entry.desired->identity, entry.desired->intent);
                if (completed) {
                    ++result.completed;
                    ++result.tiers[entry.desired->identity.key.tier - 1].completed;
                    tier->queue.Forget(entry.desired->identity.key);
                    if (completed->status() == FarVolumeBuildStatus::Ready ||
                        completed->status() == FarVolumeBuildStatus::ReadyEmpty) {
                        entry.completion.emplace(std::move(*completed));
                        entry.eligibility = FarVolumeEligibility::Ready;
                        ++held;
                    } else {
                        Reject(entry, result);
                    }
                }
            }
        }
        std::sort(tier->order.begin(), tier->order.end(), [&](std::size_t a, std::size_t b) {
            const auto& ak = tier->entries[a].desired->identity.key;
            const auto& bk = tier->entries[b].desired->identity.key;
            const auto ad = tier->entries[a].distance;
            const auto bd = tier->entries[b].distance;
            return ad != bd ? ad < bd : ak < bk;
        });
    }
    const auto fits_at =
        [](const World::FarVolumeMemoryPool& pool, std::uint64_t used, std::uint64_t bytes) {
            return bytes <= pool.limit() && used <= pool.limit() - bytes;
        };
    const auto fits = [&](const World::FarVolumeMemoryPool& pool, std::uint64_t bytes) {
        return fits_at(pool, pool.used(), bytes);
    };
    const auto ready = [](const Entry& entry) {
        return entry.eligibility == FarVolumeEligibility::Ready && entry.completion.has_value();
    };
    // Upload reserves the new GPU bytes before releasing the old pair and the
    // completion. One that releases at least as much can never block another.
    const auto grows = [](const Entry& entry, std::uint64_t bytes) {
        const auto old_bytes = entry.uploaded.gpu_bytes();
        return bytes > old_bytes && bytes - old_bytes > entry.completion->retained_bytes();
    };
    const auto count_upload = [&](std::size_t n) {
        ++result.upload_attempts;
        ++result.tiers[n - 1].upload_attempts;
    };
    const auto finish_upload = [&](std::size_t n, Entry& entry, std::uint64_t bytes) {
        entry.completion.reset();
        entry.eligibility = FarVolumeEligibility::Settled;
        ++result.uploaded;
        ++result.tiers[n - 1].uploaded;
        result.successful_upload_bytes += bytes;
        result.tiers[n - 1].successful_upload_bytes += bytes;
    };
    // False when atomic admission refused after the owner-side check: a worker
    // raced. The entry stays Ready and this tier takes no latch this frame.
    const auto upload = [&](std::size_t n,
                            Entry& entry,
                            std::uint64_t bytes,
                            FarVolumeUploadedTile* staged = nullptr) {
        const auto& desired = RequireEngaged(entry.desired);
        count_upload(n);
        const auto remaining = limits.upload_bytes - result.upload_bytes;
        result.upload_bytes += bytes;
        result.tiers[n - 1].upload_bytes += bytes;
        auto error = FarVolumeUploadError::None;
        if (!UploadFarVolume(*entry.completion,
                             desired.identity,
                             desired.intent,
                             memory_,
                             remaining,
                             backend,
                             staged ? *staged : entry.uploaded,
                             &error)) {
            if (error != FarVolumeUploadError::AdmissionRefused) {
                Reject(entry, result);
                return true;
            }
            result.upload_bytes -= bytes;
            result.tiers[n - 1].upload_bytes -= bytes;
            return false;
        }
        if (!staged)
            finish_upload(n, entry, bytes);
        return true;
    };
    // One global upload budget, V5 first. Frame deferral retains Ready CPU data.
    for (std::size_t n = tiers_.size(); n > 0; --n) {
        auto& tier = RequireEngaged(tiers_[n - 1]);
        const auto& pool = *memory_.Pool(n);
        bool refused = false;
        // Motion orders only uploads that fit and cannot block another entry.
        // A blocked entry is skipped without an attempt or any change.
        for (const auto i : tier.order) {
            if (result.upload_attempts == limits.uploads)
                break;
            auto& entry = tier.entries[i];
            if (!ready(entry))
                continue;
            const auto bytes = UploadBytes(entry.completion->mesh());
            if (!bytes || *bytes > limits.upload_bytes) {
                count_upload(n);
                Reject(entry, result);
                continue;
            }
            if (*bytes > limits.upload_bytes - result.upload_bytes || !fits(pool, *bytes) ||
                grows(entry, *bytes))
                continue;
            if (!upload(n, entry, *bytes)) {
                refused = true;
                break;
            }
        }
        // One restart per tier per frame bounds work if worker charges change.
        bool restarted = false;
        // Everything else is decided in canonical order against one charge
        // snapshot. A step uploads, rejects, restarts once, or stops this tier.
        while (!refused && result.upload_attempts != limits.uploads) {
            const auto used = pool.used();
            std::array<Entry*, 2> fitting{};
            Entry* farthest_blocked = nullptr;
            Entry* invalid = nullptr;
            bool deferred = false;
            for (const auto i : tier.order) {
                auto& entry = tier.entries[i];
                if (!ready(entry))
                    continue;
                const auto bytes = UploadBytes(entry.completion->mesh());
                if (!bytes || *bytes > limits.upload_bytes) {
                    invalid = &entry;
                } else if (*bytes > limits.upload_bytes - result.upload_bytes) {
                    // Frame bytes come first: a completion that cannot upload
                    // this frame is never released for lack of memory either,
                    // since worker charges may free room before the next frame.
                    deferred = true;
                } else if (!fits_at(pool, used, *bytes)) {
                    if (!farthest_blocked || GeometricallyBefore(*farthest_blocked, entry))
                        farthest_blocked = &entry;
                } else {
                    auto& slot = fitting[grows(entry, *bytes) ? 1 : 0];
                    if (!slot || GeometricallyBefore(entry, *slot))
                        slot = &entry;
                }
            }
            if (invalid) {
                count_upload(n);
                Reject(*invalid, result);
                continue;
            }
            if (auto* entry = fitting[0] ? fitting[0] : fitting[1]) {
                refused = !upload(n, *entry, *UploadBytes(entry->completion->mesh()));
                continue;
            }
            // An upload that waits for frame bytes holds every latch: no release
            // or eviction is decided while one is deferred.
            if (deferred || !farthest_blocked)
                break;
            // No retained completion fits. Admit the nearest one that settled
            // victims can make room for; otherwise release the farthest.
            const auto blocked = [&](const Entry& entry) {
                if (!ready(entry))
                    return false;
                const auto bytes = UploadBytes(entry.completion->mesh());
                return bytes && *bytes <= limits.upload_bytes && !fits(pool, *bytes);
            };
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
            FarVolumeResidencyAdmissionCheckpoint(n, false, false);
#endif
            Entry* admitted = nullptr;
            for (auto* entry = NextNearest(tier, nullptr, blocked); entry;
                 entry = NextNearest(tier, entry, blocked)) {
                if (Headroom(n,
                             *UploadBytes(entry->completion->mesh()),
                             *entry,
                             nullptr,
                             used,
                             [](auto&, auto&) { return true; })) {
                    admitted = entry;
                    break;
                }
            }
            if (!admitted) {
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
                FarVolumeResidencyAdmissionCheckpoint(n, false, true);
#endif
                // The scan found every Ready entry blocked at `used`. A worker
                // release can invalidate both that set and Headroom's refusal.
                // Revalidate at the rejection decision; retain all completions
                // when charges keep changing, for the next frame to retry.
                if (pool.used() != used) {
                    if (restarted)
                        break;
                    restarted = true;
                    continue;
                }
                count_upload(n);
                Reject(*farthest_blocked, result);
                continue;
            }
            // Success also needs the canonical snapshot: a newly fitting
            // completion must run before this admission can take any victims.
            if (pool.used() != used) {
                if (restarted)
                    break;
                restarted = true;
                continue;
            }
            const auto bytes = *UploadBytes(admitted->completion->mesh());
            if (bytes > limits.upload_bytes - result.upload_bytes)
                break;
            FarVolumeUploadedTile staged;
            const bool accepted = Headroom(n, bytes, *admitted, &result, used, [&](auto&, auto&) {
                const bool proceed = upload(n, *admitted, bytes, &staged);
                // Terminal upload failures reject, but never spend victims.
                return proceed && ready(*admitted);
            });
            if (accepted) {
                admitted->uploaded = std::move(staged);
                finish_upload(n, *admitted, bytes);
            } else if (pool.used() != used && ready(*admitted)) {
                if (restarted)
                    break;
                restarted = true;
                continue;
            } else {
                refused = true;
            }
        }
    }
    // One global dispatch budget; explicit single-key Pump avoids fallback.
    for (std::size_t n = tiers_.size(); n > 0; --n) {
        auto& tier = RequireEngaged(tiers_[n - 1]);
        const auto& pool = *memory_.Pool(n);
        // Retained results share the queue allowance until upload or discard.
        std::size_t held = 0;
        for (const auto& entry : tier.entries)
            held += entry.completion.has_value();
        const auto count_build = [&] {
            ++result.build_attempts;
            ++result.tiers[n - 1].build_attempts;
        };
        const auto exhausted = [&] {
            return result.build_attempts == limits.builds || tier.queue.ResultCapacity(held) == 0;
        };
        const auto dispatch = [&](Entry& entry, World::FarVolumeMemoryLease* prepaid = nullptr) {
            const std::array key{RequireEngaged(entry.desired).identity.key};
            const auto dispatched = tier.queue.Pump(1, key, held, prepaid);
            result.dispatched += dispatched;
            result.tiers[n - 1].dispatched += dispatched;
            return dispatched != 0;
        };
        const auto start = [&](Entry& entry,
                               World::FarVolumeMemoryLease* prepaid = nullptr,
                               World::FarVolumeMemoryPool::Prepayment* prepayment = nullptr) {
            return StartBuild(entry, held, producer, result, prepaid, prepayment);
        };
        // A Wanted entry whose estimate does not fit the live charges.
        const auto blocked = [&](const Entry& entry) {
            return entry.eligibility == FarVolumeEligibility::Wanted && producer &&
                   entry.desired->build_headroom_bytes <= pool.limit() &&
                   !fits(pool, entry.desired->build_headroom_bytes);
        };
        // The nearest blocked entry that may still claim memory: any, while a
        // retained completion can release bytes; else one victims can admit.
        const auto claimant = [&] {
            for (auto* entry = NextNearest(tier, nullptr, blocked); entry;
                 entry = NextNearest(tier, entry, blocked)) {
                if (held != 0 || Headroom(n,
                                          entry->desired->build_headroom_bytes,
                                          *entry,
                                          nullptr,
                                          pool.used(),
                                          [](auto&, auto&) { return true; }))
                    return entry;
            }
            return static_cast<Entry*>(nullptr);
        };
        bool restarted = false;
        for (bool pump = true; !exhausted(); pump = false) {
            const auto used = pool.used();
            auto* gate = claimant();
            // Motion orders only builds that fit without overtaking the gate.
            for (const auto i : tier.order) {
                auto& entry = tier.entries[i];
                if (entry.eligibility != FarVolumeEligibility::Wanted &&
                    entry.eligibility != FarVolumeEligibility::Pending)
                    continue;
                if (exhausted())
                    break;
                if (entry.eligibility == FarVolumeEligibility::Pending) {
                    if (pump) {
                        count_build();
                        if (dispatch(entry))
                            entry.eligibility = FarVolumeEligibility::Building;
                    }
                    continue;
                }
                const auto estimate = entry.desired->build_headroom_bytes;
                if (!producer || estimate > pool.limit()) {
                    count_build();
                    Reject(entry, result);
                    continue;
                }
                if (!fits(pool, estimate) || (gate && GeometricallyBefore(*gate, entry)))
                    continue;
                count_build();
                start(entry);
                gate = claimant();
            }
            // Latches wait until no retained completion can still release bytes.
            if (exhausted() || held != 0)
                break;
            gate = claimant();
            if (gate) {
                if (pool.used() != used) {
                    if (restarted)
                        break;
                    restarted = true;
                    continue;
                }
                // Producer, queue admission and enqueue all run while the
                // selected resources remain intact. A refused step restores them.
                if (!Headroom(n,
                              gate->desired->build_headroom_bytes,
                              *gate,
                              &result,
                              used,
                              [&](auto& reservation, auto& prepayment) {
                                  count_build();
                                  return start(*gate, &reservation, &prepayment);
                              })) {
                    if (pool.used() != used && gate->eligibility == FarVolumeEligibility::Wanted &&
                        !restarted) {
                        restarted = true;
                        continue;
                    }
                    break;
                }
                continue;
            }
            // Final refusal needs a quiet tier: no victims suffice and neither a
            // retained completion nor a running build can change that.
            auto* refused = NextNearest(tier, nullptr, blocked);
            if (!refused || tier.queue.Stats().running != 0 ||
                std::any_of(tier.order.begin(), tier.order.end(), [&](std::size_t i) {
                    const auto state = tier.entries[i].eligibility;
                    return state == FarVolumeEligibility::Pending ||
                           state == FarVolumeEligibility::Building;
                }))
                break;
#if defined(LUMINUMBRA_TEST_RESIDENCY_ADMISSION)
            FarVolumeResidencyAdmissionCheckpoint(n, true, true);
#endif
            // Claimant/blocked walks may have sampled charges before a worker
            // release. Only latch against the same still-blocked memory state.
            if (pool.used() != used ||
                fits_at(pool, used, refused->desired->build_headroom_bytes)) {
                if (restarted)
                    break;
                restarted = true;
                continue;
            }
            count_build();
            Reject(*refused, result);
        }
    }
    return result;
}
std::optional<FarVolumeResidentObservation>
FarVolumeResidency::Observe(const World::FarTileKey& key) const {
    CheckOwner();
    const auto* entry = Find(key);
    if (!entry || !entry->desired)
        return {};
    return FarVolumeResidentObservation{
        entry->desired->identity,
        entry->eligibility,
        entry->uploaded.Status(entry->desired->identity, entry->desired->intent),
        entry->completion ? entry->completion->retained_bytes() : 0,
        entry->uploaded.gpu_bytes(),
        entry->completion ? UploadBytes(entry->completion->mesh())
                                .value_or(std::numeric_limits<std::uint64_t>::max())
                          : 0,
        entry->uploaded.identity(),
        entry->uploaded.request(),
        entry->uploaded.water_complete(),
        entry->uploaded.water_known_dry(),
        entry->uploaded.terrain_indices(),
        entry->uploaded.water_indices()};
}
const FarVolumeGpuAllocation* FarVolumeResidency::Resource(const World::FarTileKey& key) const {
    CheckOwner();
    const auto* entry = Find(key);
    return entry ? entry->uploaded.resource() : nullptr;
}
std::array<FarVolumeTierObservation, World::kFarTierCount> FarVolumeResidency::Snapshot() const {
    CheckOwner();
    std::array<FarVolumeTierObservation, World::kFarTierCount> result{};
    for (std::size_t i = 0; i < tiers_.size(); ++i) {
        auto& observation = result[i];
        const auto memory = memory_.Stats(i + 1);
        if (memory)
            observation.memory = *memory;
        for (const auto& entry : RequireEngaged(tiers_[i]).entries) {
            if (!entry.desired)
                continue;
            ++observation.wanted;
            switch (entry.eligibility) {
                case FarVolumeEligibility::Wanted:
                    break;
                case FarVolumeEligibility::Pending:
                    ++observation.pending;
                    break;
                case FarVolumeEligibility::Building:
                    ++observation.building;
                    break;
                case FarVolumeEligibility::Ready:
                    ++observation.ready;
                    break;
                case FarVolumeEligibility::Settled:
                    ++observation.settled;
                    break;
                case FarVolumeEligibility::RequestRejected:
                    ++observation.request_rejected;
                    break;
                case FarVolumeEligibility::BudgetEvicted:
                    ++observation.budget_evicted;
                    break;
            }
            const auto coverage =
                entry.uploaded.Status(entry.desired->identity, entry.desired->intent);
            observation.uploaded_pairs += coverage.state == World::FarTileState::Uploaded;
            observation.empty_pairs += coverage.state == World::FarTileState::Empty;
            observation.covering += World::IsFarTileCovering(coverage);
            observation.ready_cpu_bytes +=
                entry.completion ? entry.completion->retained_bytes() : 0;
            observation.retained_gpu_bytes += entry.uploaded.gpu_bytes();
            observation.retained_water_indices += entry.uploaded.water_indices();
            if (World::IsFarTileCovering(coverage) && entry.uploaded.water_complete()) {
                observation.water_known_dry_tiles += entry.uploaded.water_known_dry();
                observation.water_wet_tiles += !entry.uploaded.water_known_dry();
            }
        }
    }
    return result;
}
bool FarVolumeResidency::CoarseMayYield(const World::FarTileKey& key) const {
    CheckOwner();
    const auto* coarse = Find(key);
    if (!coarse || key.tier <= 1 || key.tier > World::kFarTierCount)
        return false;
    for (std::int64_t z = 0; z < 2; ++z)
        for (std::int64_t x = 0; x < 2; ++x) {
            const World::FarTileKey child{
                std::uint8_t(key.tier - 1), key.tx * 2 + x, key.tz * 2 + z};
            const auto* entry = Find(child);
            if (!entry || !entry->desired ||
                !World::IsFarTileCovering(
                    entry->uploaded.Status(entry->desired->identity, entry->desired->intent)))
                return false;
        }
    return true;
}
void FarVolumeResidency::CancelAndDrain() {
    Guard const guard(*this);
    for (auto& tier : tiers_)
        RequireEngaged(tier).queue.CancelAndDrain();
    for (auto& tier : tiers_) {
        auto& value = RequireEngaged(tier);
        for (auto& entry : value.entries)
            entry = Entry{};
        value.index_count = 0;
    }
}
std::size_t FarVolumeResidency::VisitDraws(FarVolumeDrawVisitor visitor, void* context) {
    Guard const guard(*this);
    if (!visitor)
        return 0;
    std::size_t count = 0;
    for (std::size_t number = tiers_.size(); number > 0; --number) {
        const auto& dimensions = World::kFarTierTable[number - 1];
        const auto edge = std::int64_t(dimensions.tile_edge_meters);
        for (const auto& entry : RequireEngaged(tiers_[number - 1]).entries) {
            if (!entry.desired)
                continue;
            const auto& identity = entry.desired->identity;
            const auto coverage = entry.uploaded.Status(identity, entry.desired->intent);
            if (!World::IsFarTileCovering(coverage) || !entry.uploaded.resource())
                continue;
            const auto& request = entry.uploaded.request();
            FarVolumeDrawRecord record{
                identity,
                request,
                {identity.key.tx * edge, request.span.min_y, identity.key.tz * edge},
                entry.uploaded.resource(),
                World::FarWantedRadiusMeters(number),
                double(dimensions.sample_spacing_meters) / 2,
                {}};
            record.terrain_indices = entry.uploaded.terrain_indices();
            record.water_indices = entry.uploaded.water_indices();
            record.arrival.eligible = CoarseMayYield(identity.key);
            if (record.arrival.eligible) {
                record.arrival.finer_outer_radius_meters = World::FarWantedRadiusMeters(number - 1);
                for (std::int64_t z = 0; z < 2; ++z) {
                    for (std::int64_t x = 0; x < 2; ++x) {
                        const World::FarTileKey child{std::uint8_t(number - 1),
                                                      identity.key.tx * 2 + x,
                                                      identity.key.tz * 2 + z};
                        record.arrival.children[static_cast<std::size_t>(x + 2 * z)] =
                            Find(child)->uploaded.request().span;
                    }
                }
            }
            visitor(context, record);
            ++count;
        }
    }
    return count;
}
} // namespace Luminumbra::Rendering
