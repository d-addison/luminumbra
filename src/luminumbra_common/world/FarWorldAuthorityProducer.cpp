#include "FarWorldAuthorityProducer.h"
#include "Chunk.h"
#include "FarVolumeRuntime.h"
#include "core/IoExecutor.h"
#include "persistence/SaveTransaction.h"
#include "systems/FarDensityJobs.h"
#include "systems/FarDensityRow.h"
#include "systems/SHIELD_WorldSystem.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>

namespace Luminumbra::World {
using Save = Persistence::WorldSaveService;
using Producer = FarWorldAuthorityProducer;
struct FarWorldAuthorityState {
    struct Members {
        std::shared_ptr<Chunk> live, parked;
    };
    struct Change {
        IVec3 coords{};
        FarWorldAuthorityChange kind{};
    };
    explicit FarWorldAuthorityState(const Producer::Limits& source_limits)
        : limits(source_limits)
        , index(FarVolumePoolAllocator<IndexEntry>(source_limits.memory))
        , pristine(index.get_allocator())
        , spare_nodes(FarVolumePoolAllocator<decltype(index)::node_type>(source_limits.memory)) {
        // Attachment replaces the world's old change sink. Admit every index
        // node before that boundary so membership cannot allocate afterwards.
        if (limits.index_records <= Producer::kMaxIndexRecords) {
            // Reserve only this source's finite capacity, including node handles.
            spare_nodes.reserve(limits.index_records);
            spare_nodes.resize(limits.index_records);
            for (std::size_t i = 0; i < limits.index_records; ++i) {
                const auto entry = index.emplace(std::tuple{0, 0, 0}, Members{}).first;
                spare_nodes[spare_count++] = index.extract(entry);
            }
        }
    }
    Producer::Limits limits;
    mutable std::mutex mutex;
    // At most limits.index_records nodes, capped at the streaming residency envelope.
    // Window traversal seeks participating columns and skips gaps without allocation.
    using IndexEntry = std::pair<const std::tuple<int, int, int>, Members>;
    std::map<std::tuple<int, int, int>, Members, std::less<>, FarVolumePoolAllocator<IndexEntry>>
        index;
    // Pristine members share the same node reservation but need no visit
    // during a publication. Chunk notifies before claiming either authority.
    // Promote conservatively even outside the wanted set, then use the
    // ordinary eligibility and ownership checks at the publication boundary.
    decltype(index) pristine;
    void Promote(const decltype(index)::key_type& key) {
        if (auto node = pristine.extract(key))
            index.insert(std::move(node));
    }
    // At most index_records nodes, including unused capacity. Extraction and
    // reinsertion preserve their allocator and require no further allocation.
    std::vector<decltype(index)::node_type, FarVolumePoolAllocator<decltype(index)::node_type>>
        spare_nodes;
    std::size_t spare_count = 0;
    std::array<Save::AuthorityWindow, Producer::kSlots> wanted{};
    std::array<Change, Producer::kSlots> pending{};
    std::size_t wanted_count = 0, pending_count = 0;
    bool overflow = false, all_dirty = false, index_failed = false;
    Producer::Counters counters;
    const std::thread::id owner = std::this_thread::get_id();
    std::weak_ptr<const Producer::SourceCapture> water_reference;
    Producer::CaptureReason pending_reason() const {
        using Reason = Producer::CaptureReason;
        if (overflow)
            return Reason::Overflow;
        if (all_dirty)
            return Reason::AllDirty;
        if (!pending_count)
            return Reason::None;
        switch (pending.front().kind) {
            case FarWorldAuthorityChange::Terrain:
                return Reason::Terrain;
            case FarWorldAuthorityChange::Water:
                return Reason::Water;
            case FarWorldAuthorityChange::Membership:
                return Reason::Membership;
        }
        return Reason::AllDirty;
    }
};
namespace {
FarVolumeMemoryLease AdmitProducerControl(const Producer::Limits& limits) {
    if (!limits.memory) {
        throw FarVolumeMemoryRefused();
    }
    FarVolumeMemoryLease control(*limits.memory);
    if (!control.TryCharge(sizeof(Producer))) {
        throw FarVolumeMemoryRefused();
    }
    return control;
}
bool ValidLimits(const Producer::Limits& limits) {
    return limits.index_records > 0 && limits.index_records <= Producer::kMaxIndexRecords &&
           limits.copy_bytes > 0 && limits.query_columns > 0 && limits.memory;
}
bool ValidWindow(const Save::AuthorityWindow& window, std::uint64_t columns) {
    if (window.min_chunk_x < Chunk::kPackedMinXz || window.max_chunk_x > Chunk::kPackedMaxXz ||
        window.min_chunk_z < Chunk::kPackedMinXz || window.max_chunk_z > Chunk::kPackedMaxXz ||
        window.min_chunk_x > window.max_chunk_x || window.min_chunk_z > window.max_chunk_z) {
        return false;
    }
    const auto width = static_cast<std::uint64_t>(static_cast<std::int64_t>(window.max_chunk_x) -
                                                  window.min_chunk_x + 1);
    const auto depth = static_cast<std::uint64_t>(static_cast<std::int64_t>(window.max_chunk_z) -
                                                  window.min_chunk_z + 1);
    return width <= columns / depth;
}
bool Contains(const Save::AuthorityWindow& window, const IVec3& coords) {
    return coords.x >= window.min_chunk_x && coords.x <= window.max_chunk_x &&
           coords.z >= window.min_chunk_z && coords.z <= window.max_chunk_z;
}
// Lexicographically first requested column at or after the supplied column.
// At most kSlots windows; ValidWindow bounds coordinates before this is called.
std::optional<std::pair<int, int>>
NextRequestedColumn(std::span<const Save::AuthorityWindow> windows,
                    int x,
                    int z,
                    const Save::AuthorityWindow*& hit) {
    if (hit && Contains(*hit, {x, 0, z}))
        return std::pair{x, z};
    std::optional<std::pair<int, int>> next;
    for (const auto& window : windows) {
        std::pair<int, int> candidate;
        if (x < window.min_chunk_x) {
            candidate = {window.min_chunk_x, window.min_chunk_z};
        } else if (x <= window.max_chunk_x && z <= window.max_chunk_z) {
            candidate = {x, std::max(z, window.min_chunk_z)};
        } else if (x < window.max_chunk_x) {
            candidate = {x + 1, window.min_chunk_z};
        } else {
            continue;
        }
        if (candidate == std::pair{x, z}) {
            hit = &window;
            return candidate;
        }
        if (!next || candidate < *next) {
            next = candidate;
        }
    }
    return next;
}
void NotifyLocked(FarWorldAuthorityState& state,
                  const IVec3& coords,
                  FarWorldAuthorityChange change) {
    if (state.overflow) {
        return;
    }
    bool wanted = false;
    for (std::size_t slot = 0; slot < state.wanted_count; ++slot) {
        wanted = wanted || Contains(state.wanted[slot], coords);
    }
    if (!wanted) {
        return;
    }
    if (state.pending_count == Producer::kSlots) {
        state.overflow = true;
        ++state.counters.dirty_overflows;
        return;
    }
    state.pending[state.pending_count++] = {.coords = coords, .kind = change};
}
bool Eligible(const std::shared_ptr<Chunk>& chunk) {
    if (!chunk || !chunk->has_simulation_authority()) {
        return false;
    }
    const auto state = chunk->get_state();
    return state == ChunkState::Idle || state == ChunkState::Ready || state == ChunkState::Meshing;
}
// Compare only synchronous owner publications of an already captured live
// grid. Workers just enqueue. The reference is the frozen integer image,
// never the previous tick, so slow drift eventually triggers a refresh.
bool MinorWaterPublication(const FarWorldAuthorityState& state, const IVec3& coords) {
    if (std::this_thread::get_id() != state.owner)
        return false;
    const auto source = state.water_reference.lock();
    if (!source)
        return false;
    const auto key = std::tuple{coords.x, coords.z, coords.y};
    const auto entry = state.index.find(key);
    if (entry == state.index.end() || entry->second.parked)
        return false;
    const auto& live = entry->second.live;
    if (!Eligible(live) || !live->has_water_authority())
        return false;
    // copy_published emits images in index order.
    const auto& images = source->published;
    const auto image = std::lower_bound(
        images.begin(), images.end(), key, [](const Producer::Image& item, const auto& value) {
            return std::tie(item.coords.x, item.coords.z, item.coords.y) < value;
        });
    if (image == images.end() || image->coords != coords || image->parked ||
        !image->water_authority ||
        image->water_resolution != live->current_water_resolution.load() ||
        image->depth.size() != live->water_depth_mm.size() ||
        image->bed.size() != live->water_bed_mm.size())
        return false;
    constexpr std::int64_t refresh_mm = 10;
    for (std::size_t i = 0; i < image->depth.size(); ++i) {
        const auto before = image->depth[i], after = live->water_depth_mm[i];
        if (after < 0 || (before > 0) != (after > 0) || image->bed[i] != live->water_bed_mm[i] ||
            std::abs(std::int64_t{after} - before) >= refresh_mm)
            return false;
    }
    return true;
}
bool Charge(std::uint64_t count, std::uint64_t size, std::uint64_t limit, std::uint64_t& bytes) {
    if (count > (limit - bytes) / size) {
        return false;
    }
    bytes += count * size;
    return true;
}
Producer::Error
Validate(const Chunk& chunk, bool terrain, bool water, std::uint64_t limit, std::uint64_t& bytes) {
    constexpr std::size_t samples =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    if (terrain) {
        if (chunk.sdf_data.size() != samples ||
            (!chunk.material_data.empty() && chunk.material_data.size() != samples) ||
            !std::all_of(chunk.sdf_data.begin(), chunk.sdf_data.end(), [](float value) {
                return std::isfinite(value);
            })) {
            return Producer::Error::AuthorityUnavailable;
        }
        if (!Charge(chunk.sdf_data.size(), sizeof(float), limit, bytes) ||
            !Charge(chunk.material_data.size(), sizeof(std::uint8_t), limit, bytes)) {
            return Producer::Error::CopyLimit;
        }
    }
    if (water) {
        const int resolution = chunk.current_water_resolution.load();
        if (resolution != 4 && resolution != 8 && resolution != 16 && resolution != 32) {
            return Producer::Error::WaterUnavailable;
        }
        // Resolution validation bounds multiplication and all water traversal to 1,024 cells.
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        if (chunk.water_bed_mm.size() != cells || chunk.water_depth_mm.size() != cells ||
            std::any_of(chunk.water_depth_mm.begin(),
                        chunk.water_depth_mm.end(),
                        [](std::int32_t depth) { return depth < 0; })) {
            return Producer::Error::WaterUnavailable;
        }
        if (!Charge(cells, 2u * sizeof(std::int32_t), limit, bytes)) {
            return Producer::Error::CopyLimit;
        }
    }
    return Producer::Error::None;
}

std::int64_t Floor(std::int64_t value, int edge) {
    const auto quotient = value / edge;
    return quotient - (value % edge < 0 ? 1 : 0);
}
struct FrozenRecord {
    IVec3 coords{};
    unsigned layer = 0;
    bool terrain = false;
    int resolution = 0;
    std::span<const float> sdf;
    std::span<const std::uint8_t> material;
    std::span<const std::int32_t> bed, depth;
};
auto RecordKey(const FrozenRecord& record) {
    return std::tuple(record.layer, record.coords.x, record.coords.z, record.coords.y);
}
FarVolumeSample Node(const FrozenRecord& record, const FarVolumePosition& p) {
    const auto index = static_cast<std::size_t>(
        p.x - std::int64_t(record.coords.x) * CHUNK_SIZE_X +
        (CHUNK_SIZE_X + 1) *
            (p.y - std::int64_t(record.coords.y) * CHUNK_SIZE_Y +
             (CHUNK_SIZE_Y + 1) * (p.z - std::int64_t(record.coords.z) * CHUNK_SIZE_Z)));
    const auto density = record.sdf[index];
    return {density == 0 ? 0.0f : density,
            record.material.empty() ? std::uint8_t{0} : record.material[index]};
}
FarFrozenOverride<FarVolumeSample> TerrainAt(std::span<const FrozenRecord> records,
                                             unsigned layer,
                                             const FarVolumePosition& position) {
    FarFrozenOverride<FarVolumeSample> result;
    const auto cx = Floor(position.x, CHUNK_SIZE_X), cy = Floor(position.y, CHUNK_SIZE_Y),
               cz = Floor(position.z, CHUNK_SIZE_Z);
    // Closed lod-0 lattices: at most eight contributors, including negative boundaries.
    for (auto z = cz - (position.z % CHUNK_SIZE_Z == 0 ? 1 : 0); z <= cz; ++z) {
        for (auto y = cy - (position.y % CHUNK_SIZE_Y == 0 ? 1 : 0); y <= cy; ++y) {
            for (auto x = cx - (position.x % CHUNK_SIZE_X == 0 ? 1 : 0); x <= cx; ++x) {
                const auto key = std::tuple(layer, x, z, y);
                const auto found = std::lower_bound(
                    records.begin(), records.end(), key, [](const auto& record, const auto& value) {
                        return RecordKey(record) < value;
                    });
                if (found == records.end() || RecordKey(*found) != key || !found->terrain) {
                    continue;
                }
                // Every requested position is an integer lod-0 node. This is the
                // existing edited interpolation's exact-node and material-tie result.
                const auto sample = Node(*found, position);
                if (result.presence == FarFrozenPresence::Present && result.sample != sample) {
                    return {FarFrozenPresence::Unavailable, {}};
                }
                result = {FarFrozenPresence::Present, sample};
            }
        }
    }
    return result;
}
FarFrozenOverride<FarFrozenWaterSample> WaterAt(std::span<const FrozenRecord* const> records,
                                                unsigned layer,
                                                std::int64_t x,
                                                std::int64_t z) {
    const auto cx = Floor(x, CHUNK_SIZE_X), cz = Floor(z, CHUNK_SIZE_Z);
    const auto key = std::tuple(layer, cx, cz);
    const auto found = std::lower_bound(
        records.begin(), records.end(), key, [](const auto* record, const auto& value) {
            return std::tuple(record->layer, record->coords.x, record->coords.z) < value;
        });
    if (found == records.end() ||
        std::tuple((*found)->layer, (*found)->coords.x, (*found)->coords.z) != key) {
        return {};
    }
    const auto& record = **found;
    // Water cells own half-open XZ supports. Exact chunk edges select the
    // positive-side owner, independently of lookup order or residency.
    const auto ix = (x - cx * CHUNK_SIZE_X) * record.resolution / CHUNK_SIZE_X;
    const auto iz = (z - cz * CHUNK_SIZE_Z) * record.resolution / CHUNK_SIZE_Z;
    const auto cell = static_cast<std::size_t>(ix + iz * record.resolution);
    const bool wet = record.depth[cell] > 0;
    return {
        FarFrozenPresence::Present,
        {wet, static_cast<float>(std::int64_t(record.bed[cell]) + record.depth[cell]) / 1000.0f}};
}
std::optional<FarFrozenWaterSample> BaseWater(const Systems::SHIELD_WorldSystem& world,
                                              int resolution,
                                              std::int64_t x,
                                              std::int64_t z,
                                              FarFrozenCaptureWork& work,
                                              bool& work_failed) {
    const auto center = [resolution](std::int64_t value, int edge) {
        const auto chunk = Floor(value, edge);
        const auto cell = (value - chunk * edge) * resolution / edge;
        return static_cast<float>(chunk * edge) +
               (static_cast<float>(cell) + 0.5f) *
                   (static_cast<float>(edge) / static_cast<float>(resolution));
    };
    const auto wx = center(x, CHUNK_SIZE_X), wz = center(z, CHUNK_SIZE_Z);
    if (!work.ChargeHeight()) {
        work_failed = true;
        return {};
    }
    const float terrain = world.GetTerrainHeightAt(wx, wz);
    if (!work.ChargeWater()) {
        work_failed = true;
        return {};
    }
    const float rest = world.WaterLevelAt(wx, wz);
    if (!work.CheckDeadline()) {
        work_failed = true;
        return {};
    }
    if (!std::isfinite(terrain) || !std::isfinite(rest)) {
        return {};
    }
    const auto quantize = [](double value) {
        return static_cast<std::int32_t>(
            std::clamp(value,
                       static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                       static_cast<double>(std::numeric_limits<std::int32_t>::max())));
    };
    const auto bed = quantize(std::round(terrain * 1000.0f));
    const auto depth =
        std::max(0, quantize(std::round(static_cast<double>(rest - terrain) * 1000)));
    return FarFrozenWaterSample{depth > 0, static_cast<float>(std::int64_t(bed) + depth) / 1000.0f};
}
} // namespace

FarWorldAuthorityChanges::FarWorldAuthorityChanges(std::shared_ptr<FarWorldAuthorityState> state)
    : state_(std::move(state)) {}
void FarWorldAuthorityChanges::notify(const IVec3& coords, FarWorldAuthorityChange change) {
    const std::lock_guard lock(state_->mutex);
    if (change == FarWorldAuthorityChange::Water && MinorWaterPublication(*state_, coords))
        return;
    state_->Promote({coords.x, coords.z, coords.y});
    NotifyLocked(*state_, coords, change);
}
std::size_t FarWorldAuthorityChanges::record_limit() const {
    return state_->limits.index_records;
}
void FarWorldAuthorityChanges::membership(const std::shared_ptr<Chunk>& chunk,
                                          bool parked,
                                          bool present) {
    if (!chunk) {
        return;
    }
    const std::lock_guard lock(state_->mutex);
    const auto& coords = chunk->get_coords();
    const auto key = std::tuple(coords.x, coords.z, coords.y);
    const bool owns = present && chunk->has_simulation_authority();
    if (owns)
        state_->Promote(key);
    auto& index = owns || state_->index.contains(key) ? state_->index : state_->pristine;
    auto member = index.find(key);
    // Keep every resident bound for future edits; pristine residents stay in
    // the pristine index until they gain authority. Pure generation
    // neither supplies nor masks an owner in copy_published(). A replacement
    // can still remove authority, even when the incoming chunk is pristine.
    bool authority_changed = chunk->has_simulation_authority();
    if (present) {
        chunk->bind_far_world_authority_changes(weak_from_this());
        if (member == index.end()) {
            if (!ValidLimits(state_->limits) || !state_->spare_count) {
                state_->index_failed = true;
                state_->all_dirty = true;
                return;
            }
            auto node = std::move(state_->spare_nodes[--state_->spare_count]);
            node.key() = key;
            member = index.insert(std::move(node)).position;
        }
        auto& destination = parked ? member->second.parked : member->second.live;
        if (destination == chunk) {
            return;
        }
        if (destination && destination->has_simulation_authority())
            authority_changed = true;
        const auto& other = parked ? member->second.live : member->second.parked;
        if (destination && destination != other) {
            destination->bind_far_world_authority_changes({});
        }
        destination = chunk;
    } else {
        if (member == index.end()) {
            return;
        }
        auto& destination = parked ? member->second.parked : member->second.live;
        if (destination != chunk) {
            return;
        }
        destination.reset();
        if (member->second.live != chunk && member->second.parked != chunk) {
            chunk->bind_far_world_authority_changes({});
        }
        if (!member->second.live && !member->second.parked) {
            state_->spare_nodes[state_->spare_count++] = index.extract(member);
        }
    }
    if (authority_changed)
        NotifyLocked(*state_, coords, FarWorldAuthorityChange::Membership);
}
void FarWorldAuthorityChanges::clear() {
    const std::lock_guard lock(state_->mutex);
    for (auto* index : {&state_->index, &state_->pristine}) {
        while (!index->empty()) {
            auto node = index->extract(index->begin());
            auto& members = node.mapped();
            if (members.live)
                members.live->bind_far_world_authority_changes({});
            if (members.parked)
                members.parked->bind_far_world_authority_changes({});
            members = {};
            state_->spare_nodes[state_->spare_count++] = std::move(node);
        }
    }
    state_->index_failed = false;
    state_->pending_count = 0;
    state_->overflow = false;
    state_->all_dirty = true;
}
struct FarWorldAuthorityProducer::Impl {
    explicit Impl(const Limits& limits)
        : state(std::allocate_shared<FarWorldAuthorityState>(
              FarVolumePoolAllocator<FarWorldAuthorityState>(limits.memory), limits))
        , changes(std::allocate_shared<FarWorldAuthorityChanges>(
              FarVolumePoolAllocator<FarWorldAuthorityChanges>(limits.memory), state))
        , reader(limits.memory) {}
    std::shared_ptr<FarWorldAuthorityState> state;
    std::shared_ptr<FarWorldAuthorityChanges> changes;
    Save::AuthorityWindowReader reader;
    // The worker only borrows the fenced reader. Its pool-owned staging
    // never aliases live data, the producer's clocks or assembly cursors.
    struct ReadBatch {
        enum class State {
            Queued,
            Running,
            Stopping,
            Discarding,
            Done,
            Cancelled
        };
        std::atomic<State> state{State::Queued};
        const Save::AuthorityWindowReader* reader = nullptr;
        std::array<Save::AuthorityWindow, kReadBatchWindows> windows{};
        std::array<Save::AuthorityWindowResult, kReadBatchWindows> results{};
        Save::AuthorityReadLimits limits{};
        std::uint64_t serial = 0;
        std::size_t count = 0, completed = 0, consumed = 0;

