#include "Chunk.h"
#include "../core/Log.h"
#include "ChunkLifecycleChanges.h"
#include "FarLodStore.h"
#include "core/Profiler.h"
#include "luminumbra/core/Types.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

namespace Luminumbra {

void Chunk::bind_lifecycle_changes(const std::shared_ptr<ChunkLifecycleChanges>& changes) {
    const std::lock_guard lock(m_lifecycle_mutex);
    m_lifecycle_changes = changes;
}

void Chunk::notify_lifecycle_change() const {
    // Keep the binding locked through enqueue: unbind must fence every old
    // notification before the owner erases/drains its pending IDs on retirement.
    const std::lock_guard lock(m_lifecycle_mutex);
    if (const auto changes = m_lifecycle_changes.lock())
        changes->enqueue(m_id);
}

Chunk::Chunk(const IVec3& coords)
    : m_coords(coords)
    , m_id(calculate_id(coords))
    , m_state(ChunkState::Unloaded) {}

// Keep the same payload inputs as VisitChunkSnapshotInputs, plus region selection flags.
std::shared_ptr<Chunk> Chunk::capture_save_snapshot() const {
    auto copy = std::make_shared<Chunk>(m_coords);
    copy->m_state.store(get_state());
    copy->sdf_data = sdf_data;
    copy->heightmap_data = heightmap_data;
    copy->material_data = material_data;
    copy->mesh_vertices = mesh_vertices;
    copy->mesh_indices = mesh_indices;
    copy->water_mesh_vertices = water_mesh_vertices;
    copy->water_mesh_indices = water_mesh_indices;
    copy->pending_mesh_vertices = pending_mesh_vertices;
    copy->pending_mesh_indices = pending_mesh_indices;
    copy->pending_water_mesh_vertices = pending_water_mesh_vertices;
    copy->pending_water_mesh_indices = pending_water_mesh_indices;
    copy->water_level_data = water_level_data;
    copy->water_flow_data = water_flow_data;
    copy->water_sim_terrain_height = water_sim_terrain_height;
    copy->water_depth_mm = water_depth_mm;
    copy->water_bed_mm = water_bed_mm;
    copy->water_edge_flux = water_edge_flux;
    copy->water_rest_level = water_rest_level;
    copy->max_water_delta_last_tick = max_water_delta_last_tick;
    copy->ticks_below_threshold = ticks_below_threshold;
    copy->water_mesh_dirty_ticks = water_mesh_dirty_ticks;
    copy->has_collision.store(has_collision.load());
    copy->current_lod.store(current_lod.load());
    copy->pending_lod.store(pending_lod.load());
    copy->pending_mesh_ready.store(pending_mesh_ready.load());
    copy->pending_mesh_failed.store(pending_mesh_failed.load());
    copy->mesh_version.store(mesh_version.load());
    copy->water_mesh_version.store(water_mesh_version.load());
    copy->has_water_sim.store(has_water_sim.load());
    copy->water_mesh_generated.store(water_mesh_generated.load());
    copy->current_water_resolution.store(current_water_resolution.load());
    copy->is_water_sleeping.store(is_water_sleeping.load());
    copy->m_voxel_data_dirty.store(m_voxel_data_dirty.load());
    copy->m_save_request_generation.store(save_request_generation());
    copy->m_voxel_revision.store(voxel_revision());
    copy->m_water_revision.store(water_revision());
    copy->m_hash_revision.store(authority_hash_revision());
    copy->m_sdf_provenance.store(m_sdf_provenance.load());
    copy->m_water_state_dirty.store(m_water_state_dirty.load());
    copy->m_water_authority.store(m_water_authority.load());
    copy->m_pending_water_retirement.store(m_pending_water_retirement.load());
    copy->m_terrain_authority.store(m_terrain_authority.load());
    return copy;
}

bool Chunk::has_complete_water_state() const {
    const auto& chunk = *this;
    const int resolution = chunk.current_water_resolution.load();
    if (!chunk.has_water_sim.load() ||
        (resolution != 4 && resolution != 8 && resolution != 16 && resolution != 32))
        return false;
    // Validated before multiplication: at most 1,024 cells / 2,048 flux entries.
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    if (chunk.water_depth_mm.size() != cells || chunk.water_bed_mm.size() != cells ||
        chunk.water_edge_flux.size() != 2u * cells || chunk.ticks_below_threshold < 0 ||
        !std::isfinite(chunk.max_water_delta_last_tick))
        return false;
    if (chunk.water_level_data.size() != cells || chunk.water_flow_data.size() != cells ||
        chunk.water_sim_terrain_height.size() != cells)
        return false;
    for (const auto* mirror :
         {&chunk.water_level_data, &chunk.water_sim_terrain_height, &chunk.water_rest_level}) {
        if ((!mirror->empty() && mirror->size() != cells) ||
            !std::all_of(
                mirror->begin(), mirror->end(), [](float value) { return std::isfinite(value); }))
            return false;
    }
    if ((!chunk.water_flow_data.empty() && chunk.water_flow_data.size() != cells) ||
        !std::all_of(
            chunk.water_flow_data.begin(), chunk.water_flow_data.end(), [](const Vec2& value) {
                return std::isfinite(value.x) && std::isfinite(value.y);
            }))
        return false;
    return std::all_of(chunk.water_depth_mm.begin(),
                       chunk.water_depth_mm.end(),
                       [](std::int32_t depth) { return depth >= 0; });
}

bool Chunk::same_water_state(const Chunk& rhs) const {
    const auto& lhs = *this;
    // Legacy containers have no per-layer water revision or precedence. Only
    // equal evolution-relevant state represents duplicate copies of a column.
    // Persisted mirrors gate queries/sources and resizing, so they participate
    // in equality. Render counters and source masks are accelerators.
    return lhs.water_depth_mm == rhs.water_depth_mm && lhs.water_bed_mm == rhs.water_bed_mm &&
           lhs.water_edge_flux == rhs.water_edge_flux &&
           lhs.water_level_data == rhs.water_level_data &&
           lhs.water_flow_data == rhs.water_flow_data &&
           lhs.water_sim_terrain_height == rhs.water_sim_terrain_height &&
           lhs.current_water_resolution.load() == rhs.current_water_resolution.load() &&
           lhs.has_water_sim.load() == rhs.has_water_sim.load() &&
           lhs.is_water_sleeping.load() == rhs.is_water_sleeping.load() &&
           lhs.ticks_below_threshold == rhs.ticks_below_threshold &&
           std::bit_cast<u32>(lhs.max_water_delta_last_tick) ==
               std::bit_cast<u32>(rhs.max_water_delta_last_tick);
}

bool Chunk::same_water_geometry(const Chunk& rhs) const {
    const auto& lhs = *this;
    return lhs.water_depth_mm == rhs.water_depth_mm && lhs.water_bed_mm == rhs.water_bed_mm &&
           lhs.water_level_data == rhs.water_level_data &&
           lhs.current_water_resolution.load() == rhs.current_water_resolution.load() &&
           lhs.has_water_sim.load() == rhs.has_water_sim.load();
}

void Chunk::clear_water_data() {
    water_level_data.clear();
    water_flow_data.clear();
    water_sim_terrain_height.clear();
    water_rest_level.clear();
    water_depth_mm.clear();
    water_bed_mm.clear();
    water_edge_flux.clear();
    water_src_mm.clear();
    water_mesh_vertices.clear();
    water_mesh_indices.clear();
    has_water_sim.store(false, std::memory_order_release);
    water_mesh_generated.store(false, std::memory_order_release);
    current_water_resolution.store(8, std::memory_order_release);
    is_water_sleeping.store(false, std::memory_order_release);
    max_water_delta_last_tick = 0.0f;
    ticks_below_threshold = 0;
    water_mesh_dirty_ticks = 0;
    bump_water_geometry_revision();
    m_water_authority.store(false, std::memory_order_release);
    clear_water_state_dirty();
    if (!has_terrain_authority()) {
        m_sdf_provenance.store(static_cast<u8>(ChunkSdfProvenance::GeneratedCurrentParams),
                               std::memory_order_release);
    }
    m_hash_revision.fetch_add(1u, std::memory_order_acq_rel);
    m_voxel_data_dirty.store(true, std::memory_order_release);
}

std::shared_ptr<const World::FarLodSdfSnapshot>
Chunk::capture_far_lod_sdf(std::size_t& bytes_copied) const {
    // Full lattice only: at most 17^3 floats and 17^3 material bytes per
    // retained chunk value. Check exact sizes before allocating either vector.
    constexpr std::size_t kSamples =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    if (sdf_data.size() != kSamples || (!material_data.empty() && material_data.size() != kSamples))
        return nullptr;
    // Water ownership shares save provenance with edited terrain, but its
    // generated SDF remains regenerable and must not become a terrain overlay.
    const auto kind = has_terrain_authority() ? World::FarLodBrickSourceKind::Authoritative
                                              : World::FarLodBrickSourceKind::RegenerableCache;
    const std::size_t sdf_bytes = kSamples * sizeof(f32);
    // Byte comparison also handles generation resetting revision to zero,
    // material-only replacement, NaNs and signed zero without changing results.
    if (m_far_lod_snapshot && m_far_lod_snapshot->revision == voxel_revision() &&
        m_far_lod_snapshot->source_kind == kind &&
        m_far_lod_snapshot->material_data.size() == material_data.size() &&
        std::memcmp(std::as_bytes(std::span(m_far_lod_snapshot->sdf_data)).data(),
                    std::as_bytes(std::span(sdf_data)).data(),
                    sdf_bytes) == 0 &&
        (material_data.empty() || std::memcmp(m_far_lod_snapshot->material_data.data(),
                                              material_data.data(),
                                              material_data.size()) == 0))
        return m_far_lod_snapshot;
    auto snapshot = std::make_shared<World::FarLodSdfSnapshot>();
    snapshot->coords = m_coords;
    snapshot->revision = voxel_revision();
    snapshot->source_kind = kind;
    snapshot->sdf_data = sdf_data;
    snapshot->material_data = material_data;
    bytes_copied += sdf_bytes + material_data.size();
    m_far_lod_snapshot = std::move(snapshot);
    return m_far_lod_snapshot;
}

bool Chunk::is_valid_state_transition(ChunkState from, ChunkState to) {
    if (from == to) {
        return true;
    }

    switch (from) {
        case ChunkState::Unloaded:
            return to == ChunkState::Loading;
        case ChunkState::Loading:
            return to == ChunkState::Idle || to == ChunkState::Unloading;
        case ChunkState::Idle:
            return to == ChunkState::Meshing || to == ChunkState::Unloading;
        case ChunkState::Meshing:
            return to == ChunkState::Ready || to == ChunkState::Unloading;
        case ChunkState::Ready:
            return to == ChunkState::Meshing || to == ChunkState::Unloading;
        case ChunkState::Unloading:
            return to == ChunkState::Unloaded;
    }

    return false;
}

bool Chunk::try_set_state(ChunkState expected_state, ChunkState new_state) {
    auto current_state = m_state.load(std::memory_order_acquire);
    do {
        if (current_state != expected_state ||
            !is_valid_state_transition(current_state, new_state)) {
            return false;
        }
    } while (!m_state.compare_exchange_weak(
        current_state, new_state, std::memory_order_acq_rel, std::memory_order_acquire));
    notify_lifecycle_change();
    return true;
}

ChunkID Chunk::calculate_id(const IVec3& coords) {
    // A robust, collision-free method for generating a unique ID from 3D integer coordinates
    // by packing the 32-bit integers into a single 64-bit ID. This method guarantees
    // uniqueness as long as the coordinates fit within the allocated bit-space.
    //
    // We allocate 21 bits for X, 21 bits for Z, and 22 bits for Y. This allows
    // coordinates in a massive range, roughly:
    // X/Z: [-1,048,576 to +1,048,575]
    // Y:   [-2,097,152 to +2,097,151]

    // Define masks for the number of bits allocated to each component.
    constexpr u64 X_BITS = 21;
    constexpr u64 Z_BITS = 21;
    // Y gets the remaining bits: 64 - 21 - 21 = 22
    constexpr u64 Y_BITS = 22;

    constexpr u64 X_MASK = (1ULL << X_BITS) - 1;
    constexpr u64 Y_MASK = (1ULL << Y_BITS) - 1;
    constexpr u64 Z_MASK = (1ULL << Z_BITS) - 1;

    // Cast signed integers to unsigned for correct bitwise operations.
    // The bit masks will handle negative numbers correctly via two's complement behavior.
    u64 x_packed = static_cast<u64>(coords.x) & X_MASK;
    u64 y_packed = static_cast<u64>(coords.y) & Y_MASK;
    u64 z_packed = static_cast<u64>(coords.z) & Z_MASK;

    // Pack the components into the 64-bit integer.
    // The order and shifts ensure no overlap.
    return (y_packed << (X_BITS + Z_BITS)) | (z_packed << X_BITS) | x_packed;
}

IVec3 Chunk::decode_id(ChunkID id) {
    constexpr u64 X_BITS = 21;
    constexpr u64 Z_BITS = 21;
    constexpr u64 Y_BITS = 22;
    constexpr u64 X_MASK = (1ULL << X_BITS) - 1;
    constexpr u64 Z_MASK = (1ULL << Z_BITS) - 1;
    constexpr u64 Y_MASK = (1ULL << Y_BITS) - 1;
    const auto sign_extend = [](u64 value, u64 bits) -> i32 {
        const u64 sign = 1ULL << (bits - 1u);
        return static_cast<i32>(static_cast<i64>((value ^ sign) - sign));
    };
    return IVec3(sign_extend(id & X_MASK, X_BITS),
                 sign_extend((id >> (X_BITS + Z_BITS)) & Y_MASK, Y_BITS),
                 sign_extend((id >> X_BITS) & Z_MASK, Z_BITS));
}

} // namespace Luminumbra
