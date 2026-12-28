#pragma once

#include "../FarWorldOwnership.h"
#include "../NearTerrainRefinement.h"
#include "../RenderInputs.h"
#include "../WaterMeshAudit.h"
#include "../passes/ChunkGeometryPool.h"
#include "DrawResources.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Rendering {

// The scheduler stamps liveness on these records. Terrain storage is charged
// once per pool block, while each water slot owns its two buffers.
struct ChunkRenderData {
    NearTerrainUploadState refinement;
    u32 element_count = 0;
    u32 mesh_version = 0;
    u32 vertex_capacity = 0;
    u32 index_capacity = 0;
    u32 frames_since_inactive = 0;
    u64 last_seen_frame = 0;
    // Only valid until the next mutation. Prepared draws capture the pool generation.
    static constexpr u32 kInvalidPoolHandle = ChunkGeometryPool::kInvalid;
    u32 pool_handle = kInvalidPoolHandle;
    int diagnostic_lod = -1; // LOD of the resident upload, including retained stale geometry.

    void SetPresentedTerrainUpload(FarWorldLiveUpload& upload,
                                   const ChunkGeometryPool& pool) const noexcept {
        upload.snapshot_version = mesh_version;
        upload.uploaded_version = mesh_version;
        upload.uploaded_indices = element_count;
        upload.valid_allocation = pool.valid_allocation(pool_handle, element_count);
    }
};

struct WaterRenderData {
    Rhi::GeometryHandle geometry;
    Rhi::BufferHandle vertices; // Empty on a device other than OpenGL, as are the indices.
    Rhi::BufferHandle indices;
    u32 element_count = 0;
    u32 mesh_version = 0;
    u32 vertex_capacity = 0;
    u32 index_capacity = 0;
    u32 frames_since_inactive = 0;
    u64 last_seen_frame = 0;
    // Only a validated Ladder upload certifies this exact mesh version.
    std::optional<u32> ladder_upload_version;
    // Sorted world Y cells of that upload, bounded by kFarWorldLiveCellLimit.
    std::vector<std::int32_t> water_surface_cells;
    std::optional<WaterMeshSummary> water_mesh_summary;

    bool LadderUploadValid() const noexcept {
        return geometry && ladder_upload_version == mesh_version;
    }

    // Retained water is the presented version until replacement adoption. Both
    // the draw list and far-water mask must consume this same certificate.
    bool PresentedLadderWaterEligible(bool enabled) const noexcept {
        return LadderWaterPassEligible(
            mesh_version, mesh_version, element_count, LadderUploadValid(), enabled);
    }
    void SetPresentedLadderWaterUpload(FarWorldLiveUpload& upload, bool enabled) const noexcept {
        SetLadderWaterUpload(upload, mesh_version, enabled);
    }

    void SetLadderWaterUpload(FarWorldLiveUpload& upload,
                              u32 snapshot_version,
                              bool pass_enabled) const noexcept {
        upload.water_snapshot_version = snapshot_version;
        upload.water_uploaded_version = mesh_version;
        upload.water_uploaded_indices = element_count;
        upload.water_surface_cells = water_surface_cells;
        upload.water_valid_allocation = LadderUploadValid();
        upload.water_pass_eligible = LadderWaterPassEligible(snapshot_version,
                                                             mesh_version,
                                                             element_count,
                                                             upload.water_valid_allocation,
                                                             pass_enabled);
    }
};

namespace Rhi {

struct ChunkMeshPayload {
    NearTerrainUploadState refinement;
    u32 mesh_version = 0;
    int diagnostic_lod = -1;
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    std::shared_ptr<const World::NearTerrainMeshSnapshot> near_terrain_snapshot;

    bool has_mesh() const {
        return !vertices.empty() && !indices.empty();
    }
};

// Context-thread owner. World swaps retain the shared quads and the terrain
// pool's pending retirements. Shutdown releases all storage before registry reset.
class SceneStorage {
public:
    explicit SceneStorage(RenderResourceRegistry& registry)
        : registry_(registry) {}
    ~SceneStorage();
    SceneStorage(const SceneStorage&) = delete;
    SceneStorage& operator=(const SceneStorage&) = delete;

    struct SlotStats {
        std::size_t& created;
        std::size_t& grown;
        std::size_t& reused;
        std::size_t& failures;
    };

    [[nodiscard]] bool init_screen_quad();
    GeometryHandle screen() const {
        return screen_.geometry;
    }
    GeometryHandle glass() const {
        return glass_.geometry;
    }
    FullscreenInputs fullscreen() const;
    void populate_fullscreen(RenderContext&) const;

    [[nodiscard]] bool upload_chunk_mesh(ChunkID id, const ChunkMeshPayload&, SlotStats);
    void upload_water_mesh(
        ChunkID id, IVec3 coords, const ChunkMeshPayload&, bool ladder, bool audit, SlotStats);
    // Returns whether a shadow-casting allocation was retired.
    [[nodiscard]] bool unload_chunk(ChunkID id);
    void unload_water(ChunkID id);
    // Covers presented geometry, index counts and Ladder certificates on both devices.
    u64 water_revision() const noexcept {
        return water_revision_;
    }
    void clear();
    void destroy();

    std::unordered_map<ChunkID, ChunkRenderData> chunks;
    std::unordered_map<ChunkID, WaterRenderData> water;
    ChunkGeometryPool pool;
    std::span<const ChunkRenderData> free_chunks() const {
        return free_chunks_;
    }
    std::span<const WaterRenderData> free_water() const {
        return free_water_;
    }

private:
    void delete_water_slot(WaterRenderData&);
    void recycle_water(WaterRenderData);
    void clear_records();

    RenderResourceRegistry& registry_;
    u64 water_revision_ = 0;
    PositionMesh screen_, glass_;
    std::vector<ChunkRenderData> free_chunks_;
    std::vector<WaterRenderData> free_water_;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
