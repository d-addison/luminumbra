#include "ChunkGeometryPool.h"

namespace Luminumbra::Rendering {

u32 ChunkGeometryPool::update(u32 index,
                              const VoxelVertex* vertices,
                              u32 vertex_count,
                              const u32* indices,
                              u32 index_count,
                              const char* label_seed) {
    if (index == kInvalid)
        return allocate(vertices, vertex_count, indices, index_count, label_seed);
    return update(
        allocation_handle(index), vertices, vertex_count, indices, index_count, label_seed);
}

void ChunkGeometryPool::free(u32 index) {
    free(allocation_handle(index));
}

} // namespace Luminumbra::Rendering
