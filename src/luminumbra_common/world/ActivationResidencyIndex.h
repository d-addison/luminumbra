#pragma once

#include "Chunk.h"
#include "ChunkLifecycleChanges.h"
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luminumbra::World {

// Owner-thread derived state. Only publication, never worker completion, may
// change content versions or residency. Neither the index nor its counters is hashed.
class ActivationResidencyIndex {
public:
    ActivationResidencyIndex() = default;
    ~ActivationResidencyIndex() {
        clear();
    }
    ActivationResidencyIndex(const ActivationResidencyIndex&) = delete;
    ActivationResidencyIndex& operator=(const ActivationResidencyIndex&) = delete;
    ActivationResidencyIndex(ActivationResidencyIndex&&) = delete;
    ActivationResidencyIndex& operator=(ActivationResidencyIndex&&) = delete;

    struct SurfaceSpan {
        int min_y = 0;
        int max_y = 0;
        int center_y = 0;
        u8 biome_id = 255u;
    };
    struct Candidate {
        IVec3 coords{0};
        bool surface = false;
        int ring_distance = 0;
        int horizontal_distance_sq = 0;
        int vertical_rank = 0;
        bool interior_focus = false;
    };
    struct Priority {
        bool operator()(const Candidate& a, const Candidate& b) const {
            if (a.interior_focus != b.interior_focus)
                return a.interior_focus;
            if (a.surface != b.surface)
                return a.surface;
            if (a.ring_distance != b.ring_distance)
                return a.ring_distance < b.ring_distance;
            if (a.horizontal_distance_sq != b.horizontal_distance_sq)
                return a.horizontal_distance_sq < b.horizontal_distance_sq;
            if (a.vertical_rank != b.vertical_rank)
                return a.vertical_rank < b.vertical_rank;
            if (a.coords.y != b.coords.y)
                return a.coords.y < b.coords.y;
            if (a.coords.x != b.coords.x)
                return a.coords.x < b.coords.x;
            return a.coords.z < b.coords.z;
        }
    };
    struct LifecycleCounts {
        std::size_t ready_chunks = 0;
        std::size_t renderable_chunks = 0;
        std::size_t idle_chunks = 0;
        std::size_t loading_chunks = 0;
        std::size_t meshing_chunks = 0;
        std::size_t pending_lod_chunks = 0;
        bool operator==(const LifecycleCounts&) const = default;
    };
    struct Counters {
        // Production census work: changed residents only. Debug validation is
        // deliberately excluded and recomputes the full independent census.
        std::uint64_t lifecycle_chunk_visits = 0;
        std::uint64_t lifecycle_snapshots = 0;
        std::uint64_t span_cache_hits = 0;
        std::uint64_t span_cache_misses = 0;
        std::uint64_t columns_scanned =
            0; // wanted/eviction enumeration, including order restoration
        std::uint64_t water_owner_visits = 0; // affected resident stacks on insert/erase
        std::uint64_t index_updates = 0;      // residency, content, and wanted-priority changes
    };
    struct Column {
        int x = 0;
        int z = 0;
        std::uint64_t content_version = 0;
        std::uint64_t span_version = 0;
        std::optional<SurfaceSpan> span;
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> residents;
        std::map<int, std::shared_ptr<Chunk>> water_layers;
        bool water_mesh_source_selected = false;
        ChunkID water_mesh_source_id = 0;
        u64 water_mesh_invalidation_version = 0;
    };

    static u64 column_key(int x, int z) {
        return (static_cast<u64>(static_cast<u32>(x)) << 32u) | static_cast<u32>(z);
    }

    template<typename Sampler>
    SurfaceSpan surface_span(int x, int z, const Sampler& sample) {
        auto& column = ensure_column(x, z);
        if (column.span && column.span_version == column.content_version) {
            ++m_counters.span_cache_hits;
            return *column.span;
        }
        ++m_counters.span_cache_misses;
        column.span = sample(x, z);
        column.span_version = column.content_version;
        return *column.span;
    }

    void content_changed(const IVec3& coords) {
        auto& column = ensure_column(coords.x, coords.z);
        // Reset the cached value as well as its version, including at saturation.
        if (column.content_version != std::numeric_limits<std::uint64_t>::max())
            ++column.content_version;
        column.span.reset();
        m_dirty_columns.insert(column_key(coords.x, coords.z));
        ++m_counters.index_updates;
    }

    void insert(const std::shared_ptr<Chunk>& chunk) {
        const auto coords = chunk->get_coords();
        auto& column = ensure_column(coords.x, coords.z);
        if (const auto old = column.residents.find(chunk->get_id());
            old != column.residents.end() && old->second != chunk)
            old->second->bind_lifecycle_changes(nullptr);
        column.residents.insert_or_assign(chunk->get_id(), chunk);
        chunk->bind_lifecycle_changes(m_lifecycle_changes);
        column.water_layers.insert_or_assign(coords.y, chunk);
        observe_lifecycle(*chunk);
        update_water_owners(column);
        m_resident_columns.insert(column_key(coords.x, coords.z));
        m_nonresident_columns.erase(column_key(coords.x, coords.z));
        if (const auto it = m_wanted.find(chunk->get_id()); it != m_wanted.end())
            remove_pending(it->second);
        m_dirty_columns.insert(column_key(coords.x, coords.z));
        ++m_counters.index_updates;
    }

    void erase(const Chunk& chunk) {
        m_collision_candidates.erase(chunk.get_id());
        if (const auto previous = m_lifecycle_states.find(chunk.get_id());
            previous != m_lifecycle_states.end()) {
            adjust_lifecycle(previous->second.mask, false);
            m_lifecycle_states.erase(previous);
        }
        const auto coords = chunk.get_coords();
        const auto key = column_key(coords.x, coords.z);
        if (const auto it = m_columns.find(key); it != m_columns.end()) {
            if (const auto old = it->second.residents.find(chunk.get_id());
                old != it->second.residents.end())
                old->second->bind_lifecycle_changes(nullptr);
            it->second.residents.erase(chunk.get_id());
            it->second.water_layers.erase(coords.y);
            update_water_owners(it->second);
            if (it->second.residents.empty()) {
                m_resident_columns.erase(key);
                if (m_wanted_columns.contains(key)) {
                    m_nonresident_columns.insert(key);
                } else {
                    m_nonresident_columns.erase(key);
                    m_columns.erase(it);
                }
            }
        }
        // Unbind first: an already received state notification must not leave
        // an orphan ID queued after the resident is removed.
        m_lifecycle_changes->erase(chunk.get_id());
        if (const auto it = m_wanted.find(chunk.get_id()); it != m_wanted.end())
            add_pending(it->second);
        m_dirty_columns.insert(key);
        ++m_counters.index_updates;
    }

    // Owner-thread publication/reservation changes only. Stale completions
    // and unadopted scratch chunks cannot change a resident's contribution.
    void observe_lifecycle(const Chunk& chunk) {
        const auto coords = chunk.get_coords();
        const auto column = m_columns.find(column_key(coords.x, coords.z));
        if (column == m_columns.end())
            return;
        const auto resident = column->second.residents.find(chunk.get_id());
        if (resident == column->second.residents.end() || resident->second.get() != &chunk)
            return;
        m_lifecycle_changes->erase(chunk.get_id());
        ++m_counters.lifecycle_chunk_visits;
        const auto state = chunk.get_state();
        const auto mask = static_cast<u8>(
            (state == ChunkState::Ready ? 1u : 0u) |
            (state == ChunkState::Ready && !chunk.mesh_vertices.empty() &&
                     !chunk.mesh_indices.empty()
                 ? 2u
                 : 0u) |
            (state == ChunkState::Idle ? 4u : 0u) | (state == ChunkState::Loading ? 8u : 0u) |
            (state == ChunkState::Meshing ? 16u : 0u) |
            (chunk.pending_lod.load(std::memory_order_acquire) >= 0 ? 32u : 0u));
        const auto [previous, inserted] =
            m_lifecycle_states.try_emplace(chunk.get_id(), LifecycleState{&chunk, mask});
        if (!inserted) {
            adjust_lifecycle(previous->second.mask, false);
            previous->second = LifecycleState{&chunk, mask};
        }
        adjust_lifecycle(mask, true);
        observe_collision(chunk);
    }

    // Collider publication changes eligibility without changing the lifecycle census.
    // Do not drain pending state notifications: the next census must still observe them.
    void observe_collision(const Chunk& chunk) {
        const auto resident = m_lifecycle_states.find(chunk.get_id());
        if (resident == m_lifecycle_states.end() || resident->second.chunk != &chunk)
            return;
        // Match the LOD0 availability predicate used by the collision publisher.
        // Maintain only changed residents, so body allocation can follow ID order
        // without scanning or copying the resident world every tick.
        if (chunk.get_state() == ChunkState::Ready && !chunk.mesh_vertices.empty() &&
            !chunk.mesh_indices.empty() && chunk.current_lod.load(std::memory_order_acquire) == 0 &&
            !chunk.has_collision.load(std::memory_order_acquire))
            m_collision_candidates.insert(chunk.get_id());
        else
            m_collision_candidates.erase(chunk.get_id());
    }

    const std::set<ChunkID>& collision_candidates() const {
        return m_collision_candidates;
    }

    const LifecycleCounts& lifecycle_counts() {
        // Setters outside streaming publication use the same changed-ID path.
        // Unordered iteration only sums diagnostics; never selects/publishes work.
        m_lifecycle_changes->take(m_pending_lifecycle);
        for (const auto id : m_pending_lifecycle) {
            const auto resident = m_lifecycle_states.find(id);
            if (resident != m_lifecycle_states.end())
                observe_lifecycle(*resident->second.chunk);
        }
        m_pending_lifecycle.clear();
        ++m_counters.lifecycle_snapshots;
        return m_lifecycle_counts;
    }

    // Acknowledge only after the owner thread queued the whole affected stack.
    // Lookup and scalar writes cannot allocate or disturb residency/publication.
    void acknowledge_water_mesh_invalidation(const Chunk& source) {
        const auto coords = source.get_coords();
        const auto column = m_columns.find(column_key(coords.x, coords.z));
        if (column != m_columns.end()) {
            column->second.water_mesh_source_selected = true;
            column->second.water_mesh_source_id = source.get_id();
            column->second.water_mesh_invalidation_version = source.water_mesh_invalidation_version;
        }
    }

    // Accept unique candidates with priorities already merged across anchors.
    // Rebuild priorities when the anchor chunks or policy radius change.
    // On unchanged inputs, insert/erase maintain the missing ordered set directly.
    void replace_wanted(const std::vector<Candidate>& candidates) {
        m_wanted.clear();
        m_wanted_columns.clear();
        m_pending.clear();
        m_surface_pending = 0;
        for (const auto& candidate : candidates) {
            const auto id = Chunk::calculate_id(candidate.coords);
            m_wanted.emplace(id, candidate);
            m_wanted_columns.insert(column_key(candidate.coords.x, candidate.coords.z));
            const auto it = m_columns.find(column_key(candidate.coords.x, candidate.coords.z));
            if (it == m_columns.end() || !it->second.residents.contains(id))
                add_pending(candidate);
        }
        // Only visit nonresident cache entries, bounded by the previous and
        // current sampled footprints; never rescan resident chunks here.
        for (auto it = m_nonresident_columns.begin(); it != m_nonresident_columns.end();) {
            if (!m_wanted_columns.contains(*it)) {
                m_columns.erase(*it);
                it = m_nonresident_columns.erase(it);
            } else {
                ++it;
            }
        }
        ++m_counters.index_updates;
    }

    const auto& pending() const {
        return m_pending;
    }
    std::size_t surface_pending() const {
        return m_surface_pending;
    }
    const auto& columns() const {
        return m_columns;
    }
    const auto& resident_columns() const {
        return m_resident_columns;
    }
    const auto& dirty_columns() const {
        return m_dirty_columns;
    }
    void clear_dirty_columns() {
        m_dirty_columns.clear();
    }
    void note_column_scan(std::size_t count = 1) {
        m_counters.columns_scanned += count;
    }
    const Counters& counters() const {
        return m_counters;
    }

    // Boot-only continuation after publication and lifecycle changes have drained.
    // Each omitted streaming update observes the census twice; unsigned counters wrap
    // exactly as repeated observations do. This accessor never observes resident items.
    const LifecycleCounts& continue_quiescent_observations(std::uint64_t updates) {
        m_counters.lifecycle_snapshots += updates * 2u;
        return m_lifecycle_counts;
    }

    void invalidate_spans() {
        for (auto& [key, column] : m_columns) {
            (void)key;
            content_changed(IVec3(column.x, 0, column.z));
        }
    }

    void clear() {
        for (const auto& [key, column] : m_columns) {
            (void)key;
            for (const auto& [id, chunk] : column.residents) {
                (void)id;
                chunk->bind_lifecycle_changes(nullptr);
            }
        }
        m_lifecycle_changes->take(m_pending_lifecycle);
        m_pending_lifecycle.clear();
        m_lifecycle_states.clear();
        m_collision_candidates.clear();
        m_lifecycle_counts = {};
        m_columns.clear();
        m_resident_columns.clear();
        m_nonresident_columns.clear();
        m_dirty_columns.clear();
        m_wanted.clear();
        m_wanted_columns.clear();
        m_pending.clear();
        m_surface_pending = 0;
        ++m_counters.index_updates;
    }

private:
    void adjust_lifecycle(u8 mask, bool add) {
        const auto adjust = [mask, add](std::size_t& count, unsigned bit) {
            if ((mask & bit) != 0u) {
                if (add)
                    ++count;
                else
                    --count;
            }
        };
        adjust(m_lifecycle_counts.ready_chunks, 1u);
        adjust(m_lifecycle_counts.renderable_chunks, 2u);
        adjust(m_lifecycle_counts.idle_chunks, 4u);
        adjust(m_lifecycle_counts.loading_chunks, 8u);
        adjust(m_lifecycle_counts.meshing_chunks, 16u);
        adjust(m_lifecycle_counts.pending_lod_chunks, 32u);
    }

    void update_water_owners(Column& column) {
        // One residency-change pass, bounded by this column's resident stack.
        // Layer Y owns the half-open band [Y, nextY) * CHUNK_SIZE_Y (lowest open
        // below, highest open above), so adjacent owners never share a level.
        // Every resident is invalidated because insertion/removal can also move
        // the shared water source, even when its own interval stays unchanged.
        for (auto it = column.water_layers.begin(); it != column.water_layers.end(); ++it) {
            ++m_counters.water_owner_visits;
            auto& chunk = *it->second;
            const auto next = std::next(it);
            chunk.water_mesh_min_y = it == column.water_layers.begin()
                                         ? -std::numeric_limits<double>::infinity()
                                         : static_cast<double>(it->first) * CHUNK_SIZE_Y;
            chunk.water_mesh_max_y = next == column.water_layers.end()
                                         ? std::numeric_limits<double>::infinity()
                                         : static_cast<double>(next->first) * CHUNK_SIZE_Y;
            ++chunk.water_mesh_owner_version;
            chunk.water_mesh_generated.store(false, std::memory_order_release);
        }
    }

    Column& ensure_column(int x, int z) {
        const auto [it, inserted] = m_columns.try_emplace(column_key(x, z));
        if (inserted) {
            it->second.x = x;
            it->second.z = z;
            m_nonresident_columns.insert(column_key(x, z));
        }
        return it->second;
    }
    void add_pending(const Candidate& candidate) {
        if (m_pending.insert(candidate).second && candidate.surface)
            ++m_surface_pending;
    }
    void remove_pending(const Candidate& candidate) {
        if (m_pending.erase(candidate) != 0 && candidate.surface)
            --m_surface_pending;
    }

    std::unordered_map<u64, Column> m_columns;
    std::unordered_set<u64> m_resident_columns;
    std::unordered_set<u64> m_nonresident_columns;
    std::unordered_set<u64> m_dirty_columns;
    std::unordered_map<ChunkID, Candidate> m_wanted;
    std::unordered_set<u64> m_wanted_columns;
    std::set<Candidate, Priority> m_pending;
    std::size_t m_surface_pending = 0;
    // One contribution and borrowed pointer per resident, held alive by
    // columns(). Erased with residency; never a history of visited chunks.
    struct LifecycleState {
        const Chunk* chunk = nullptr;
        u8 mask = 0;
    };
    std::shared_ptr<ChunkLifecycleChanges> m_lifecycle_changes =
        std::make_shared<ChunkLifecycleChanges>();
    std::unordered_set<ChunkID> m_pending_lifecycle;
    std::unordered_map<ChunkID, LifecycleState> m_lifecycle_states;
    std::set<ChunkID> m_collision_candidates;
    LifecycleCounts m_lifecycle_counts;
    Counters m_counters;
};

} // namespace Luminumbra::World