        void ReadWindows() {
            while (completed < count) {
                auto& result = results[completed];
                result = reader->read(windows[completed], limits);
                ++completed;
                if (state.load() != State::Running ||
                    result.membership == Save::AuthorityMembership::Unavailable)
                    break;
                // The admitted reader caps both receipts, including envelope
                // verification. Never give a second window the same allowance.
                limits.compressed_total_bytes -= result.compressed_bytes;
                limits.decoded_total_bytes -= result.decoded_bytes;
                if (!limits.compressed_total_bytes || !limits.decoded_total_bytes)
                    break;
            }
        }

        static void Run(void* data) noexcept {
            auto& batch = *static_cast<ReadBatch*>(data);
            if (batch.state.load() != State::Queued)
                return;
            try {
                // A save may already own publication when fencing. Stay
                // cancellable until ownership, then hold it for the batch.
                const Persistence::detail::SnapshotReadOwnership ownership;
                auto expected = State::Queued;
                if (!batch.state.compare_exchange_strong(expected, State::Running))
                    return;
                batch.ReadWindows();
            } catch (...) {
                // The failing slot is unavailable. Publish the successful
                // prefix first so a refusal has the same ordered receipts.
                if (batch.completed < batch.count) {
                    batch.results[batch.completed].membership =
                        Save::AuthorityMembership::Unavailable;
                    ++batch.completed;
                }
            }
            auto running = State::Running;
            if (!batch.state.compare_exchange_strong(running, State::Done)) {
                // A cancelled capture may never pump again. Drop all staged
                // payloads here, before signalling the reader fence. A pause
                // instead keeps the prefix so it can resume without rereading.
                if (running == State::Discarding)
                    batch.results = {};
                batch.state.store(State::Done, std::memory_order_release);
            }
            batch.state.notify_all();
        }

