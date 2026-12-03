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
namespace {
// Cap replacement preflights per active upload without allocating search state.
constexpr std::size_t kReplacementPreflightLimit = 4;

// Construction and residency selection guarantee these values are present.
template<typename Optional>
auto& RequireEngaged(Optional& value) {
    if (!value)
        throw std::logic_error("Far-volume residency missing required state");
    return *value;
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
    if (mesh.vertices.size() > max / sizeof(VoxelVertex) ||
        mesh.indices.size() > max / sizeof(std::uint32_t))
        return {};
    const auto vertices = std::uint64_t(mesh.vertices.size()) * sizeof(VoxelVertex);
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
FarVolumeResidency::HeadroomAdmission
FarVolumeResidency::Headroom(std::size_t number,
                             std::uint64_t bytes,
                             const World::FarTileKey& preserve,
                             const Entry* protected_entry,
                             AdmissionMode mode) {
    const bool planning = mode != AdmissionMode::Upload;
    if (mode == AdmissionMode::SelectVictims) {
        // Validate the whole selection before marking any victim. Both walks
        // use the same projected charge, independent of worker timing.
        const auto preflight =
            Headroom(number, bytes, preserve, protected_entry, AdmissionMode::Preflight);
        if (!preflight.admitted)
            return preflight;
    }
    auto* pool = memory_.Pool(number);
    auto& tier = RequireEngaged(tiers_[number - 1]);
    auto used = planning ? tier.admission_used : pool->used();
    const auto fits = [&] {
        return bytes <= pool->limit() && used <= pool->limit() - bytes;
    };
    const auto admit = [&] {
        // fits() bounds this sum by the pool limit. Commit virtual releases and
        // reserve this plan's peak once, only after a successful selection.
        if (mode == AdmissionMode::SelectVictims)
            tier.admission_used = used + bytes;
        return HeadroomAdmission{true, false};
    };
    HeadroomAdmission admission;
    if (fits())
        return admit();
    if (number == World::kFarTierCount || bytes > pool->limit())
        return {};
    if (!planning && !protected_entry)
        return {};
    const auto* target = Find(preserve);
    if (!target)
        return {};
    const auto permitted = [&](const Entry& entry) {
        if (!entry.desired || entry.eligibility == FarVolumeEligibility::BudgetEvicted ||
            entry.admission_victim || (!entry.completion && entry.uploaded.gpu_bytes() == 0))
            return false;
        const auto& key = entry.desired->identity.key;
        if (entry.eviction_distance < target->eviction_distance ||
            (entry.eviction_distance == target->eviction_distance && !(preserve < key)))
            return false;
        const auto* parent = Find(World::FarTileParent(key));
        return parent && World::IsFarTileCovering(parent->uploaded.Status(parent->desired->identity,
                                                                          parent->desired->intent));
    };
    // After selection, an upload probe only reports whether a proposed pull
    // would have needed its active entry. No victim walk or mutation is allowed.
    if (!planning)
        return {false, protected_entry && permitted(*protected_entry)};
    // Only evict tiles farther than the target by geometric distance, then key,
    // so the final resident set cannot depend on motion-driven build/upload order.
    // Among permitted victims, keep farthest first, then smaller canonical key.
    // Other tiers cannot free this pool.
    const auto before = [](const Entry& a, const Entry& b) {
        return a.eviction_distance != b.eviction_distance
                   ? a.eviction_distance > b.eviction_distance
                   : RequireEngaged(a.desired).identity.key <
                         RequireEngaged(b.desired).identity.key;
    };
    const Entry* previous = nullptr;
    bool skipped_protected = false;
    // Each planning pass visits at most entry_slots candidates, each selected
    // by one entry_slots scan. The cursor needs no allocated victim list.
    for (std::size_t step = 0; step < tier.entries.size(); ++step) {
        Entry* candidate = nullptr;
        for (auto& entry : tier.entries) {
            if (!entry.desired || (previous && !before(*previous, entry)) || !permitted(entry))
                continue;
            if (!candidate || before(entry, *candidate))
                candidate = &entry;
        }
        if (!candidate)
            break;
        previous = candidate;
        if (candidate == protected_entry || candidate->admission_protected) {
            skipped_protected |= candidate == protected_entry;
            continue;
        }
        auto& entry = *candidate;
        if (mode == AdmissionMode::SelectVictims)
            entry.admission_victim = true;
        // Subtract separately to avoid overflowing a combined release count.
        used -= std::min(used, entry.uploaded.gpu_bytes());
        if (entry.completion)
            used -= std::min(used, entry.completion->retained_bytes());
        if (fits())
            return admit();
    }
    admission.evicts_protected = skipped_protected;
    return admission;
}
void FarVolumeResidency::PrepareAdmission(const FarVolumeFrameLimits& limits,
                                          bool has_producer,
                                          FarVolumeFrameResult& result) {
    if (limits.uploads == 0 && limits.builds == 0)
        return;
    std::size_t upload_preflights = 0, build_preflights = 0;
    auto remaining_upload_bytes = limits.upload_bytes;
    // Pending dispatches need attempts without new authority admission. Reserve
    // them across all five tiers before selecting any Wanted build's victims,
    // even if uploads must first free their result slots. Saturate at the limit.
    for (const auto& tier : tiers_) {
        for (const auto& entry : RequireEngaged(tier).entries) {
            if (entry.eligibility == FarVolumeEligibility::Pending &&
                build_preflights < limits.builds)
                ++build_preflights;
        }
    }
    // Each pass is bounded by the configured V1-V5 entry_slots. Headroom keeps
    // its existing entry_slots squared victim-walk bound, with at most one
    // transactional preflight per frame upload/build allowance. No new scratch grows.
    for (std::size_t n = tiers_.size(); n > 0; --n) {
        auto& tier = RequireEngaged(tiers_[n - 1]);
        // Protect retained rebuilds that release bytes on success. Freeze this
        // set before any upload or rejection can release a completion. Compare
        // by subtraction so the retained GPU + CPU sum cannot overflow.
        std::size_t held = 0, pending = 0;
        for (auto& entry : tier.entries) {
            held += entry.completion.has_value();
            pending += entry.eligibility == FarVolumeEligibility::Pending;
            entry.admission_protected = false;
            entry.admission_victim = false;
            entry.admission_build_plan = AdmissionPlan::Unplanned;
            entry.admission_upload_plan = AdmissionPlan::Unplanned;
            if (limits.uploads == 0 || entry.eligibility != FarVolumeEligibility::Ready ||
                !entry.completion || entry.uploaded.gpu_bytes() == 0)
                continue;
            const auto bytes = UploadBytes(entry.completion->mesh());
            const auto gpu = entry.uploaded.gpu_bytes();
            entry.admission_protected =
                bytes && *bytes <= limits.upload_bytes &&
                (*bytes < gpu || *bytes - gpu < entry.completion->retained_bytes());
        }
        tier.admission_used = memory_.Pool(n)->used();
        auto build_slots = tier.queue.ResultCapacity(held);
        // A Pending request may take a result slot before any Wanted request.
        build_slots -= std::min(build_slots, pending);
        // order is geometric distance, then canonical key, at this point.
        // Reserve every successful plan against projected charges, without
        // assuming any backend upload will succeed or release retained bytes.
        for (const auto index : tier.order) {
            auto& entry = tier.entries[index];
            if (entry.admission_victim)
                continue;
            if (upload_preflights < limits.uploads &&
                entry.eligibility == FarVolumeEligibility::Ready && entry.completion) {
                ++upload_preflights;
                const auto bytes = UploadBytes(entry.completion->mesh());
                if (bytes && *bytes <= remaining_upload_bytes) {
                    const bool admitted = Headroom(n,
                                                   *bytes,
                                                   RequireEngaged(entry.desired).identity.key,
                                                   nullptr,
                                                   AdmissionMode::SelectVictims)
                                              .admitted;
                    entry.admission_upload_plan =
                        admitted ? AdmissionPlan::Admitted : AdmissionPlan::Refused;
                    if (admitted)
                        remaining_upload_bytes -= *bytes;
                }
            } else if (has_producer && build_preflights < limits.builds && build_slots != 0 &&
                       entry.eligibility == FarVolumeEligibility::Wanted) {
                ++build_preflights;
                const auto& desired = RequireEngaged(entry.desired);
                const bool admitted = Headroom(n,
                                               desired.build_headroom_bytes,
                                               desired.identity.key,
                                               nullptr,
                                               AdmissionMode::SelectVictims)
                                          .admitted;
                entry.admission_build_plan =
                    admitted ? AdmissionPlan::Admitted : AdmissionPlan::Refused;
                if (admitted)
                    --build_slots;
            }
        }
        for (auto& entry : tier.entries) {
            if (!entry.admission_victim)
                continue;
            tier.queue.Forget(RequireEngaged(entry.desired).identity.key);
            entry.completion.reset();
            entry.uploaded = FarVolumeUploadedTile{};
            entry.eligibility = FarVolumeEligibility::BudgetEvicted;
            ++result.evicted;
            ++result.tiers[n - 1].evicted;
        }
        std::sort(tier.order.begin(), tier.order.end(), [&](std::size_t a, std::size_t b) {
            const auto& aa = tier.entries[a];
            const auto& bb = tier.entries[b];
            return aa.distance != bb.distance ? aa.distance < bb.distance
                                              : RequireEngaged(aa.desired).identity.key <
                                                    RequireEngaged(bb.desired).identity.key;
        });
    }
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
            const auto ad = tier->entries[a].eviction_distance;
            const auto bd = tier->entries[b].eviction_distance;
            return ad != bd ? ad < bd : ak < bk;
        });
    }
    PrepareAdmission(limits, bool(producer), result);
    // One global upload budget, V5 first. Frame deferral retains Ready CPU data.
    const auto upload = [&](std::size_t n, Entry& entry) {
        if (entry.eligibility != FarVolumeEligibility::Ready || !entry.completion)
            return;
        const auto bytes = UploadBytes(entry.completion->mesh());
        if (!bytes || *bytes > limits.upload_bytes) {
            ++result.upload_attempts;
            ++result.tiers[n - 1].upload_attempts;
            Reject(entry, result);
            return;
        }
        if (*bytes > limits.upload_bytes - result.upload_bytes)
            return;
        const auto& desired = RequireEngaged(entry.desired);
        const bool admitted = Headroom(n, *bytes, desired.identity.key).admitted;
        // Unplanned uploads and successful plans facing new live pressure keep
        // their completion and attempt until the next geometric admission round.
        if (!admitted && entry.admission_upload_plan != AdmissionPlan::Refused)
            return;
        ++result.upload_attempts;
        ++result.tiers[n - 1].upload_attempts;
        if (!admitted) {
            Reject(entry, result);
            return;
        }
        const auto remaining = limits.upload_bytes - result.upload_bytes;
        result.upload_bytes += *bytes;
        result.tiers[n - 1].upload_bytes += *bytes;
        FarVolumeUploadError error = FarVolumeUploadError::None;
        if (!UploadFarVolume(*entry.completion,
                             desired.identity,
                             desired.intent,
                             memory_,
                             remaining,
                             backend,
                             entry.uploaded,
                             &error)) {
            // A worker can consume headroom between the live probe and reserve.
            // Preserve successfully planned work through that admission race too.
            if (error == FarVolumeUploadError::AdmissionRefused &&
                entry.admission_upload_plan == AdmissionPlan::Admitted)
                return;
            Reject(entry, result);
            return;
        }
        entry.completion.reset();
        entry.eligibility = FarVolumeEligibility::Settled;
        ++result.uploaded;
        ++result.tiers[n - 1].uploaded;
        result.successful_upload_bytes += *bytes;
        result.tiers[n - 1].successful_upload_bytes += *bytes;
    };
    const auto schedule_upload =
        [&](std::size_t n, Tier& tier, Entry& entry, std::size_t position) {
            if (entry.eligibility != FarVolumeEligibility::Ready || !entry.completion)
                return;
            const auto bytes = UploadBytes(entry.completion->mesh());
            if (!bytes || *bytes > limits.upload_bytes) {
                upload(n, entry);
                return;
            }
            if (*bytes > limits.upload_bytes - result.upload_bytes)
                return;
            const auto own_admission =
                Headroom(n, *bytes, RequireEngaged(entry.desired).identity.key);
            const auto find_replacement = [&] {
                // Bounded by this tier's entry_slots; pull at most one replacement,
                // with no recursive pulls or allocation of a deferred work list.
                std::size_t preflights = 0;
                auto fallback = tier.order.size();
                for (std::size_t next = position + 1; next < tier.order.size(); ++next) {
                    auto& replacement = tier.entries[tier.order[next]];
                    if (replacement.eligibility != FarVolumeEligibility::Ready ||
                        !replacement.completion)
                        continue;
                    const auto replacement_bytes = UploadBytes(replacement.completion->mesh());
                    if (!replacement_bytes ||
                        *replacement_bytes > limits.upload_bytes - result.upload_bytes ||
                        (replacement.uploaded.gpu_bytes() <= *replacement_bytes &&
                         replacement.completion->retained_bytes() <=
                             *replacement_bytes - replacement.uploaded.gpu_bytes()))
                        continue;
                    // Refused candidates cannot hide an independently admissible
                    // rebuild within the fixed additional preflight budget.
                    const auto replacement_admission =
                        Headroom(n,
                                 *replacement_bytes,
                                 RequireEngaged(replacement.desired).identity.key,
                                 &entry);
                    if (replacement_admission.admitted)
                        return next;
                    if (!replacement_admission.evicts_protected && !own_admission.admitted &&
                        fallback == tier.order.size())
                        fallback = next;
                    if (++preflights == kReplacementPreflightLimit)
                        break;
                }
                return fallback;
            };
            // Selected victims have already been released. Pull at most one
            // replacement when its completion can relieve upload peak pressure.
            if (!own_admission.admitted) {
                const auto next = find_replacement();
                if (next != tier.order.size()) {
                    // The pull preserves this entry. Reserve attempts for both uploads.
                    if (limits.uploads - result.upload_attempts < 2)
                        return;
                    auto& replacement = tier.entries[tier.order[next]];
                    // Worker reservations may change pool use after preflight.
                    // Recheck headroom without expanding the round's victim set.
                    upload(n, replacement);
                }
            }
            upload(n, entry);
        };
    for (std::size_t n = tiers_.size(); n > 0; --n) {
        auto& tier = RequireEngaged(tiers_[n - 1]);
        for (std::size_t position = 0; position < tier.order.size(); ++position) {
            if (result.upload_attempts == limits.uploads)
                break;
            schedule_upload(n, tier, tier.entries[tier.order[position]], position);
        }
    }
    // One global dispatch budget; explicit single-key Pump avoids fallback.
    for (std::size_t n = tiers_.size(); n > 0; --n) {
        auto& tier = RequireEngaged(tiers_[n - 1]);
        // Retained results share the queue allowance until upload or discard.
        // Headroom eviction can only reduce this frame's conservative count.
        std::size_t held = 0;
        for (const auto& entry : tier.entries)
            held += entry.completion.has_value();
        for (const auto i : tier.order) {
            auto& entry = tier.entries[i];
            if (entry.eligibility != FarVolumeEligibility::Wanted &&
                entry.eligibility != FarVolumeEligibility::Pending)
                continue;
            if (result.build_attempts == limits.builds)
                break;
            if (tier.queue.ResultCapacity(held) == 0)
                break;
            const bool build_admitted =
                entry.eligibility == FarVolumeEligibility::Pending ||
                (producer &&
                 Headroom(n, entry.desired->build_headroom_bytes, entry.desired->identity.key)
                     .admitted);
            // Only failed planning may latch a headroom refusal. Motion can
            // expose unplanned work, and producers/workers can consume more than
            // projected; defer both without expanding the geometric victim set.
            if (!build_admitted && producer && entry.admission_build_plan != AdmissionPlan::Refused)
                continue;
            ++result.build_attempts;
            ++result.tiers[n - 1].build_attempts;
            if (entry.eligibility == FarVolumeEligibility::Pending) {
                const std::array key{RequireEngaged(entry.desired).identity.key};
                const auto dispatched = tier.queue.Pump(1, key, held);
                result.dispatched += dispatched;
                result.tiers[n - 1].dispatched += dispatched;
                if (dispatched != 0)
                    entry.eligibility = FarVolumeEligibility::Building;
                continue;
            }
            if (!build_admitted) {
                Reject(entry, result);
                continue;
            }
            std::optional<World::FarVolumeAuthority> authority;
            try {
                authority = producer(*entry.desired, *memory_.Pool(n));
            } catch (...) {
                Reject(entry, result);
                continue;
            }
            if (!authority) {
                Reject(entry, result);
                continue;
            }
            FarVolumeSubmitStatus submitted;
            try {
                submitted = tier.queue.Submit({entry.desired->identity,
                                               entry.desired->intent,
                                               *authority,
                                               entry.desired->water,
                                               entry.desired->water_bound});
            } catch (...) {
                Reject(entry, result);
                continue;
            }
            if (submitted != FarVolumeSubmitStatus::Queued &&
                submitted != FarVolumeSubmitStatus::Coalesced &&
                submitted != FarVolumeSubmitStatus::Duplicate) {
                // Full includes forgotten running descriptors: terminal refusal,
                // not repeated producer allocations while drain catches up.
                Reject(entry, result);
                continue;
            }
            const std::array key{entry.desired->identity.key};
            const auto dispatched = tier.queue.Pump(1, key, held);
            result.dispatched += dispatched;
            result.tiers[n - 1].dispatched += dispatched;
            entry.eligibility =
                dispatched == 0 ? FarVolumeEligibility::Pending : FarVolumeEligibility::Building;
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
