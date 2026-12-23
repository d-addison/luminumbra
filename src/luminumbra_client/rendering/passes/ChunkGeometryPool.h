#pragma once

#include "../rhi/TerrainPool.h"
#include "luminumbra_common/world/Chunk.h"

namespace Luminumbra::Rendering {

// ChunkRenderData still keeps the current allocation index. Only kInvalid
// requests a first upload. Commands that outlive a lookup must retain the
// full allocation_handle(), including the geometry and upload generations.
class ChunkGeometryPool final : public Rhi::TerrainPool {
public:
    using TerrainPool::free;
    using TerrainPool::update;
    u32 update(u32 index,
               const VoxelVertex* vertices,
               u32 vertex_count,
               const u32* indices,
               u32 index_count,
               const char* label_seed);
    void free(u32 index);
};

} // namespace Luminumbra::Rendering
