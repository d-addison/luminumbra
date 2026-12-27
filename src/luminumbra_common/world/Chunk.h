#pragma once

#include "../../../include/luminumbra/core/Types.h"
#include "FarWorldAuthorityChanges.h"
#include "core/Profiler.h"
#include "core/WaterSeedInputs.h"
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace Luminumbra {

namespace World {
struct FarLodSdfSnapshot;
struct NearTerrainMeshSnapshot;
} // namespace World

enum class ChunkState : u8 {
    Unloaded,
    Loading,
    Idle,
    Meshing,
    Ready,
    Unloading
};

// Persisted or edited SDFs remain authoritative after a save clears the
// transient dirty bit.  Far-LOD capture uses this explicit provenance.
enum class ChunkSdfProvenance : u8 {
    GeneratedCurrentParams,
    LoadedOrEdited,
};

// One queued id per dirty chunk; storage is bounded by the world's resident and
// parked inventories. The owner drains it after simulation, without scanning them.
class ChunkWaterChanges {
public:
    void enqueue(ChunkID id) {
        const std::lock_guard lock(m_mutex);
        m_pending.push_back(id);
    }
    void take(std::vector<ChunkID>& pending) {
        const std::lock_guard lock(m_mutex);
        pending.clear();
        pending.swap(m_pending);
    }

private:
    std::mutex m_mutex;
    std::vector<ChunkID> m_pending;
};

class ChunkLifecycleChanges;

struct VoxelVertex {
    Vec3 position;
    Vec3 normal;
    u32 material_id;
};

class Chunk {
public:
    static constexpr i32 kPackedMinXz = -(1 << 20);
    static constexpr i32 kPackedMaxXz = (1 << 20) - 1;
    static constexpr i32 kPackedMinY = -(1 << 21);
    static constexpr i32 kPackedMaxY = (1 << 21) - 1;

    Chunk(const IVec3& coords);
    // Owner only, after streaming quiescence. No runtime bindings or job state escape.
    [[nodiscard]] std::shared_ptr<Chunk> capture_save_snapshot() const;
    const IVec3& get_coords() const {
        return m_coords;
    }
    ChunkID get_id() const {
        return m_id;
    }

    // Thread-safe state management
    ChunkState get_state() const {
        return m_state.load(std::memory_order_acquire);
    }

    void set_state(ChunkState new_state) {
        m_state.store(new_state, std::memory_order_release);
        notify_lifecycle_change();
    }
    // Derived census binding; never authority, serialized state or hash input.
    void bind_lifecycle_changes(const std::shared_ptr<ChunkLifecycleChanges>& changes);
    void bind_far_world_authority_changes(std::weak_ptr<World::FarWorldAuthorityChanges> changes) {
        m_far_world_changes.store(std::move(changes), std::memory_order_release);
    }

    // Owner-thread capture at streaming publication. Reuses immutable bytes for
    // identical input; mutation creates a new value while workers retain the old.
    std::shared_ptr<const World::FarLodSdfSnapshot>
    capture_far_lod_sdf(std::size_t& bytes_copied) const;

    // --- Voxel edit tracking ---
    // True when sdf/heightmap voxel data was mutated AFTER generation and has
    // not been persisted yet. Generation, loading, and meshing leave the flag
    // clear; runtime voxel edits must call mark_voxel_data_dirty, and a
    // successful save clears it again.
    void mark_voxel_data_dirty() {
        invalidate_near_terrain_snapshot();
        notify_far_world_change(World::FarWorldAuthorityChange::Terrain);
        advance_water_seed_edit_generation();
        m_terrain_authority.store(true, std::memory_order_release);
        m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::LoadedOrEdited),
                               std::memory_order_release);
        u32 revision = m_voxel_revision.load(std::memory_order_acquire);
        while (revision != std::numeric_limits<u32>::max() &&
               !m_voxel_revision.compare_exchange_weak(
                   revision, revision + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        m_hash_revision.fetch_add(1u, std::memory_order_acq_rel);
        m_voxel_data_dirty.store(true, std::memory_order_release);
    }
    void clear_voxel_data_dirty() {
        m_voxel_data_dirty.store(false, std::memory_order_release);
    }
    // Water shares the durable chunk record but does not change voxel geometry
    // or invalidate SDF/render revisions. Water ownership is sticky after saving.
    void mark_water_data_dirty() {
        notify_far_world_change(World::FarWorldAuthorityChange::Water);
        m_water_authority.store(true, std::memory_order_release);
        m_hash_revision.fetch_add(1u, std::memory_order_acq_rel);
        m_voxel_data_dirty.store(true, std::memory_order_release);
    }
    // Changes to authoritative voxel or water fields must mark the corresponding dirty data.
    u64 authority_hash_revision() const {
        return m_hash_revision.load(std::memory_order_acquire);
    }
    // Owner-thread identity of mutable authority. Array writers advance revision;
    // public solver bookkeeping is compared directly without scanning cell data.
    struct AuthorityStamp {
        u64 revision = 0;
        bool water_initialized = false;
        bool water_sleeping = false;
        int water_resolution = 0;
        int quiet_ticks = 0;
        u32 max_delta_bits = 0;
        bool operator==(const AuthorityStamp&) const = default;
    };
    AuthorityStamp authority_stamp() const {
        return {.revision = authority_hash_revision(),
                .water_initialized = has_water_sim.load(std::memory_order_acquire),
                .water_sleeping = is_water_sleeping.load(std::memory_order_acquire),
                .water_resolution = current_water_resolution.load(std::memory_order_acquire),
                .quiet_ticks = ticks_below_threshold,
                .max_delta_bits = std::bit_cast<u32>(max_water_delta_last_tick)};
    }
    // Bounded migration validation and exact comparison of evolution-relevant
    // water state, including persisted mirrors consumed by queries and sources.
    bool has_complete_water_state() const;
    bool same_water_state(const Chunk& other) const;
    // Exact comparison of fields that affect rendered water surface geometry.
    bool same_water_geometry(const Chunk& other) const;
    // Clear water while preserving terrain ownership and geometry.
    void clear_water_data();
    // Runtime-only write obligation, independent of terrain provenance/revisions.
    // Generation and promotion preserve it; only a committed save acknowledges it.
    void retire_legacy_water() {
        clear_water_data();
        m_pending_water_retirement.store(true, std::memory_order_release);
    }
    bool has_pending_water_retirement() const {
        return m_pending_water_retirement.load(std::memory_order_acquire);
    }
    void acknowledge_water_retirement() {
        m_pending_water_retirement.store(false, std::memory_order_release);
    }
    bool has_simulation_authority() const {
        return has_water_authority() || has_terrain_authority();
    }
    bool is_voxel_data_dirty() const {
        return m_voxel_data_dirty.load(std::memory_order_acquire) || has_pending_water_retirement();
    }
    void mark_sdf_generated_current_params() {
        invalidate_near_terrain_snapshot();
        // Far capture samples pristine terrain from the generator. Filling or
        // promoting a resident SDF only changes that source if it loses an edit.
        if (m_terrain_authority.exchange(false, std::memory_order_acq_rel))
            notify_far_world_change(World::FarWorldAuthorityChange::Terrain);
        // Terrain ownership and provenance change on every path, so cached authority stamps are
        // stale.
        m_hash_revision.fetch_add(1u, std::memory_order_acq_rel);
        if (has_water_authority()) {
            // Water divergence is sticky authority: a generation/promotion backfill of the
            // terrain must not make the chunk regenerable again.
            m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::LoadedOrEdited),
                                   std::memory_order_release);
            u32 revision = m_voxel_revision.load(std::memory_order_acquire);
            while (revision != std::numeric_limits<u32>::max() &&
                   !m_voxel_revision.compare_exchange_weak(revision,
                                                           revision + 1u,
                                                           std::memory_order_acq_rel,
                                                           std::memory_order_acquire)) {}
            // The representation changed. Persist it before clean durable eviction;
            // its generated terrain remains excluded from the authority projection.
            mark_dirty_for_save();
            return;
        }
        m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::GeneratedCurrentParams),
                               std::memory_order_release);
        m_voxel_revision.store(0u, std::memory_order_release);
        m_voxel_data_dirty.store(false, std::memory_order_release);
    }
    // Post-generation acknowledgement: a promoted/backfilled terrain is pure generation output,
    // except on water-authoritative chunks where the dirty bit may carry unsaved water state.
    void clear_voxel_data_dirty_after_generation() {
        if (!has_water_authority()) {
            clear_voxel_data_dirty();
        }
    }
    void mark_sdf_loaded_or_edited() {
        invalidate_near_terrain_snapshot();
        notify_far_world_change(World::FarWorldAuthorityChange::Terrain);
        advance_water_seed_edit_generation();
        // Claiming terrain authority changes what the authority projection hashes.
        if (!m_terrain_authority.exchange(true, std::memory_order_acq_rel))
            m_hash_revision.fetch_add(1u, std::memory_order_acq_rel);
        m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::LoadedOrEdited),
                               std::memory_order_release);
        u32 expected = 0u;
        m_voxel_revision.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    ChunkSdfProvenance sdf_provenance() const {
        return static_cast<ChunkSdfProvenance>(m_sdf_provenance.load(std::memory_order_acquire));
    }
    u32 voxel_revision() const {
        return m_voxel_revision.load(std::memory_order_acquire);
    }

    // --- Durable water state ---
    // Water fields (depth/flux/bed/sleep bookkeeping) are persisted evolution state. Every writer
    // that changes depth, flux or bed calls mark_water_state_dirty(); sleep bookkeeping marks only
    // chunks that already need authority. Notifications defer ownership and save data to
    // SHIELD_WorldSystem::sync_water_authority(); simulation writers also mark water data dirty.
    // Pass geometry_changed=false for flux-only and sleep/calm bookkeeping mutations that leave
    // depth, bed, level, resolution and sim-presence intact.
    void mark_water_state_dirty(bool geometry_changed = true) {
        notify_far_world_change(World::FarWorldAuthorityChange::Water);
        u32 revision = m_water_revision.load(std::memory_order_acquire);
        while (revision != std::numeric_limits<u32>::max() &&
               !m_water_revision.compare_exchange_weak(
                   revision, revision + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        if (geometry_changed)
            bump_water_geometry_revision();
        m_water_state_dirty.store(true, std::memory_order_release);
        if (m_water_changes && !m_water_change_queued.exchange(true, std::memory_order_acq_rel))
            m_water_changes->enqueue(m_id);
    }
    void bind_water_changes(const std::shared_ptr<ChunkWaterChanges>& changes) {
        if (m_water_changes == changes)
            return;
        m_water_changes = changes;
        m_water_change_queued.store(false, std::memory_order_release);
        if (m_water_changes && is_water_state_dirty()) {
            m_water_change_queued.store(true, std::memory_order_release);
            m_water_changes->enqueue(m_id);
        }
    }
    void acknowledge_water_change() {
        m_water_change_queued.store(false, std::memory_order_release);
    }
    bool is_water_state_dirty() const {
        return m_water_state_dirty.load(std::memory_order_acquire);
    }
    void clear_water_state_dirty() {
        notify_far_world_change(World::FarWorldAuthorityChange::Water);
        m_water_state_dirty.store(false, std::memory_order_release);
    }
    u32 water_revision() const {
        return m_water_revision.load(std::memory_order_acquire);
    }
    // Render-only counter bumped only when water surface geometry inputs change
    // (depth, bed, level mirror, resolution or sim-presence), never for flux or
    // sleep/calm bookkeeping.
    u64 water_geometry_revision() const {
        return m_water_geometry_revision.load(std::memory_order_acquire);
    }
    void bump_water_geometry_revision() noexcept {
        m_water_geometry_revision.fetch_add(1u, std::memory_order_acq_rel);
    }
    // Owner-thread transaction commit after all fallible authority preparation.
    // Transfer divergence directly to sticky authority/save selection without an
    // allocating change notification. Existing queued notifications remain drainable.
    void publish_water_state() noexcept {
        u32 revision = m_water_revision.load(std::memory_order_acquire);
        while (revision != std::numeric_limits<u32>::max() &&
               !m_water_revision.compare_exchange_weak(
                   revision, revision + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
        set_water_authority();
        mark_water_data_dirty();
        clear_water_state_dirty();
    }
    // Sticky: set once the chunk's water state has diverged from worldgen initialisation.
    void set_water_authority() {
        if (sdf_provenance() != ChunkSdfProvenance::LoadedOrEdited || voxel_revision() == 0) {
            invalidate_near_terrain_snapshot();
        }
        notify_far_world_change(World::FarWorldAuthorityChange::Water);
        m_water_authority.store(true, std::memory_order_release);
        m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::LoadedOrEdited),
                               std::memory_order_release);
        u32 expected = 0u;
        m_voxel_revision.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    bool has_water_authority() const {
        return m_water_authority.load(std::memory_order_acquire);
    }
    bool has_terrain_authority() const {
        return m_terrain_authority.load(std::memory_order_acquire);
    }
    // True when the chunk cannot be regenerated byte-identically from worldgen.
    bool needs_authority() const {
        return sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited || has_water_authority() ||
               is_water_state_dirty();
    }
    // Re-arms the save-dirty bit WITHOUT touching provenance or the voxel revision (used to
    // transfer water divergence into the existing save selection and to retry after a failed save).
    void mark_dirty_for_save() {
        m_save_request_generation.fetch_add(1, std::memory_order_acq_rel);
        m_voxel_data_dirty.store(true, std::memory_order_release);
    }
    // A retry can be requested while an earlier write of the same revision is in flight.
    [[nodiscard]] u64 save_request_generation() const {
        return m_save_request_generation.load(std::memory_order_acquire);
    }
    // Approximate heap footprint: sum of vector capacities * element size, including water and
    // mesh buffers. Used for the parked-bytes budget.
    std::size_t estimated_heap_bytes() const {
        std::size_t bytes = 0;
        bytes += sdf_data.capacity() * sizeof(f32);
        bytes += heightmap_data.capacity() * sizeof(f32);
        bytes += material_data.capacity() * sizeof(u8);
        bytes += mesh_vertices.capacity() * sizeof(VoxelVertex);
        bytes += mesh_indices.capacity() * sizeof(u32);
        bytes += water_mesh_vertices.capacity() * sizeof(VoxelVertex);
        bytes += water_mesh_indices.capacity() * sizeof(u32);
        bytes += pending_mesh_vertices.capacity() * sizeof(VoxelVertex);
        bytes += pending_mesh_indices.capacity() * sizeof(u32);
        bytes += pending_water_mesh_vertices.capacity() * sizeof(VoxelVertex);
        bytes += pending_water_mesh_indices.capacity() * sizeof(u32);
        bytes += pending_sdf_data.capacity() * sizeof(f32);
        bytes += pending_heightmap_data.capacity() * sizeof(f32);
        bytes += pending_material_data.capacity() * sizeof(u8);
        bytes += water_level_data.capacity() * sizeof(f32);
        bytes += water_flow_data.capacity() * sizeof(Vec2);
        bytes += water_sim_terrain_height.capacity() * sizeof(f32);
        bytes += water_rest_level.capacity() * sizeof(f32);
        bytes += water_depth_mm.capacity() * sizeof(std::int32_t);
        bytes += water_bed_mm.capacity() * sizeof(std::int32_t);
        bytes += water_edge_flux.capacity() * sizeof(std::int32_t);
        bytes += water_src_mm.capacity() * sizeof(std::int32_t);
        return bytes;
    }
    // Sim-truth footprint only (what a parked chunk keeps after normalize_for_park()).
    std::size_t estimated_sim_bytes() const {
        std::size_t bytes = 0;
        bytes += sdf_data.capacity() * sizeof(f32);
        bytes += heightmap_data.capacity() * sizeof(f32);
        bytes += material_data.capacity() * sizeof(u8);
        bytes += water_level_data.capacity() * sizeof(f32);
        bytes += water_flow_data.capacity() * sizeof(Vec2);
        bytes += water_sim_terrain_height.capacity() * sizeof(f32);
        bytes += water_rest_level.capacity() * sizeof(f32);
        bytes += water_depth_mm.capacity() * sizeof(std::int32_t);
        bytes += water_bed_mm.capacity() * sizeof(std::int32_t);
        bytes += water_edge_flux.capacity() * sizeof(std::int32_t);
        bytes += water_src_mm.capacity() * sizeof(std::int32_t);
        return bytes;
    }
    // Drops every render-side buffer and transient pipeline marker so a quiescent chunk can sit in
    // the parked store. Sim truth (sdf/heightmap/material/water state) is untouched. The caller
    // guarantees no job owns the chunk.
    void normalize_for_park() {
        invalidate_near_terrain_snapshot();
        has_collision.store(false, std::memory_order_release);
        current_lod.store(-1, std::memory_order_release);
        pending_lod.store(-1, std::memory_order_release);
        applied_transition_faces.store(0, std::memory_order_release);
        pending_mesh_ready.store(false, std::memory_order_release);
        pending_water_mesh_generated.store(false, std::memory_order_release);
        pending_mesh_failed.store(false, std::memory_order_release);
        pending_promotion_ready.store(false, std::memory_order_release);
        pending_promotion_failed.store(false, std::memory_order_release);
        pending_generation_ready.store(false, std::memory_order_release);
        water_mesh_generated.store(false, std::memory_order_release);
        std::vector<VoxelVertex>().swap(mesh_vertices);
        std::vector<u32>().swap(mesh_indices);
        std::vector<VoxelVertex>().swap(water_mesh_vertices);
        std::vector<u32>().swap(water_mesh_indices);
        std::vector<VoxelVertex>().swap(pending_mesh_vertices);
        std::vector<u32>().swap(pending_mesh_indices);
        std::vector<VoxelVertex>().swap(pending_water_mesh_vertices);
        std::vector<u32>().swap(pending_water_mesh_indices);
        std::vector<f32>().swap(pending_sdf_data);
        std::vector<f32>().swap(pending_heightmap_data);
        std::vector<u8>().swap(pending_material_data);
        set_state(ChunkState::Idle);
    }
    // Drops the terrain mesh and queues the chunk for a fresh mesh through the normal
    // streaming pass (Idle with no pending LOD is what that pass collects). The water mesh
    // belongs to a different generator and is kept. A chunk with no terrain authority has
    // nothing to rebuild and is left alone. Call only after workers have drained.
    // Returns true when the chunk was queued.
    bool discard_terrain_mesh_for_remesh() {
        if (sdf_data.empty() && heightmap_data.empty()) {
            return false;
        }
        invalidate_near_terrain_snapshot();
        std::vector<VoxelVertex>().swap(mesh_vertices);
        std::vector<u32>().swap(mesh_indices);
        std::vector<VoxelVertex>().swap(pending_mesh_vertices);
        std::vector<u32>().swap(pending_mesh_indices);
        pending_mesh_ready.store(false, std::memory_order_release);
        pending_mesh_failed.store(false, std::memory_order_release);
        pending_lod.store(-1, std::memory_order_release);
        current_lod.store(-1, std::memory_order_release);
        applied_transition_faces.store(0, std::memory_order_release);
        set_state(ChunkState::Idle);
        return true;
    }
    // Call only after workers have drained, when adopting persisted authority.
    // Serialized staging flags cannot represent a job in the current process.
    void reset_pending_jobs() {
        invalidate_near_terrain_snapshot();
        pending_lod.store(-1, std::memory_order_release);
        pending_mesh_ready.store(false, std::memory_order_release);
        pending_water_mesh_generated.store(false, std::memory_order_release);
        pending_mesh_failed.store(false, std::memory_order_release);
        pending_promotion_ready.store(false, std::memory_order_release);
        pending_promotion_failed.store(false, std::memory_order_release);
        pending_generation_ready.store(false, std::memory_order_release);
        pending_mesh_vertices.clear();
        pending_mesh_indices.clear();
        pending_water_mesh_vertices.clear();
        pending_water_mesh_indices.clear();
        pending_sdf_data.clear();
        pending_heightmap_data.clear();
        pending_material_data.clear();
    }

    // Unlike voxel_revision, this derived-input key never resets on regeneration:
    // an edit followed by regeneration must not revive a retired seed payload.
    [[nodiscard]] std::uint64_t water_seed_edit_generation() const {
        return m_water_seed_edit_generation.load(std::memory_order_acquire);
    }
    void stage_water_seed_inputs(std::shared_ptr<HighWaterSeedInputs> inputs) {
        m_water_seed_inputs = std::move(inputs);
    }
    std::shared_ptr<HighWaterSeedInputs> take_water_seed_inputs() {
        return std::exchange(m_water_seed_inputs, {});
    }
    // Const diagnostic of the pending acceleration data; never simulation state.
    [[nodiscard]] const HighWaterSeedInputs* water_seed_inputs() const {
        return m_water_seed_inputs.get();
    }

    // --- Voxel & SDF Data ---
    std::vector<f32> sdf_data;
    std::vector<f32> heightmap_data;

    //  per-voxel material channel. Parallel to sdf_data, same index formula
    // (x + y*(CHUNK_SIZE_X+1) + z*(CHUNK_SIZE_X+1)*(CHUNK_SIZE_Y+1)). LAZILY
    // allocated: stays EMPTY for chunks with no authored structure voxels so
    // pristine/structures-off worlds serialize and hash byte-identically. Only
    // StampStructuresIntoChunk allocates it (assign(padded_volume, 0) where
    // 0 = MaterialType::Air sentinel = "no authored material; classify
    // analytically"). Guard.empty before every read. Far-LOD (step>1) chunks
    // carry no structure material (documented gap) and never allocate this.
    std::vector<u8> material_data;

    // --- Render Data ---
    // Transient mesh evidence: never serialized or included in authority/hash projections.
    // A halo record observes these epochs, so editing one chunk invalidates all
    // dependent records without walking resident chunks or touching worker inputs.
    std::atomic<std::shared_ptr<const World::NearTerrainMeshSnapshot>> near_terrain_snapshot;
    std::atomic<u64> near_terrain_epoch{0};
    void invalidate_near_terrain_snapshot() {
        near_terrain_snapshot.store({}, std::memory_order_release);
        auto epoch = near_terrain_epoch.load(std::memory_order_acquire);
        while (epoch != std::numeric_limits<u64>::max() &&
               !near_terrain_epoch.compare_exchange_weak(
                   epoch, epoch + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {}
    }

    std::vector<VoxelVertex> mesh_vertices;
    std::vector<u32> mesh_indices;
    std::vector<VoxelVertex> water_mesh_vertices;
    std::vector<u32> water_mesh_indices;

    std::vector<VoxelVertex> pending_mesh_vertices;
    std::vector<u32> pending_mesh_indices;
    std::vector<VoxelVertex> pending_water_mesh_vertices;
    std::vector<u32> pending_water_mesh_indices;

    //  ( step 1): voxel data produced inside a PROMOTION
    // generation job (LOD0 promotion of a chunk that was generated
    // surface-band-only), staged for publication on the main thread by
    // process_completed_promotion_jobs — strictly BEFORE the render-mesh
    // (stage B) dispatch, so sim truth never waits on meshing and sdf_data is
    // never written off the main thread. The meshing lane neither writes nor
    // clears these. The previous coarse mesh stays renderable while pending.
    std::vector<f32> pending_sdf_data;
    std::vector<f32> pending_heightmap_data;
    // the promotion lane stamps structure materials into the scratch
    // chunk and stages them here for main-thread publication alongside
    // pending_sdf_data (else a promoted chunk loses its structure materials
    // -> run != replay). Empty when the promoted chunk has no structure
    // voxels (lazy alloc preserved across the lane).
    std::vector<u8> pending_material_data;

    std::atomic<bool> has_collision{false};
    std::atomic<int> current_lod{-1};
    std::atomic<int> pending_lod{-1};
    // Bitmask of MarchingCubes::TerrainTransitionFace skirts baked into the
    // current mesh_vertices. Lets the streaming update detect coarse chunks
    // whose finer neighbors arrived AFTER this chunk was meshed (persistent
    // LOD seam cracks) without scanning mesh vertices per frame.
    std::atomic<u8> applied_transition_faces{0};
    std::atomic<bool> pending_mesh_ready{false};
    std::atomic<bool> pending_water_mesh_generated{false};
    std::atomic<bool> pending_mesh_failed{false};
    //  ( step 1): completion signals for the sim-truth
    // PROMOTION lane. A promotion generation job stages the full LOD0 voxel
    // field into pending_sdf/heightmap/material_data and raises _ready; the
    // main thread publishes it in process_completed_promotion_jobs — before
    // and independently of any render-mesh publish.
    std::atomic<bool> pending_promotion_ready{false};
    std::atomic<bool> pending_promotion_failed{false};
    //   (activation queue): generation-completion signal. The generation
    // job writes this chunk's voxel data and raises the flag; the MAIN thread
    // performs the Loading→Idle flip (publish_completed_generation_jobs) — the
    // chunk state machine is main-thread-owned, so lifecycle is a pure
    // function of main-thread events (the activation queue's requirement),
    // never a worker-timing side effect.
    std::atomic<bool> pending_generation_ready{false};
    std::atomic<u32> mesh_version{0};
    std::atomic<u32> water_mesh_version{0};

    // Render-only owner-thread bounds; worker scratch captures these with the
    // shared column source. Standalone chunks own every finite surface.
    double water_mesh_min_y = -std::numeric_limits<double>::infinity();
    double water_mesh_max_y = std::numeric_limits<double>::infinity();
    bool water_mesh_inputs_captured = false;
    // Render-only capture of the water cells around this column's grid (layout:
    // MarchingCubes::WaterRingIndex). Adjacent chunks read each other's border
    // cells here, so a shared edge gets one height. Empty (or NaN cells) keep the
    // chunk's own cells for that corner.
    std::vector<f32> water_mesh_ring_level;
    std::vector<std::int32_t> water_mesh_ring_depth_mm;
    u64 water_mesh_owner_version = 0;
    ChunkID water_mesh_source_id = 0;
    // Bumped when an adjacent column's shared border cells change. Publication
    // still shows the dispatched mesh but keeps the wake until a later capture
    // matches, like the content compare for this column's own source.
    u64 water_mesh_ring_version = 0;
    // Cadence stamps are render-only, including when regional water stages them.
    u64 water_mesh_invalidation_version = 0;

    // --- Water Simulation Data ---
    std::vector<f32> water_level_data;
    std::vector<Vec2> water_flow_data;
    std::vector<f32> water_sim_terrain_height;
    // Worldgen rest level per cell (WaterLevelAt: lake surface in basins, sea level
    // elsewhere). The flow sim is clamped to never drain a cell below this, so
    // perched lakes stay filled at their basin elevation instead of flowing out.
    std::vector<f32> water_rest_level;
    // ---: fixed-point FLOWING-water state (HASHED; millimetres, deterministic) ---
    // The virtual-pipes (Mei) solver runs on integers so host==peer is bit-exact (the hash
    // FNV-1a's the raw bits). Surface height = water_bed_mm + water_depth_mm. The float arrays
    // above become  mirrors (water_level_data regenerated from mm for the mesher).
    std::vector<std::int32_t>
        water_depth_mm;                     // water depth above bed (mm, >= 0). size = resolution^2
    std::vector<std::int32_t> water_bed_mm; // terrain bed height (mm). re-sampled on edit ()
    // Per-edge persisted outflow flux (mm-vol/tick), signed: +q drains the lower-index cell toward
    // its +X or +Z neighbour. Layout: [2*i + 0] = +X edge of cell i, [2*i + 1] = +Z edge. size =
    // 2*res^2.
    std::vector<std::int32_t> water_edge_flux;
    // (water performance contract) Cached per-cell RIVER SOURCE mask (mm/tick):
    // RIVER_DISCHARGE_MM where RiverInfluenceAt(cell) >= threshold, else 0. A pure function of cell
    // position, so it is computed ONCE (lazily, size-guarded in StepChunkWaterFixed) instead of
    // re-evaluating the noise every tick. NOT serialized and NOT hashed (a derived accelerator);
    // size = resolution^2.
    std::vector<std::int32_t> water_src_mm;
    std::atomic<bool> has_water_sim{false};
    std::atomic<bool> water_mesh_generated{false};
    std::atomic<int> current_water_resolution{8}; // Current water grid resolution (4, 8, 16, or 32)

    // <<< OPTIMIZATION: Activity Culling State >>>
    std::atomic<bool> is_water_sleeping{false};
    // Max change in water level from the last sim tick. Only written by the chunk's own sim job.
    float max_water_delta_last_tick{0.0f};
    // How many consecutive ticks the water has been calm. Only accessed by the main thread.
    int ticks_below_threshold{0};
    // Coalesces water render mesh invalidation so simulation ticks do not force a remesh every
    // frame.
    int water_mesh_dirty_ticks{0};

    static ChunkID calculate_id(const IVec3& coords);
    static IVec3 decode_id(ChunkID id);
    static bool is_valid_state_transition(ChunkState from, ChunkState to);
    bool try_set_state(ChunkState expected_state, ChunkState new_state);

private:
    void advance_water_seed_edit_generation() {
        auto generation = m_water_seed_edit_generation.load(std::memory_order_acquire);
        while (
            generation != std::numeric_limits<std::uint64_t>::max() &&
            !m_water_seed_edit_generation.compare_exchange_weak(
                generation, generation + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
    }
    std::atomic<std::uint64_t> m_water_seed_edit_generation{0};
    // Main-thread owned handle. Workers capture a separate handle, never access
    // this member, and only publish immutable inputs through the ready flag.
    std::shared_ptr<HighWaterSeedInputs> m_water_seed_inputs;
    mutable std::shared_ptr<const World::FarLodSdfSnapshot> m_far_lod_snapshot;
    const IVec3 m_coords;
    const ChunkID m_id;
    void notify_lifecycle_change() const;
    std::atomic<ChunkState> m_state;
    // Per-chunk binding fence; the queue itself is synchronized per index.
    // Workers retain shared Chunk owners through state publication. Unbinding
    // fences enqueue before eviction, and weak ownership permits index teardown.
    mutable std::mutex m_lifecycle_mutex;
    std::weak_ptr<ChunkLifecycleChanges> m_lifecycle_changes;
    std::atomic<bool> m_voxel_data_dirty{false};
    std::atomic<u64> m_save_request_generation{0};
    std::atomic<u8> m_sdf_provenance{static_cast<u8>(ChunkSdfProvenance::GeneratedCurrentParams)};
    std::atomic<u64> m_hash_revision{0};
    std::atomic<u32> m_voxel_revision{0};
    std::atomic<bool> m_water_state_dirty{false};
    std::atomic<bool> m_water_authority{false};
    std::atomic<bool> m_pending_water_retirement{false};
    std::atomic<bool> m_terrain_authority{false};
    void notify_far_world_change(World::FarWorldAuthorityChange change) const {
        if (const auto changes = m_far_world_changes.load(std::memory_order_acquire).lock()) {
            changes->notify(m_coords, change);
        }
    }
    std::atomic<std::weak_ptr<World::FarWorldAuthorityChanges>> m_far_world_changes;
    std::shared_ptr<ChunkWaterChanges> m_water_changes;
    std::atomic<bool> m_water_change_queued{false};
    std::atomic<u32> m_water_revision{0};
    std::atomic<u64> m_water_geometry_revision{0};
};

} // namespace Luminumbra