        bool Ready(bool wait) const {
            auto current = state.load(std::memory_order_acquire);
            while (wait && current != State::Done && current != State::Cancelled) {
                state.wait(current);
                current = state.load(std::memory_order_acquire);
            }
            return current == State::Done;
        }
    };
    std::shared_ptr<ReadBatch> read_batch;
    // A pause retains a completed prefix. Cancellation retires its serial,
    // and a running read keeps the reader fenced until it leaves the worker.
    void FenceRead(bool wait) {
        if (!read_batch)
            return;
        using State = ReadBatch::State;
        auto expected = State::Queued;
        if (read_batch->state.compare_exchange_strong(expected, State::Cancelled)) {
            read_batch.reset();
            return;
        }
        expected = State::Running;
        read_batch->state.compare_exchange_strong(expected,
                                                  active ? State::Stopping : State::Discarding);
        if (read_batch->Ready(wait) && !active)
            read_batch.reset();
    }
    CaptureLimits capture_limits{};
    std::array<Save::AuthorityWindow, kSlots> capture_windows{};
    std::size_t capture_count = 0;
    CaptureProgress progress{};
    struct Assembly {
        using MemberEntry = std::pair<const std::pair<int, int>, Save::AuthorityMemberEvidence>;
        using ChunkEntry = std::pair<const std::uint64_t, std::shared_ptr<const Chunk>>;
        explicit Assembly(const std::shared_ptr<FarVolumeMemoryPool>& pool)
            : members(FarVolumePoolAllocator<MemberEntry>(pool))
            , chunks(FarVolumePoolAllocator<ChunkEntry>(pool)) {}
        // Each read is bounded by read.members/read.records. Across at most
        // kSlots reads these maps retain unique entries only, in the same pool.
        std::map<std::pair<int, int>,
                 Save::AuthorityMemberEvidence,
                 std::less<>,
                 FarVolumePoolAllocator<MemberEntry>>
            members;
        std::map<std::uint64_t,
                 std::shared_ptr<const Chunk>,
                 std::less<>,
                 FarVolumePoolAllocator<ChunkEntry>>
            chunks;
        Save::AuthorityWindowResult read;
        std::size_t tile = 0, cursor = 0;
        enum class Phase {
            Read,
            Members,
            Chunks,
            Prepare,
            PublishMembers,
            PublishChunks,
            Done
        };
        Phase phase = Phase::Read;
    };
    std::shared_ptr<Assembly> assembly;
    // At most one active and one serving capture. Volatile arrays in each are
    // bounded by copy_bytes; committed arrays and parser scratch by read limits.
    // The successor retains only the fixed wanted descriptors, never source data.
    std::shared_ptr<SourceCapture> active, serving;
    std::shared_ptr<FrozenComposition> frozen;
    std::weak_ptr<CoverageColumns> columns;
    // Tiles being sampled ahead of their captures. The workers' queue lets go of
    // a tile as soon as nothing here or in the active capture holds it.
    struct Prepared {
        FarVolumeRequest request;
        std::shared_ptr<const void> columns;
        std::shared_ptr<Systems::FarDensityBlock> block;
    };
    std::vector<Prepared> prepared;
    std::uint64_t serial = 0;
    std::uint32_t age = 0;
    bool TryRead(IoExecutor* io,
                 PumpMode mode,
                 std::uint64_t budget,
                 Save::AuthorityReadLimits limits,
                 Save::AuthorityWindowResult& output);
    Error Assemble(IoExecutor* io, PumpMode mode, std::uint64_t budget, bool& waiting);
    Error error = Error::None;
    // Diagnostic storage is included in the admitted Impl allocation.
    std::array<char, 256> read_error{};
    std::size_t read_error_size = 0;
    void set_read_error(std::string_view value) {
        read_error_size = std::min(value.size(), read_error.size() - 1);
        std::copy_n(value.begin(), read_error_size, read_error.begin());
    }
    bool retired = false;
    CaptureReason queued = CaptureReason::None;
    bool configured = false, source_ready = false, paused = false, requested = false;
};
FarWorldAuthorityProducer::FarWorldAuthorityProducer(const Limits& limits)
    : FarWorldAuthorityProducer(limits, AdmitProducerControl(limits)) {}
FarWorldAuthorityProducer::FarWorldAuthorityProducer(const Limits& limits,
                                                     FarVolumeMemoryLease&& control)
    : memory_(limits.memory)
    , control_(std::move(control)) {
    if (!memory_ || control_.pool() != memory_.get() || control_.bytes() != sizeof(Producer)) {
        throw FarVolumeMemoryRefused();
    }
    impl_ = std::allocate_shared<Impl>(FarVolumePoolAllocator<Impl>(memory_), limits);
}
FarWorldAuthorityProducer::~FarWorldAuthorityProducer() {
    retire();
}
std::shared_ptr<FarWorldAuthorityChanges> FarWorldAuthorityProducer::changes() const {
    return impl_->changes;
}
bool FarWorldAuthorityProducer::set_wanted(std::span<const Save::AuthorityWindow> wanted) {
    auto& state = *impl_->state;
    if (impl_->retired || !ValidLimits(state.limits) || wanted.size() > kSlots ||
        !std::all_of(wanted.begin(), wanted.end(), [&](const auto& window) {
            return ValidWindow(window, state.limits.query_columns);
        })) {
        return false;
    }
    const std::lock_guard lock(state.mutex);
    std::copy(wanted.begin(), wanted.end(), state.wanted.begin());
    state.wanted_count = wanted.size();
    state.pending_count = 0;
    state.overflow = false;
    state.all_dirty = true;
    return true;
}
FarWorldAuthorityProducer::DirtyTiles FarWorldAuthorityProducer::tick() {
    if (impl_->retired)
        return {};
    auto& state = *impl_->state;
    const std::lock_guard lock(state.mutex);
    DirtyTiles dirty;
    dirty.reason = state.pending_reason();
    dirty.overflow = state.overflow;
    if (state.overflow || state.all_dirty) {
        for (std::size_t slot = 0; slot < state.wanted_count; ++slot) {
            dirty.tiles.set(slot);
        }
    }
    for (std::size_t item = 0; item < state.pending_count; ++item) {
        const auto& change = state.pending[item];
        ++dirty.visited;
        dirty.terrain += change.kind == FarWorldAuthorityChange::Terrain ? 1u : 0u;
        dirty.water += change.kind == FarWorldAuthorityChange::Water ? 1u : 0u;
        for (std::size_t slot = 0; slot < state.wanted_count; ++slot) {
            if (Contains(state.wanted[slot], change.coords)) {
                dirty.tiles.set(slot);
            }
        }
    }
    state.counters.tick_items += dirty.visited;
    state.pending_count = 0;
    state.overflow = false;
    state.all_dirty = false;
    return dirty;
}
FarWorldAuthorityProducer::Counters FarWorldAuthorityProducer::counters() const {
    const std::lock_guard lock(impl_->state->mutex);
    return impl_->state->counters;
}
FarWorldAuthorityProducer::Error
FarWorldAuthorityProducer::copy_published(const Save::AuthorityWindow& window, Images& output) {
    return copy_published(std::span<const Save::AuthorityWindow>(&window, 1), output);
}
FarWorldAuthorityProducer::Error
FarWorldAuthorityProducer::copy_published(std::span<const Save::AuthorityWindow> windows,
                                          Images& output) {
    if (impl_->retired)
        return Error::AuthorityUnavailable;
    auto& state = *impl_->state;
    const std::lock_guard lock(state.mutex);
    if (!ValidLimits(state.limits)) {
        return Error::InvalidLimits;
    }
    if (windows.empty() || windows.size() > kSlots ||
        !std::all_of(windows.begin(), windows.end(), [&](const auto& window) {
            return ValidWindow(window, state.limits.query_columns);
        })) {
        return Error::InvalidWindow;
    }
    if (state.index_failed) {
        return Error::IndexCapacity;
    }
    struct Selected {
        std::shared_ptr<Chunk> chunk;
        bool parked = false, terrain = false, water = false;
    };
    FarVolumeMemoryLease scratch(*state.limits.memory);
    if (!scratch.TryCharge(sizeof(std::array<Selected, 2u * kSlots>))) {
        return Error::AllocationFailure;
    }
    // Each indexed coordinate can contribute distinct terrain and water owners.
    std::array<Selected, 2u * kSlots> selected{};
    std::size_t count = 0;
    std::uint64_t bytes = 0;
    // Seek the window union in index order, visiting participating records plus
    // at most one skip landing per requested X coordinate per window.
    std::optional<std::pair<int, int>> previous_column;
    bool water_seen = false;
    const Save::AuthorityWindow* hit = nullptr;
    const auto first = NextRequestedColumn(windows, Chunk::kPackedMinXz, Chunk::kPackedMinXz, hit);
    if (!first) {
        return Error::InvalidWindow;
    }
    auto it = state.index.lower_bound(
        std::tuple{first->first, first->second, std::numeric_limits<int>::min()});
    while (it != state.index.end()) {
        const auto& [key, members] = *it;
        const auto [x, z, y] = key;
        ++state.counters.index_visited;
        const auto column = std::pair{x, z};
        const auto next = NextRequestedColumn(windows, x, z, hit);
        if (!next) {
            break;
        }
        if (*next != column) {
            it = state.index.lower_bound(
                std::tuple{next->first, next->second, std::numeric_limits<int>::min()});
            continue;
        }
        if (!previous_column || *previous_column != column) {
            water_seen = false;
            previous_column = column;
        }
        ++state.counters.query_items;
        const auto& sources = members;
        const bool live = Eligible(sources.live), parked = Eligible(sources.parked);
        const auto terrain = live && sources.live->has_terrain_authority()       ? sources.live
                             : parked && sources.parked->has_terrain_authority() ? sources.parked
                                                                                 : nullptr;
        const auto water = live && sources.live->has_water_authority()       ? sources.live
                           : parked && sources.parked->has_water_authority() ? sources.parked
                                                                             : nullptr;
        if (water && std::exchange(water_seen, true)) {
            return Error::WaterUnavailable;
        }
        for (const auto& chunk : {terrain, water == terrain ? nullptr : water}) {
            if (!chunk) {
                continue;
            }
            if (count == selected.size()) {
                return Error::IndexCapacity;
            }
            const bool owns_terrain = chunk == terrain, owns_water = chunk == water;
            if (!Charge(1, sizeof(Image), state.limits.copy_bytes, bytes)) {
                return Error::CopyLimit;
            }
            const auto error =
                Validate(*chunk, owns_terrain, owns_water, state.limits.copy_bytes, bytes);
            if (error != Error::None) {
                return error;
            }
            selected[count++] = {.chunk = chunk,
                                 .parked = chunk == sources.parked && chunk != sources.live,
                                 .terrain = owns_terrain,
                                 .water = owns_water};
        }
        ++it;
    }
    try {
        Images images{FarVolumePoolAllocator<Image>(state.limits.memory)};
        images.reserve(count);
        for (std::size_t item = 0; item < count; ++item) {
            const auto& source = selected[item];
            const auto& chunk = *source.chunk;
            Image image{
                .coords = chunk.get_coords(),
                .parked = source.parked,
                .terrain_authority = source.terrain,
                .water_authority = source.water,
                .water_resolution = 0,
                .sdf = decltype(Image::sdf)(FarVolumePoolAllocator<float>(state.limits.memory)),
                .material = decltype(Image::material)(
                    FarVolumePoolAllocator<std::uint8_t>(state.limits.memory)),
                .bed =
                    decltype(Image::bed)(FarVolumePoolAllocator<std::int32_t>(state.limits.memory)),
                .depth = decltype(Image::depth)(
                    FarVolumePoolAllocator<std::int32_t>(state.limits.memory))};
            if (image.terrain_authority) {
                image.sdf.assign(chunk.sdf_data.begin(), chunk.sdf_data.end());
                image.material.assign(chunk.material_data.begin(), chunk.material_data.end());
            }
            if (image.water_authority) {
                image.water_resolution = chunk.current_water_resolution.load();
                image.bed.assign(chunk.water_bed_mm.begin(), chunk.water_bed_mm.end());
                image.depth.assign(chunk.water_depth_mm.begin(), chunk.water_depth_mm.end());
            }
            images.push_back(std::move(image));
        }
        state.counters.copied_records += count;
        state.counters.copied_bytes += bytes;
        output.swap(images);
        return Error::None;
    } catch (const std::bad_alloc&) {
        return Error::AllocationFailure;
    }
}
bool FarWorldAuthorityProducer::admit_saved_source(const std::filesystem::path& root,
                                                   const Save::AuthorityReadLimits& limits,
                                                   std::string& error) {
    if (impl_->retired || impl_->paused) {
        error = impl_->retired ? "Source binding is retired." : "Source reads are paused.";
        return false;
    }
    impl_->FenceRead(true);
    if (!impl_->reader.admit(root, limits, error)) {
        impl_->error = Error::CommittedReadRefused;
        impl_->set_read_error(error);
        return false;
    }
    const bool partial = impl_->active && (impl_->progress.reads != 0 || impl_->read_batch);
    impl_->source_ready = true;
    if (impl_->requested) {
        cancel_capture();
        impl_->queued = partial ? CaptureReason::None : CaptureReason::SavedSource;
    }
    if (partial) {
        impl_->error = Error::CommittedReadRefused;
        impl_->set_read_error("source changed");
    }
    return true;
}
Save::AuthorityWindowResult
FarWorldAuthorityProducer::read_committed(const Save::AuthorityWindow& window,
                                          const Save::AuthorityReadLimits& limits) const {
    if (impl_->paused || !impl_->source_ready) {
        Save::AuthorityWindowResult refused;
        // Fits inline storage on supported standard libraries, including after
        // the source memory domain has refused all further allocations.
        refused.error = impl_->paused ? "source paused" : "no source";
        return refused;
    }
    return impl_->reader.read(window, limits);
}
FarWorldAuthorityProducer::Limits FarWorldAuthorityProducer::source_limits() const {
    return impl_->state->limits;
}

bool FarWorldAuthorityProducer::configure_capture(const CaptureLimits& limits) {
    const auto& read = limits.read;
    if (impl_->retired || !ValidLimits(impl_->state->limits) || limits.deadline_frames == 0 ||
        !limits.clock.now || limits.clock.max_ticks == 0 || read.members == 0 ||
        read.records == 0 || read.headers == 0 || read.probes == 0 ||
        read.compressed_member_bytes == 0 || read.compressed_total_bytes == 0 ||
        read.decoded_member_bytes == 0 || read.decoded_total_bytes == 0 ||
        read.control_bytes == 0 || read.compressed_member_bytes > read.compressed_total_bytes ||
        read.decoded_member_bytes > read.decoded_total_bytes || impl_->active) {
        return false;
    }
    impl_->capture_limits = limits;
    impl_->configured = true;
    return true;
}

bool FarWorldAuthorityProducer::request_capture(std::span<const Save::AuthorityWindow> windows) {
    if (!impl_->configured || !impl_->source_ready || windows.empty() || windows.size() > kSlots ||
        !set_wanted(windows)) {
        return false;
    }
    // Preserve the capture plan's canonical tile order. Stable deduplication is
    // bounded by kSlots squared and does not turn gaps into source reads.
    impl_->capture_count = 0;
    for (const auto& window : windows) {
        const auto end =
            impl_->capture_windows.begin() + static_cast<std::ptrdiff_t>(impl_->capture_count);
        const auto equal = [&](const auto& entry) {
            return std::tie(entry.min_chunk_x,
                            entry.max_chunk_x,
                            entry.min_chunk_z,
                            entry.max_chunk_z) == std::tie(window.min_chunk_x,
                                                           window.max_chunk_x,
                                                           window.min_chunk_z,
                                                           window.max_chunk_z);
        };
        if (std::none_of(impl_->capture_windows.begin(), end, equal)) {
            impl_->capture_windows[impl_->capture_count++] = window;
        }
    }
    impl_->requested = true;
    impl_->queued = CaptureReason::Request;
    return true;
}

FarWorldAuthorityProducer::CaptureReason
FarWorldAuthorityProducer::capture_boundary_reason() const {
    if (!impl_->requested || !impl_->source_ready || impl_->paused || impl_->active) {
        return CaptureReason::None;
    }
    if (impl_->queued != CaptureReason::None)
        return impl_->queued;
    const auto& state = *impl_->state;
    const std::lock_guard lock(state.mutex);
    return state.pending_reason();
}

bool FarWorldAuthorityProducer::Impl::TryRead(IoExecutor* io,
                                              PumpMode mode,
                                              std::uint64_t budget,
                                              Save::AuthorityReadLimits limits,
                                              Save::AuthorityWindowResult& output) {
    const bool loading = mode == PumpMode::Loading;
    if (read_batch) {
        if (!read_batch->Ready(loading))
            return false;
        if (read_batch->serial != active->serial)
            read_batch.reset();
    }
    const auto first = assembly->tile;
    if (!read_batch) {
        if (!io) {
            output = reader.read(active->windows[first], limits);
            return true;
        }
        auto batch = std::allocate_shared<ReadBatch>(
            FarVolumePoolAllocator<ReadBatch>(state->limits.memory));
        batch->reader = &reader;
        batch->limits = limits;
        batch->serial = active->serial;
        const auto available = std::min(kReadBatchWindows, active->window_count - first);
        batch->count = static_cast<std::size_t>(std::min<std::uint64_t>(budget, available));
        std::copy_n(active->windows.data() + first, batch->count, batch->windows.begin());
        using Priority = IoExecutor::Priority;
        const auto priority = loading   ? Priority::Blocking
                              : serving ? Priority::Refresh
                                        : Priority::Coverage;
        if (!io->try_dispatch(ReadBatch::Run, batch, "far-source-windows", priority))
            return false;
        read_batch = std::move(batch);
        ++progress.io_batches;
        // Live submission always yields, even if the worker has already won
        // the race. Loading may consume this batch on the same owner call.
        if (!loading || !read_batch->Ready(true))
            return false;
    }
    output = std::move(read_batch->results[read_batch->consumed++]);
    if (read_batch->consumed == read_batch->completed)
        read_batch.reset();
    return true;
}

FarWorldAuthorityProducer::Error FarWorldAuthorityProducer::Impl::Assemble(IoExecutor* io,
                                                                           PumpMode mode,
                                                                           std::uint64_t budget,
                                                                           bool& waiting) {
    auto& pending = *assembly;
    auto& result = active->committed;
    using Phase = Assembly::Phase;
    switch (pending.phase) {
        case Phase::Read: {
            if (pending.tile == active->window_count) {
                pending.phase = Phase::Prepare;
                break;
            }
            auto limits = capture_limits.read;
            limits.compressed_total_bytes -= progress.compressed_bytes;
            limits.decoded_total_bytes -= progress.decoded_bytes;
            if (!limits.compressed_total_bytes || !limits.decoded_total_bytes) {
                set_read_error("read refused");
                return Error::CommittedReadRefused;
            }
            const auto& window = active->windows[pending.tile];
            Save::AuthorityWindowResult read;
            if (!TryRead(io, mode, budget, limits, read)) {
                waiting = true;
                break;
            }
            progress.last_window = window;
            progress.last_columns = static_cast<std::uint64_t>(std::int64_t(window.max_chunk_x) -
                                                               window.min_chunk_x + 1) *
                                    static_cast<std::uint64_t>(std::int64_t(window.max_chunk_z) -
                                                               window.min_chunk_z + 1);
            progress.last_members = read.members.size();
            // The read's remaining allowances prove these additions cannot wrap.
            progress.compressed_bytes += read.compressed_bytes;
            progress.decoded_bytes += read.decoded_bytes;
            progress.columns += progress.last_columns;
            progress.members += progress.last_members;
            ++progress.reads;
            if (active->deadline.expired()) {
                return Error::SourceReadExpired;
            }
            if (read.membership == Save::AuthorityMembership::Unavailable) {
                set_read_error(read.error);
                return Error::CommittedReadRefused;
            }
            if (progress.reads > 1 && (read.source_identity != result.source_identity ||
                                       read.generation != result.generation)) {
                set_read_error("source changed");
                return Error::CommittedReadRefused;
            }
            result.source_identity = read.source_identity;
            result.generation = read.generation;
            result.overlays = read.overlays;
            pending.read = std::move(read);
            pending.cursor = 0;
            pending.phase = Phase::Members;
            break;
        }
        case Phase::Members:
            if (pending.cursor == pending.read.members.size()) {
                pending.cursor = 0;
                pending.phase = Phase::Chunks;
            } else {
                const auto& member = pending.read.members[pending.cursor++];
                const auto [found, inserted] =
                    pending.members.emplace(std::pair{member.region_x, member.region_z}, member);
                if (!inserted) {
                    if (found->second.generation != member.generation) {
                        set_read_error("source changed");
                        return Error::CommittedReadRefused;
                    }
                    if (member.membership == Save::AuthorityMembership::Present) {
                        found->second.membership = member.membership;
                    }
                }
            }
            break;
        case Phase::Chunks:
            if (pending.cursor == pending.read.chunks.size()) {
                pending.read = {};
                ++pending.tile;
                pending.phase = Phase::Read;
            } else {
                const auto& chunk = pending.read.chunks[pending.cursor++];
                if (!chunk) {
                    return Error::AuthorityUnavailable;
                }
                pending.chunks.emplace(chunk->get_id(), chunk);
            }
            break;
        case Phase::Prepare:
            if (pending.members.size() > result.members.max_size() ||
                pending.chunks.size() > result.chunks.max_size()) {
                return Error::AllocationFailure;
            }
            // Exact capacities, bounded by the sum of the admitted per-read
            // evidence/records, with at most kSlots reads. Payloads are shared.
            result.members.reserve(pending.members.size());
            result.chunks.reserve(pending.chunks.size());
            pending.phase = Phase::PublishMembers;
            break;
        case Phase::PublishMembers:
            if (pending.members.empty()) {
                pending.phase = Phase::PublishChunks;
            } else {
                const auto entry = pending.members.begin();
                result.members.push_back(entry->second);
                pending.members.erase(entry);
            }
            break;
        case Phase::PublishChunks:
            if (pending.chunks.empty()) {
                result.membership = result.chunks.empty() ? Save::AuthorityMembership::ProvenAbsent
                                                          : Save::AuthorityMembership::Present;
                result.compressed_bytes = progress.compressed_bytes;
                result.decoded_bytes = progress.decoded_bytes;
                pending.phase = Phase::Done;
            } else {
                const auto entry = pending.chunks.begin();
                result.chunks.push_back(entry->second);
                pending.chunks.erase(entry);
            }
            break;
        case Phase::Done:
            break;
    }
    return Error::None;
}

void FarWorldAuthorityProducer::pump_capture() {
    // Compatibility owner: one call per prepared frame, with copy and reads on
    // separate boundaries. The controller supplies its explicit per-frame budget.
    (void)pump_capture(
        std::numeric_limits<std::uint64_t>::max(), PumpMode::DeferReads, nullptr, {}, {});
}
std::uint64_t FarWorldAuthorityProducer::pump_capture(std::uint64_t budget,
                                                      IoExecutor* io,
                                                      const FarFrozenCaptureDeadline& frame_slice,
                                                      const BeforeCopy& before_copy) {
    return pump_capture(budget, PumpMode::Poll, io, frame_slice, before_copy);
}
std::uint64_t FarWorldAuthorityProducer::pump_loading_capture(std::uint64_t budget,
                                                              IoExecutor& io,
                                                              const BeforeCopy& before_copy) {
    return pump_capture(budget, PumpMode::Loading, &io, {}, before_copy);
}
std::uint64_t FarWorldAuthorityProducer::pump_capture(std::uint64_t budget,
                                                      PumpMode mode,
                                                      IoExecutor* io,
                                                      const FarFrozenCaptureDeadline& frame_slice,
                                                      const BeforeCopy& before_copy) {
    if (!impl_->requested || budget == 0) {
        return 0;
    }
    const auto dirty = tick();
    if (impl_->queued == CaptureReason::None && dirty.tiles.any())
        impl_->queued = dirty.reason;
    if (impl_->active) {
        if (impl_->age >= impl_->capture_limits.deadline_frames) {
            cancel_capture();
            impl_->error = Error::DeadlineExceeded;
            return 0;
        }
        ++impl_->age;
        if (impl_->active->deadline.expired()) {
            cancel_capture();
            impl_->error = Error::SourceReadExpired;
            return 0;
        }
        if (impl_->paused) {
            return 0;
        }
    } else if (impl_->paused || impl_->queued == CaptureReason::None || !impl_->source_ready) {
        return 0;
    }
    std::uint64_t work = 0;
    try {
        if (!impl_->active) {
            impl_->queued = CaptureReason::None;
            impl_->progress = {};
            const auto& clock = impl_->capture_limits.clock;
            const auto start = clock.now(clock.context);
            if (clock.max_ticks > std::numeric_limits<std::uint64_t>::max() - start) {
                impl_->error = Error::InvalidLimits;
                return 0;
            }
            const FarFrozenCaptureDeadline deadline{
                clock.now, clock.context, start + clock.max_ticks};
            if (deadline.expired()) {
                impl_->error = Error::SourceReadExpired;
                return 0;
            }
            if (impl_->serial == std::numeric_limits<std::uint64_t>::max()) {
                impl_->error = Error::AuthorityUnavailable;
                return 0;
            }
            auto candidate =
                std::allocate_shared<SourceCapture>(FarVolumePoolAllocator<SourceCapture>(memory_));
            candidate->committed = Save::AuthorityWindowResult(memory_);
            candidate->window_count = impl_->capture_count;
            std::copy_n(impl_->capture_windows.begin(),
                        candidate->window_count,
                        candidate->windows.begin());
            candidate->window = candidate->windows.front();
            for (std::size_t index = 1; index < candidate->window_count; ++index) {
                const auto& window = candidate->windows[index];
                candidate->window.min_chunk_x =
                    std::min(candidate->window.min_chunk_x, window.min_chunk_x);
                candidate->window.max_chunk_x =
                    std::max(candidate->window.max_chunk_x, window.max_chunk_x);
                candidate->window.min_chunk_z =
                    std::min(candidate->window.min_chunk_z, window.min_chunk_z);
                candidate->window.max_chunk_z =
                    std::max(candidate->window.max_chunk_z, window.max_chunk_z);
            }
            candidate->deadline = deadline;
            if (before_copy)
                before_copy();
            const auto error = copy_published({candidate->windows.data(), candidate->window_count},
                                              candidate->published);
            ++work;
            ++impl_->progress.operations;
            if (deadline.expired() || error != Error::None) {
                impl_->error = deadline.expired() ? Error::SourceReadExpired : error;
                return work;
            }
            auto assembly = std::allocate_shared<Impl::Assembly>(
                FarVolumePoolAllocator<Impl::Assembly>(memory_), memory_);
            candidate->serial = ++impl_->serial;
            impl_->active = std::move(candidate);
            {
                const std::lock_guard lock(impl_->state->mutex);
                impl_->state->water_reference = impl_->active;
            }
            impl_->assembly = std::move(assembly);
            impl_->age = 1;
            impl_->error = Error::None;
            impl_->read_error_size = 0;
            if (mode == PumpMode::DeferReads) {
                return work;
            }
        }
        // A slice spent before the first look still advances one unit, so loading always ends.
        while (work < budget && (work == 0 || !frame_slice.expired())) {
            if (impl_->active->deadline.expired()) {
                cancel_capture();
                impl_->error = Error::SourceReadExpired;
                break;
            }
            bool waiting = false;
            const auto error = impl_->Assemble(io, mode, budget - work, waiting);
            if (waiting)
                break;
            ++work;
            ++impl_->progress.operations;
            if (error != Error::None) {
                cancel_capture();
                impl_->error = error;
                break;
            }
            if (impl_->assembly->phase == Impl::Assembly::Phase::Done) {
                if (impl_->active->deadline.expired()) {
                    cancel_capture();
                    impl_->error = Error::SourceReadExpired;
                    break;
                }
                impl_->serving = std::move(impl_->active);
                impl_->assembly.reset();
                impl_->error = Error::None;
                break;
            }
        }
    } catch (const std::bad_alloc&) {
        cancel_capture();
        impl_->error = Error::AllocationFailure;
    }
    return work;
}
void FarWorldAuthorityProducer::cancel_capture() {
    {
        const std::lock_guard lock(impl_->state->mutex);
        impl_->state->water_reference.reset();
    }
    if (impl_->active) {
        impl_->error = Error::AuthorityUnavailable;
    }
    impl_->assembly.reset();
    impl_->active.reset();
    impl_->FenceRead(false);
}
FarWorldAuthorityProducer::CaptureProgress FarWorldAuthorityProducer::capture_progress() const {
    return impl_->progress;
}

void FarWorldAuthorityProducer::fence_source_reads(bool paused) {
    if (paused)
        impl_->FenceRead(true);
    if (!impl_->retired)
        impl_->paused = paused;
}
void FarWorldAuthorityProducer::invalidate_source() {
    cancel_capture();
    impl_->source_ready = false;
    impl_->queued = impl_->retired ? CaptureReason::None : CaptureReason::SavedSource;
    impl_->error = Error::AuthorityUnavailable;
}
void FarWorldAuthorityProducer::retire() {
    impl_->retired = true;
    impl_->FenceRead(true);
    // Retire first: no subsequent source operation can reacquire eligibility.
    cancel_frozen();
    cancel_prepared();
    invalidate_source();
    impl_->serving.reset();
    impl_->requested = false;
    impl_->paused = true;
    impl_->capture_limits = {};
}
bool FarWorldAuthorityProducer::retired() const {
    return impl_->retired;
}
bool FarWorldAuthorityProducer::refresh_saved_source(const std::filesystem::path& root,
                                                     std::string& error) {
    if (impl_->paused) {
        error = "Source reads are paused.";
        return false;
    }
    const bool partial = impl_->active && (impl_->progress.reads != 0 || impl_->read_batch);
    invalidate_source();
    const bool admitted = admit_saved_source(root, impl_->capture_limits.read, error);
    if (admitted && partial) {
        impl_->queued = CaptureReason::None;
        impl_->error = Error::CommittedReadRefused;
        impl_->set_read_error("source changed");
    }
    if (!admitted) {
        impl_->set_read_error(error);
    }
    return admitted;
}
const FarWorldAuthorityProducer::SourceCapture* FarWorldAuthorityProducer::capture() const {
    return impl_->serving.get();
}
FarWorldAuthorityProducer::CaptureStatus FarWorldAuthorityProducer::capture_status() const {
    const auto serving = impl_->serving ? impl_->serving->serial : 0;
    const bool queued = impl_->queued != CaptureReason::None;
    return {.error = impl_->error,
            .serving_serial = serving,
            .target_serial = queued && impl_->serial < std::numeric_limits<std::uint64_t>::max()
                                 ? impl_->serial + 1
                                 : impl_->serial,
            .active = impl_->active != nullptr,
            .queued = queued,
            .paused = impl_->paused,
            .latest_ready = serving != 0 && !impl_->active && !queued && impl_->source_ready &&
                            impl_->error == Error::None};
}
std::string_view FarWorldAuthorityProducer::capture_read_error() const {
    return {impl_->read_error.data(), impl_->read_error_size};
}

struct FarWorldAuthorityProducer::CoverageColumns {
    struct Tile {
        static constexpr std::size_t side = 131;
        FarVolumeTileKey key;
        std::uint64_t identity;
        bool complete = false;
        std::array<float, side * side> heights;
        std::array<FarFrozenWaterSample, side * side> water;
    };
    std::weak_ptr<const SourceCapture> source;
    std::weak_ptr<const Systems::SHIELD_WorldSystem> world;
    std::uint64_t generation = 0;
    std::array<std::shared_ptr<Tile>, kSlots> tiles;
};

std::shared_ptr<Producer::CoverageColumns> FarWorldAuthorityProducer::retain_coverage_columns(
    const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world) {
    if (!world || !impl_->serving || impl_->retired)
        return {};
    try {
        auto columns =
            std::allocate_shared<CoverageColumns>(FarVolumePoolAllocator<CoverageColumns>(memory_));
        columns->source = impl_->serving;
        columns->world = world;
        columns->generation = world->water_seed_terrain_generation();
        impl_->columns = columns;
        return columns;
    } catch (const std::bad_alloc&) {
        return {};
    }
}

struct FarWorldAuthorityProducer::FrozenContext {
    FrozenContext(const std::shared_ptr<Impl>& implementation,
                  const Systems::SHIELD_WorldSystem& sampling_world,
                  const std::shared_ptr<const Systems::SHIELD_WorldSystem>& owner,
                  const FarVolumeRequest& capture_request,
                  const FrozenPolicy& capture_policy,
                  const FarFrozenCaptureLimits& capture_limits,
                  const std::shared_ptr<FarVolumeMemoryPool>& capture_pool)
        : producer(implementation)
        , source(implementation->serving)
        , world(&sampling_world)
        , world_owner(owner)
        , pristine_row(sampling_world)
        , request(capture_request)
        , policy(capture_policy)
        , limits(capture_limits)
        , pool(capture_pool)
        , work({capture_limits.max_height_samples,
                capture_limits.max_density_samples,
                capture_limits.max_water_samples},
               capture_limits.work,
               capture_limits.deadline,
               source->deadline,
               FrozenContext::Current,
               this) {
        frozen.pristine.field_identity = policy.pristine_identity;
        frozen.pristine.caves = policy.caves;
        frozen.pristine.numeric = policy.numeric;
        frozen.durable = {source->committed.generation, FarEditedImageState::Committed};
        frozen.content_identity = policy.pristine_identity;
        frozen.use = FarFrozenUse::SessionRender;
        frozen.session_water_resolution = policy.water_resolution;
        world_source.Start(*world, frozen);
    }
    std::weak_ptr<Impl> producer;
    std::shared_ptr<const SourceCapture> source;
    const Systems::SHIELD_WorldSystem* world;
    std::shared_ptr<const Systems::SHIELD_WorldSystem> world_owner;
    Systems::FarDensityRow pristine_row;
    std::shared_ptr<CoverageColumns::Tile> columns;
    std::shared_ptr<Systems::FarDensityBlock> ahead;
    void BindColumns(bool discovery) {
        const auto impl = producer.lock();
        const auto cache = impl ? impl->columns.lock() : nullptr;
        if (!cache || !world_owner || cache->source.lock() != source ||
            cache->world.lock() != world_owner ||
            cache->generation != world->water_seed_terrain_generation())
            return;

        if (!discovery) {
            for (auto& tile : cache->tiles) {
                if (tile && tile->complete && tile->key == request.key &&
                    tile->identity == frozen.content_identity) {
                    columns = std::move(tile);
                    break;
                }
            }
            return;
        }

        // Keep a full image's headroom in the source pool. Tight pools
        // and small sampling limits use the ordinary point callbacks.
        using Tile = CoverageColumns::Tile;
        const auto& memory = impl->state->limits.memory;
        const auto available = memory->limit() - memory->used();
        if (limits.max_height_samples < 2 * Tile::side * Tile::side ||
            available < limits.max_bytes || available - limits.max_bytes < sizeof(Tile))
            return;
        const auto slot = std::find(cache->tiles.begin(), cache->tiles.end(), nullptr);
        if (slot == cache->tiles.end())
            return;
        try {
            columns = std::allocate_shared<Tile>(FarVolumePoolAllocator<Tile>(memory));
            columns->key = request.key;
            columns->identity = frozen.content_identity;
            *slot = columns;
        } catch (const std::bad_alloc&) {
            // Reuse is optional.
        }
    }
    std::size_t ColumnIndex(std::int64_t x, std::int64_t z) const {
        const auto tier = FarTierAt(request.key.tier);
        // Admission rejects unknown tiers before columns exist.
        if (!tier)
            return 0;
        const auto edge = std::int64_t(tier->tile_edge_meters);
        const auto step = std::int64_t(tier->sample_spacing_meters);
        const auto ix = (x - request.key.x * edge) / step + 1;
        const auto iz = (z - request.key.z * edge) / step + 1;
        return static_cast<std::size_t>(iz * std::int64_t{CoverageColumns::Tile::side} + ix);
    }
    bool has_terrain = false;
    FarVolumeRequest request;
    FrozenPolicy policy;
    FarFrozenCaptureLimits limits;
    std::shared_ptr<FarVolumeMemoryPool> pool;
    FarFrozenCaptureWork work;
    FarFrozenWorldSource world_source;
    FarFrozenCaptureSource frozen;
    FarFrozenRegion region;
    Save::AuthorityWindow required{};
    std::size_t committed_count = 0;
    // Fixed scratch bound: two published owners per slot and 512 committed records.
    std::array<FrozenRecord, 3u * kSlots> storage{};
    std::array<const FrozenRecord*, 3u * kSlots> water_storage{};
    std::size_t count = 0, water_count = 0;
    bool water_failed = false, work_failed = false;
    std::span<FrozenRecord> records() {
        return {storage.data(), count};
    }
    std::span<const FrozenRecord* const> water_records() const {
        return {water_storage.data(), water_count};
    }
    static bool Current(const void* context) noexcept {
        const auto& value = *static_cast<const FrozenContext*>(context);
        const auto impl = value.producer.lock();
        return impl && impl->source_ready && !impl->paused && impl->error == Error::None &&
               impl->serving == value.source && value.world_source.current();
    }
    void Bind() {
        world_source.Bind(frozen);
        frozen.committed = [this](std::uint8_t, const FarVolumePosition& p) {
            return TerrainAt(records(), 2, p);
        };
        frozen.parked = [this](std::uint8_t, const FarVolumePosition& p) {
            return TerrainAt(records(), 1, p);
        };
        frozen.live = [this](std::uint8_t, const FarVolumePosition& p) {
            return TerrainAt(records(), 0, p);
        };
        frozen.water = [this](std::int64_t x,
                              std::int64_t z) -> std::optional<FarFrozenWaterSample> {
            const auto value = WaterAt(water_records(), 2, x, z);
            const auto result =
                value.presence == FarFrozenPresence::Present
                    ? std::optional{value.sample}
                    : BaseWater(*world, policy.water_resolution, x, z, work, work_failed);
            water_failed = water_failed || (!result && !work_failed);
            return result;
        };
        frozen.parked_water = [this](std::int64_t x, std::int64_t z) {
            return WaterAt(water_records(), 1, x, z);
        };
        frozen.live_water = [this](std::int64_t x, std::int64_t z) {
            return WaterAt(water_records(), 0, x, z);
        };
    }
};
struct FarWorldAuthorityProducer::FrozenComposition {
    std::shared_ptr<FrozenContext> context;
    std::shared_ptr<const FarFrozenObservation> held;
    FarFrozenObservation::Capture observation;
    enum class Phase {
        Records,
        Sort,
        Header,
        Terrain,
        Water,
        Shared,
        Duplicates,
        Identity,
        Capture,
        CoverageRecords,
        CoverageCells,
        CoverageWater,
        CoverageHeight,
        CoveragePublish
    };
    Phase phase = Phase::Records;
    std::size_t cursor = 0, scalar = 0, neighbour = 0;
    FarVolumePosition lo{}, hi{}, node{};
    const FrozenRecord* other = nullptr;
    bool discovery = false;
    bool baking = false;
    FarVolumeCoverageIntent coverage_intent;
    FarVolumeCoverageCursor coverage;
    FarVolumeRequest coverage_request;
    void Extend(float low, float high) {
        auto& extra = coverage_intent.extra_span;
        extra =
            extra ? FarVolumeCoverageSpan{std::min(extra->min_y, low), std::max(extra->max_y, high)}
                  : FarVolumeCoverageSpan{low, high};
    }
    FrozenResult Start(const std::shared_ptr<Impl>& impl,
                       const Systems::SHIELD_WorldSystem& world,
                       const std::shared_ptr<const Systems::SHIELD_WorldSystem>& owner,
                       const FarVolumeRequest& request,
                       const FrozenPolicy& policy,
                       const FarFrozenCaptureLimits& limits,
                       const std::shared_ptr<FarVolumeMemoryPool>& pool) {
        const auto* source = impl->serving.get();
        if (impl->error != Error::None) {
            return {impl->error, FarFrozenCaptureError::None};
        }
        if (!source || !impl->source_ready || impl->paused ||
            source->committed.membership == Save::AuthorityMembership::Unavailable) {
            return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
        }
        if (source->deadline.expired() || limits.deadline.expired()) {
            return {Error::None, FarFrozenCaptureError::DeadlineExceeded};
        }
        if (policy.water_resolution != 4 && policy.water_resolution != 8 &&
            policy.water_resolution != 16 && policy.water_resolution != 32) {
            return {Error::WaterUnavailable, FarFrozenCaptureError::None};
        }
        const auto tier = FarTierAt(request.key.tier);
        if (!tier ||
            request.key.x <= -kFarVolumeExactCoordinateLimitMeters / tier->tile_edge_meters ||
            request.key.x >= kFarVolumeExactCoordinateLimitMeters / tier->tile_edge_meters ||
            request.key.z <= -kFarVolumeExactCoordinateLimitMeters / tier->tile_edge_meters ||
            request.key.z >= kFarVolumeExactCoordinateLimitMeters / tier->tile_edge_meters) {
            return {Error::None, FarFrozenCaptureError::InvalidRegion};
        }
        // A tile's complete halo must fit a requested window, never just the
        // union's diagnostic bounding rectangle (which can contain gaps).
        Save::AuthorityWindow required;
        if (!Producer::source_window(request.key, required) ||
            !std::any_of(source->windows.begin(),
                         source->windows.begin() +
                             static_cast<std::ptrdiff_t>(source->window_count),
                         [&](const auto& window) {
                             return required.min_chunk_x >= window.min_chunk_x &&
                                    required.max_chunk_x <= window.max_chunk_x &&
                                    required.min_chunk_z >= window.min_chunk_z &&
                                    required.max_chunk_z <= window.max_chunk_z;
                         })) {
            return {Error::InvalidWindow, FarFrozenCaptureError::None};
        }
        if (source->published.size() > 2u * kSlots) {
            return {Error::None, FarFrozenCaptureError::WorkLimit};
        }

        try {
            const auto scope = world.acquire_worldgen_sample_scope();
            context = std::allocate_shared<FrozenContext>(
                FarVolumePoolAllocator<FrozenContext>(impl->state->limits.memory),
                impl,
                world,
                owner,
                request,
                policy,
                limits,
                pool);
            context->required = required;
        } catch (const std::bad_alloc&) {
            return {Error::AllocationFailure, FarFrozenCaptureError::None};
        } catch (...) {
            return {Error::None, FarFrozenCaptureError::Unavailable};
        }
        return {};
    }
    FrozenResult SharedStep() {
        auto& c = *context;
        if (cursor == c.count) {
            phase = Phase::Duplicates;
            cursor = 1;
            return {};
        }
        const auto& record = c.storage[cursor];
        if (!record.terrain || (!other && neighbour == 27)) {
            ++cursor;
            neighbour = 0;
            other = nullptr;
            return {};
        }
        if (!other) {
            const auto dx = static_cast<int>(neighbour % 3) - 1;
            const auto dy = static_cast<int>((neighbour / 3) % 3) - 1;
            const auto dz = static_cast<int>(neighbour / 9) - 1;
            const auto key = std::tuple(record.layer,
                                        std::int64_t(record.coords.x) + dx,
                                        std::int64_t(record.coords.z) + dz,
                                        std::int64_t(record.coords.y) + dy);
            ++neighbour;
            if (key <= RecordKey(record)) {
                return {};
            }
            const auto records = c.records();
            const auto found = std::lower_bound(
                records.begin(), records.end(), key, [](const auto& candidate, const auto& value) {
                    return RecordKey(candidate) < value;
                });
            if (found == records.end() || RecordKey(*found) != key || !found->terrain) {
                return {};
            }
            other = &*found;
            lo = {std::int64_t(std::max(record.coords.x, other->coords.x)) * CHUNK_SIZE_X,
                  std::int64_t(std::max(record.coords.y, other->coords.y)) * CHUNK_SIZE_Y,
                  std::int64_t(std::max(record.coords.z, other->coords.z)) * CHUNK_SIZE_Z};
            hi = {(std::int64_t(std::min(record.coords.x, other->coords.x)) + 1) * CHUNK_SIZE_X,
                  (std::int64_t(std::min(record.coords.y, other->coords.y)) + 1) * CHUNK_SIZE_Y,
                  (std::int64_t(std::min(record.coords.z, other->coords.z)) + 1) * CHUNK_SIZE_Z};
            node = lo;
            return {};
        }
        if (Node(record, node) != Node(*other, node)) {
            return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
        }
        if (++node.x > hi.x) {
            node.x = lo.x;
            if (++node.y > hi.y) {
                node.y = lo.y;
                if (++node.z > hi.z) {
                    other = nullptr;
                }
            }
        }
        return {};
    }
    FrozenResult Step() {
        auto& c = *context;
        const auto before = [](const auto& a, const auto& b) {
            return RecordKey(a) < RecordKey(b);
        };
        switch (phase) {
            case Phase::Records: {
                const auto published = c.source->published.size();
                if (cursor == published + c.source->committed.chunks.size()) {
                    phase = Phase::Sort;
                    cursor = c.count;
                    break;
                }
                const auto item = cursor++;
                if (item < published) {
                    const auto& image = c.source->published[item];
                    if (!Contains(c.required, image.coords)) {
                        break;
                    }
                    c.storage[c.count++] = {image.coords,
                                            image.parked ? 1u : 0u,
                                            image.terrain_authority,
                                            image.water_authority ? image.water_resolution : 0,
                                            image.sdf,
                                            image.material,
                                            image.bed,
                                            image.depth};
                } else {
                    const auto& chunk = c.source->committed.chunks[item - published];
                    if (!chunk) {
                        return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
                    }
                    // The committed reader includes one extra contributor halo.
                    const Save::AuthorityWindow halo{c.required.min_chunk_x - 1,
                                                     c.required.max_chunk_x + 1,
                                                     c.required.min_chunk_z - 1,
                                                     c.required.max_chunk_z + 1};
                    if (!Contains(halo, chunk->get_coords())) {
                        break;
                    }
                    if (c.committed_count == kSlots) {
                        return {Error::None, FarFrozenCaptureError::WorkLimit};
                    }
                    ++c.committed_count;
                    c.storage[c.count++] = {
                        chunk->get_coords(),
                        2,
                        chunk->has_terrain_authority(),
                        chunk->has_water_authority() ? chunk->current_water_resolution.load() : 0,
                        chunk->sdf_data,
                        chunk->material_data,
                        chunk->water_bed_mm,
                        chunk->water_depth_mm};
                }
                std::push_heap(c.storage.begin(),
                               c.storage.begin() + static_cast<std::ptrdiff_t>(c.count),
                               before);
                break;
            }
            case Phase::Sort:
                if (cursor == 0) {
                    phase = Phase::Header;
                    break;
                }
                std::pop_heap(c.storage.begin(),
                              c.storage.begin() + static_cast<std::ptrdiff_t>(cursor),
                              before);
                --cursor;
                break;
            case Phase::Header: {
                if (cursor == c.count) {
                    phase = Phase::Shared;
                    cursor = 0;
                    break;
                }
                const auto& record = c.storage[cursor];
                constexpr std::size_t samples =
                    std::size_t{CHUNK_SIZE_X + 1} * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
                if ((cursor != 0 && RecordKey(c.storage[cursor - 1]) == RecordKey(record)) ||
                    (record.terrain &&
                     (record.sdf.size() != samples ||
                      (!record.material.empty() && record.material.size() != samples)))) {
                    return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
                }
                c.has_terrain |= record.terrain;
                scalar = 0;
                phase = Phase::Terrain;
                break;
            }
            case Phase::Terrain: {
                const auto& record = c.storage[cursor];
                if (record.terrain && scalar < record.sdf.size()) {
                    if (!std::isfinite(record.sdf[scalar++])) {
                        return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
                    }
                    break;
                }
                if (record.resolution != 0) {
                    if (record.resolution != 4 && record.resolution != 8 &&
                        record.resolution != 16 && record.resolution != 32) {
                        return {Error::WaterUnavailable, FarFrozenCaptureError::None};
                    }
                    const auto cells =
                        std::size_t(record.resolution) * std::size_t(record.resolution);
                    if (record.bed.size() != cells || record.depth.size() != cells) {
                        return {Error::WaterUnavailable, FarFrozenCaptureError::None};
                    }
                    c.water_storage[c.water_count++] = &record;
                }
                phase = Phase::Water;
                scalar = 0;
                break;
            }
            case Phase::Water: {
                const auto& record = c.storage[cursor];
                if (record.resolution != 0 && scalar < record.depth.size()) {
                    if (record.depth[scalar++] < 0) {
                        return {Error::WaterUnavailable, FarFrozenCaptureError::None};
                    }
                    break;
                }
                ++cursor;
                phase = Phase::Header;
                break;
            }
            case Phase::Shared:
                return SharedStep();
            case Phase::Duplicates: {
                if (cursor < c.water_count) {
                    const auto& a = *c.water_storage[cursor - 1];
                    const auto& b = *c.water_storage[cursor++];
                    if (a.layer == b.layer && a.coords.x == b.coords.x &&
                        a.coords.z == b.coords.z) {
                        return {Error::WaterUnavailable, FarFrozenCaptureError::None};
                    }
                } else {
                    phase = Phase::Identity;
                }
                break;
            }
            case Phase::Identity: {
                const auto result = c.world_source.Pump(1);
                if (result.error != FarFrozenCaptureError::None) {
                    return {Error::None, result.error};
                }
                if (result.complete) {
                    c.Bind();
                    c.BindColumns(discovery);
                    if (discovery) {
                        phase = Phase::CoverageRecords;
                        cursor = 0;
                        break;
                    }
                    const auto tier = FarTierAt(c.request.key.tier);
                    if (!tier) {
                        return {Error::None, FarFrozenCaptureError::InvalidRegion};
                    }
                    if (c.request.span.min_y >= c.request.span.max_y ||
                        c.request.span.min_y % tier->brick_edge_meters ||
                        c.request.span.max_y % tier->brick_edge_meters) {
                        return {Error::None, FarFrozenCaptureError::InvalidRegion};
                    }
                    if (c.request.field_identity != c.frozen.content_identity) {
                        return {Error::None, FarFrozenCaptureError::IdentityMismatch};
                    }
                    const auto edge = std::int64_t(tier->tile_edge_meters);
                    c.region = {
                        static_cast<std::uint8_t>(c.request.key.tier),
                        {{c.request.key.x * edge, c.request.span.min_y, c.request.key.z * edge},
                         {(c.request.key.x + 1) * edge,
                          c.request.span.max_y,
                          (c.request.key.z + 1) * edge}}};
                    const auto impl = c.producer.lock();
                    if (!impl) {
                        return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
                    }
                    auto input = std::allocate_shared<FarFrozenCaptureInput>(
                        FarVolumePoolAllocator<FarFrozenCaptureInput>(impl->state->limits.memory));
                    // Borrow stable callback objects from the retained context, never their
                    // targets.
                    input->source.pristine = c.frozen.pristine;
                    input->source.durable = c.frozen.durable;
                    input->source.content_identity = c.frozen.content_identity;
                    input->source.use = c.frozen.use;
                    input->source.session_water_resolution = c.frozen.session_water_resolution;
                    input->source.committed = std::cref(c.frozen.committed);
                    input->source.overlays = c.source->committed.overlays;
                    input->source.parked = std::cref(c.frozen.parked);
                    input->source.live = std::cref(c.frozen.live);
                    input->source.water = std::cref(c.frozen.water);
                    input->source.parked_water = std::cref(c.frozen.parked_water);
                    input->source.live_water = std::cref(c.frozen.live_water);
                    if (c.columns) {
                        // Same closed lattice regardless of the final vertical
                        // span. Discovery already resolved all three layers.
                        input->source.pristine.height = [&c](std::int64_t x, std::int64_t z) {
                            return c.columns->heights[c.ColumnIndex(x, z)];
                        };
                        input->source.water = [&c](std::int64_t x, std::int64_t z) {
                            return c.columns->water[c.ColumnIndex(x, z)];
                        };
                        input->source.parked_water = {};
                        input->source.live_water = {};
                    }
                    input->regions = {&c.region, 1};
                    input->owner = context;
                    input->current = FrozenContext::Current;
                    auto bounded = c.limits;
                    bounded.work = &c.work;
                    if (!c.world_owner) {
                        bounded.frame_slice = nullptr;
                        bounded.frame_work = nullptr;
                    }
                    observation.Start(input, bounded, c.pool, std::move(held));
                    // Only the retained world path can batch a proven pristine
                    // tile. Water has its own independent layer resolution.
                    const auto prepared =
                        std::ranges::find_if(impl->prepared, [&c](const auto& candidate) {
                            return candidate.columns == c.columns;
                        });
                    if (c.columns && prepared != impl->prepared.end()) {
                        c.ahead = std::move(prepared->block);
                        impl->prepared.erase(prepared);
                    }
                    if (c.world_owner && !c.has_terrain) {
                        observation.pristine_row_ = &c.pristine_row;
                        observation.ahead_ = c.ahead.get();
                        observation.ahead_jobs_ = &c.world->far_density_jobs();
                    } else {
                        c.ahead.reset();
                    }
                    phase = Phase::Capture;
                }
                break;
            }
            case Phase::Capture:
                break;
            case Phase::CoverageRecords:
            case Phase::CoverageCells:
            case Phase::CoverageWater:
            case Phase::CoverageHeight:
            case Phase::CoveragePublish:
                return CoverageStep();
        }
        return {};
    }
    FrozenResult CoverageStep() {
        auto& c = *context;
        const auto tier = FarTierAt(c.request.key.tier);
        if (!tier) {
            return {Error::None, FarFrozenCaptureError::InvalidRegion};
        }
        const auto edge = std::int64_t(tier->tile_edge_meters);
        const auto step = std::int64_t(tier->sample_spacing_meters);
        const auto min_x = c.request.key.x * edge - step;
        const auto max_x = (c.request.key.x + 1) * edge + step;
        const auto min_z = c.request.key.z * edge - step;
        const auto max_z = (c.request.key.z + 1) * edge + step;
        if (phase == Phase::CoverageRecords) {
            if (cursor == c.count) {
                phase = Phase::CoverageWater;
                cursor = 0;
                return {};
            }
            const auto& record = c.storage[cursor];
            const auto rx = std::int64_t(record.coords.x) * CHUNK_SIZE_X;
            const auto rz = std::int64_t(record.coords.z) * CHUNK_SIZE_Z;
            if (rx > max_x || rx + CHUNK_SIZE_X < min_x || rz > max_z ||
                rz + CHUNK_SIZE_Z < min_z) {
                ++cursor;
                return {};
            }
            if (record.terrain) {
                const auto bottom = std::int64_t(record.coords.y) * CHUNK_SIZE_Y;
                Extend(static_cast<float>(bottom), static_cast<float>(bottom + CHUNK_SIZE_Y));
            }
            // Water authority owns a whole column. A higher layer replaces all
            // cells, even when its grid resolution differs or it is explicitly dry.
            bool selected = record.resolution != 0;
            for (unsigned layer = 0; layer < record.layer; ++layer) {
                selected = selected && WaterAt(c.water_records(), layer, rx, rz).presence ==
                                           FarFrozenPresence::Absent;
            }
            if (selected) {
                scalar = 0;
                phase = Phase::CoverageCells;
            } else {
                ++cursor;
            }
            return {};
        }
        if (phase == Phase::CoverageCells) {
            const auto& record = c.storage[cursor];
            if (scalar == record.depth.size()) {
                ++cursor;
                phase = Phase::CoverageRecords;
                return {};
            }
            const auto resolution = static_cast<std::size_t>(record.resolution);
            // Compare rational cell edges without truncating sub-metre cells
            // (resolution 32 also supports 16-metre chunk columns).
            const auto x = std::int64_t(record.coords.x) * CHUNK_SIZE_X * record.resolution +
                           static_cast<std::int64_t>(scalar % resolution) * CHUNK_SIZE_X;
            const auto z = std::int64_t(record.coords.z) * CHUNK_SIZE_Z * record.resolution +
                           static_cast<std::int64_t>(scalar / resolution) * CHUNK_SIZE_Z;
            if (record.depth[scalar] > 0 && x <= max_x * record.resolution &&
                x + CHUNK_SIZE_X > min_x * record.resolution && z <= max_z * record.resolution &&
                z + CHUNK_SIZE_Z > min_z * record.resolution) {
                const float height =
                    static_cast<float>(std::int64_t(record.bed[scalar]) + record.depth[scalar]) /
                    1000.0f;
                Extend(height, height);
            }
            ++scalar;
            return {};
        }
        if (phase == Phase::CoverageWater) {
            constexpr auto side = CoverageColumns::Tile::side;
            if (cursor == side * side) {
                if (coverage.Start(coverage_intent, c.frozen.content_identity) !=
                    FarVolumeFacadeError::None) {
                    return {Error::None, FarFrozenCaptureError::InvalidRegion};
                }
                phase = Phase::CoverageHeight;
                return {};
            }
            const auto x = min_x + static_cast<std::int64_t>(cursor % side) * step;
            const auto z = min_z + static_cast<std::int64_t>(cursor / side) * step;
            // Relief and lakes come from workers, one row at a time. Water is read at the
            // middle of its cell, which lies in the same chunk column.
            using World = Systems::SHIELD_WorldSystem;
            constexpr auto edge_x = static_cast<float>(CHUNK_SIZE_X);
            constexpr auto edge_z = static_cast<float>(CHUNK_SIZE_Z);
            // Only a pump with a time limit has a frame to give back; others carry on here.
            const auto* slice = c.limits.frame_slice;
            if (cursor % side == 0 && slice && slice->now &&
                c.world->GroundStateOf({static_cast<float>(min_x) - edge_x,
                                        static_cast<float>(z) - edge_z,
                                        static_cast<float>(max_x) + edge_x,
                                        static_cast<float>(z) + edge_z}) ==
                    World::GroundState::Baking) {
                baking = true;
                return {};
            }
            std::optional<FarFrozenWaterSample> sample;
            for (unsigned layer = 0; layer < 3; ++layer) {
                if (!c.work.ChargeWater()) {
                    return {Error::None, FarFrozenCaptureError::WorkLimit};
                }
                const auto value = WaterAt(c.water_records(), layer, x, z);
                if (value.presence == FarFrozenPresence::Present) {
                    sample = value.sample;
                    break;
                }
            }
            if (!sample) {
                sample =
                    BaseWater(*c.world, c.policy.water_resolution, x, z, c.work, c.work_failed);
            }
            if (c.work_failed) {
                return {Error::None, FarFrozenCaptureError::WorkLimit};
            }
            if (!sample || !std::isfinite(sample->surface_height)) {
                return {Error::WaterUnavailable, FarFrozenCaptureError::None};
            }
            if (c.columns) {
                if (!c.work.ChargeHeight())
                    return {Error::None, FarFrozenCaptureError::WorkLimit};
                c.columns->heights[cursor] =
                    c.world->GetTerrainHeightAt(static_cast<float>(x), static_cast<float>(z));
                c.columns->water[cursor] = *sample;
            }
            if (sample->wet) {
                Extend(sample->surface_height, sample->surface_height);
            }
            ++cursor;
            return {};
        }
        if (phase == Phase::CoverageHeight) {
            if (coverage.Complete()) {
                if (coverage.Finish(coverage_request) != FarVolumeFacadeError::None) {
                    return {Error::None, FarFrozenCaptureError::InvalidRegion};
                }
                phase = Phase::CoveragePublish;
                return {};
            }
            if (!c.columns && !c.work.ChargeHeight()) {
                return {Error::None, FarFrozenCaptureError::WorkLimit};
            }
            const auto [x, z] = coverage.Column();
            const auto height = c.columns ? c.columns->heights[c.ColumnIndex(x, z)]
                                          : c.world->GetTerrainHeightAt(static_cast<float>(x),
                                                                        static_cast<float>(z));
            if (coverage.Observe(height) != FarVolumeFacadeError::None) {
                return {Error::None, FarFrozenCaptureError::NonFiniteSample};
            }
        }
        return {};
    }
    FrozenPump Pump(std::uint64_t budget,
                    std::shared_ptr<const FarFrozenObservation>& output,
                    FarVolumeRequest* coverage_output = nullptr) {
        FrozenPump result;
        if (!context) {
            result.result.source = Error::AuthorityUnavailable;
            return result;
        }
        try {
            const auto scope = context->world->acquire_worldgen_sample_scope();
            while (result.work < budget) {
                FarFrozenCaptureDeadline::Reading look;
                if (!discovery && context->world_owner && result.work != 0 &&
                    context->limits.ShouldYield(look))
                    break;
                if (!FrozenContext::Current(context.get())) {
                    const auto impl = context->producer.lock();
                    result.result =
                        !impl || !impl->source_ready || impl->paused ||
                                impl->serving != context->source || impl->error != Error::None
                            ? FrozenResult{Error::AuthorityUnavailable, FarFrozenCaptureError::None}
                            : FrozenResult{Error::None, FarFrozenCaptureError::IdentityMismatch};
                    break;
                }
                if (!context->work.CheckDeadline(look)) {
                    result.result.capture = FarFrozenCaptureError::DeadlineExceeded;
                    break;
                }
                if (phase == Phase::Capture) {
                    // Observation carries the same source guard and both
                    // deadlines. Forward the unused allowance without nesting
                    // a second producer pump around each scalar.
                    const auto captured = observation.Pump(budget - result.work, output);
                    result.work += captured.work;
                    result.records += captured.records;
                    result.complete = captured.complete;
                    result.result.capture = captured.error;
                    if (captured.error == FarFrozenCaptureError::DeadlineExceeded ||
                        context->work.deadline_exceeded()) {
                        result.result.capture = FarFrozenCaptureError::DeadlineExceeded;
                    } else if (context->work_failed) {
                        result.result.capture = FarFrozenCaptureError::WorkLimit;
                    } else if (context->water_failed) {
                        result.result.source = Error::WaterUnavailable;
                    }
                } else {
                    baking = false;
                    result.result = Step();
                    if (baking) {
                        result.baking = true;
                        break;
                    }
                    ++result.work;
                    if (!discovery && context->world_owner && context->limits.frame_work)
                        context->limits.frame_work->Spend(1, 0);
                }
                if (discovery) {
                    if (!FrozenContext::Current(context.get())) {
                        result.result = {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
                    } else if (context->work.deadline_exceeded() ||
                               !context->work.CheckDeadline()) {
                        result.result = {Error::None, FarFrozenCaptureError::DeadlineExceeded};
                    } else if (result.result.ok() && phase == Phase::CoveragePublish &&
                               coverage_output) {
                        if (context->columns)
                            context->columns->complete = true;
                        *coverage_output = coverage_request;
                        result.complete = true;
                    }
                }
                if (!result.result.ok() || result.complete) {
                    break;
                }
            }
        } catch (const std::bad_alloc&) {
            result.result.source = Error::AllocationFailure;
        } catch (...) {
            result.result.capture = FarFrozenCaptureError::Unavailable;
        }
        if (!result.result.ok() || result.complete) {
            observation.Cancel();
            context.reset();
        }
        return result;
    }
};

bool FarWorldAuthorityProducer::source_window(const FarVolumeTileKey& key,
                                              Save::AuthorityWindow& output) {
    FarTileKey checked;
    const auto tier = FarTierAt(key.tier);
    if (!tier || !ToFarTileKey(key, checked)) {
        return false;
    }
    const auto edge = std::int64_t(tier->tile_edge_meters);
    const auto step = std::int64_t(tier->sample_spacing_meters);
    const auto low_x = Floor(key.x * edge - step - 1, CHUNK_SIZE_X);
    const auto high_x = Floor((key.x + 1) * edge + step, CHUNK_SIZE_X);
    const auto low_z = Floor(key.z * edge - step - 1, CHUNK_SIZE_Z);
    const auto high_z = Floor((key.z + 1) * edge + step, CHUNK_SIZE_Z);
    if (low_x < Chunk::kPackedMinXz || high_x > Chunk::kPackedMaxXz ||
        low_z < Chunk::kPackedMinXz || high_z > Chunk::kPackedMaxXz) {
        return false;
    }
    output = {static_cast<int>(low_x),
              static_cast<int>(high_x),
              static_cast<int>(low_z),
              static_cast<int>(high_z)};
    return true;
}

FarWorldAuthorityProducer::FrozenResult FarWorldAuthorityProducer::start_coverage(
    const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
    const FarVolumeCoverageIntent& intent,
    const FrozenPolicy& policy,
    const FarFrozenCaptureLimits& limits) {
    FarVolumeCoverageCursor validation;
    if (impl_->retired || !world || impl_->frozen) {
        return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
    }
    if (validation.Start(intent, policy.pristine_identity) != FarVolumeFacadeError::None) {
        return {Error::None, FarFrozenCaptureError::InvalidRegion};
    }
    try {
        auto composition = std::allocate_shared<FrozenComposition>(
            FarVolumePoolAllocator<FrozenComposition>(memory_));
        composition->discovery = true;
        composition->coverage_intent = intent;
        const FarVolumeRequest request{intent.key, {}, policy.pristine_identity};
        const auto result =
            composition->Start(impl_, *world, world, request, policy, limits, memory_);
        if (result.ok()) {
            impl_->frozen = std::move(composition);
        }
        return result;
    } catch (const std::bad_alloc&) {
        return {Error::AllocationFailure, FarFrozenCaptureError::None};
    }
}

FarWorldAuthorityProducer::FrozenPump
FarWorldAuthorityProducer::pump_coverage(std::uint64_t budget, FarVolumeRequest& output) {
    if (!impl_->frozen || !impl_->frozen->discovery) {
        return {{Error::AuthorityUnavailable, FarFrozenCaptureError::None}, 0, false};
    }
    std::shared_ptr<const FarFrozenObservation> unused;
    const auto result = impl_->frozen->Pump(budget, unused, &output);
    if (!result.result.ok() || result.complete) {
        cancel_frozen();
    }
    return result;
}

FarWorldAuthorityProducer::FrozenResult
FarWorldAuthorityProducer::compose_frozen(const Systems::SHIELD_WorldSystem& world,
                                          const FarVolumeRequest& request,
                                          const FrozenPolicy& policy,
                                          const FarFrozenCaptureLimits& limits,
                                          const std::shared_ptr<FarVolumeMemoryPool>& pool,
                                          std::shared_ptr<const FarFrozenObservation>& output,
                                          std::shared_ptr<const FarFrozenObservation> held) const {
    FrozenComposition composition;
    composition.held = std::move(held);
    const auto start = composition.Start(impl_, world, {}, request, policy, limits, pool);
    if (!start.ok()) {
        return start;
    }
    for (;;) {
        const auto result = composition.Pump(std::numeric_limits<std::uint64_t>::max(), output);
        if (!result.result.ok() || result.complete) {
            return result.result;
        }
    }
}
FarWorldAuthorityProducer::FrozenResult FarWorldAuthorityProducer::start_frozen(
    const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
    const FarVolumeRequest& request,
    const FrozenPolicy& policy,
    const FarFrozenCaptureLimits& limits,
    const std::shared_ptr<FarVolumeMemoryPool>& pool,
    std::shared_ptr<const FarFrozenObservation> held) {
    cancel_frozen();
    if (impl_->retired || !world) {
        return {Error::AuthorityUnavailable, FarFrozenCaptureError::None};
    }
    try {
        auto composition = std::allocate_shared<FrozenComposition>(
            FarVolumePoolAllocator<FrozenComposition>(memory_));
        composition->held = std::move(held);
        const auto result = composition->Start(impl_, *world, world, request, policy, limits, pool);
        if (result.ok()) {
            impl_->frozen = std::move(composition);
        }
        return result;
    } catch (const std::bad_alloc&) {
        return {Error::AllocationFailure, FarFrozenCaptureError::None};
    }
}
FarWorldAuthorityProducer::FrozenPump
FarWorldAuthorityProducer::pump_frozen(std::uint64_t budget,
                                       std::shared_ptr<const FarFrozenObservation>& output) {
    if (!impl_->frozen || impl_->frozen->discovery) {
        return {{Error::AuthorityUnavailable, FarFrozenCaptureError::None}, 0, false};
    }
    const auto result = impl_->frozen->Pump(budget, output);
    if (!result.result.ok() || result.complete) {
        cancel_frozen();
    }
    return result;
}
void FarWorldAuthorityProducer::prepare_frozen(
    const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
    std::span<const FarVolumeRequest> next,
    const FrozenPolicy& policy,
    const FarFrozenCaptureLimits& limits) {
    auto& impl = *impl_;
    const auto cache = impl.columns.lock();
    const auto* const source = world.get();
    if (impl.retired || !source || !cache || !impl.serving ||
        cache->source.lock() != impl.serving || cache->world.lock() != world ||
        cache->generation != source->water_seed_terrain_generation()) {
        cancel_prepared();
        return;
    }
    try {
        std::vector<Impl::Prepared> prepared;
        std::vector<std::shared_ptr<Systems::FarDensityBlock>> blocks;
        for (const auto& request :
             next.first(std::min(next.size(), Systems::FarDensityJobs::kBlocks))) {
            const auto tile = std::ranges::find_if(cache->tiles, [&](const auto& candidate) {
                return candidate && candidate->complete && candidate->key == request.key &&
                       candidate->identity == policy.pristine_identity;
            });
            const auto tier = FarTierAt(request.key.tier);
            if (tile == cache->tiles.end() || !tier)
                continue;
            const auto step = std::int64_t(tier->sample_spacing_meters);
            const auto edge = std::int64_t(tier->tile_edge_meters);
            const auto [min_y, max_y] = request.span;
            constexpr auto kLimit = kFarVolumeExactCoordinateLimitMeters;
            constexpr auto side = CoverageColumns::Tile::side;
            if (min_y < -kLimit || max_y > kLimit || min_y >= max_y || edge / step + 3 != side)
                continue;
            const auto rows = static_cast<std::size_t>((max_y - min_y) / step + 3);
            if (rows > limits.max_density_samples / (side * side))
                continue;
            const Systems::FarDensityGrid grid{
                {request.key.x * edge - step, min_y - step, request.key.z * edge - step},
                tier->sample_spacing_meters,
                policy.caves,
                {side, rows, side}};
            const auto old = std::ranges::find_if(impl.prepared, [&](const auto& candidate) {
                return candidate.request == request && candidate.columns == *tile &&
                       candidate.block->grid() == grid;
            });
            auto block = old != impl.prepared.end()
                             ? old->block
                             : Systems::FarDensityBlock::Make(grid,
                                                              *tile,
                                                              (*tile)->heights,
                                                              cache->generation,
                                                              memory_,
                                                              limits.max_bytes);
            if (!block)
                break;
            blocks.push_back(block);
            prepared.push_back({request, *tile, std::move(block)});
        }
        impl.prepared = std::move(prepared);
        source->PlanFarDensity(blocks);
    } catch (const std::bad_alloc&) {
        cancel_prepared();
    }
}
void FarWorldAuthorityProducer::cancel_prepared() {
    impl_->prepared.clear();
}
void FarWorldAuthorityProducer::cancel_frozen() {
    impl_->frozen.reset();
}
bool FarWorldAuthorityProducer::frozen_active() const {
    return impl_->frozen != nullptr;
}

} // namespace Luminumbra::World
