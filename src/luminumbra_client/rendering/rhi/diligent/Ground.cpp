#include "FullscreenDevice.h"
#include "luminumbra_common/world/Chunk.h"

#include <cstddef>
#include <utility>

// Meshes of the ground and the water, which change while the player moves.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

const VertexLayout& ground_layout() {
    static const VertexLayout layout{
        {{0, 0, 3, VT_FLOAT32, false, offsetof(VoxelVertex, position)},
         {1, 0, 3, VT_FLOAT32, false, offsetof(VoxelVertex, normal)},
         {2, 0, 1, VT_UINT32, false, offsetof(VoxelVertex, material_id)}},
        {{sizeof(VoxelVertex)}}};
    return layout;
}

RefCntAutoPtr<IBuffer> room(IRenderDevice& device, std::uint64_t bytes, BIND_FLAGS use) {
    BufferDesc desc;
    desc.Name = "Ground";
    desc.Size = bytes;
    desc.BindFlags = use;
    desc.Usage = USAGE_DEFAULT;
    RefCntAutoPtr<IBuffer> buffer;
    device.CreateBuffer(desc, nullptr, &buffer);
    return buffer;
}

bool inside(std::size_t first, std::size_t count, std::uint32_t capacity) {
    return count && first <= capacity && count <= capacity - first;
}
} // namespace

IBuffer* FullscreenDevice::vertex_buffer(GeometryHandle handle) const {
    const auto* mesh = lookup(geometry_, handle);
    return mesh && !mesh->vertices.empty() ? mesh->vertices[0].RawPtr() : nullptr;
}

IBuffer* FullscreenDevice::index_buffer(GeometryHandle handle) const {
    const auto* mesh = lookup(geometry_, handle);
    return mesh ? mesh->indices.RawPtr() : nullptr;
}

bool FullscreenDevice::keep_ground(GeometryHandle mesh,
                                   std::uint32_t vertices,
                                   std::uint32_t indices) {
    if (!mesh || !vertices || !indices)
        return false;
    Geometry geometry{mesh, ground_layout(), {}, {}, indices};
    auto& device = device_.device();
    geometry.vertices.push_back(
        room(device, std::uint64_t{vertices} * sizeof(VoxelVertex), BIND_VERTEX_BUFFER));
    geometry.indices =
        room(device, std::uint64_t{indices} * sizeof(std::uint32_t), BIND_INDEX_BUFFER);
    if (!geometry.vertices[0] || !geometry.indices)
        return false;
    geometry.vertex_count = vertices;
    geometry.highest = vertices - 1; // Nobody has looked at the indices, so expect the worst.
    store(geometry_, std::move(geometry));
    return true;
}

bool FullscreenDevice::fill_ground(GeometryHandle handle,
                                   std::uint32_t first_vertex,
                                   std::span<const VoxelVertex> vertices,
                                   std::uint32_t first_index,
                                   std::span<const std::uint32_t> indices) {
    const auto* mesh = lookup(geometry_, handle);
    if (!mesh || !mesh->indices || mesh->indices->GetDesc().Usage != USAGE_DEFAULT ||
        !inside(first_vertex, vertices.size(), mesh->vertex_count) ||
        !inside(first_index, indices.size(), mesh->count))
        return false;
    auto& context = device_.context();
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    // Back to the state for draws each time. Without that step a second write to the same
    // place would have no barrier between it and the first.
    const auto write = [&](IBuffer& to, std::size_t offset, auto data, RESOURCE_STATE after) {
        context.UpdateBuffer(
            &to, offset, data.size_bytes(), data.data(), RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
        const StateTransitionDesc barrier{
            &to, RESOURCE_STATE_UNKNOWN, after, STATE_TRANSITION_FLAG_UPDATE_STATE};
        context.TransitionResourceStates(1, &barrier);
    };
    write(*mesh->vertices[0],
          first_vertex * sizeof(VoxelVertex),
          vertices,
          RESOURCE_STATE_VERTEX_BUFFER);
    write(
        *mesh->indices, first_index * sizeof(std::uint32_t), indices, RESOURCE_STATE_INDEX_BUFFER);
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
