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

// Back to the state for draws each time. Without that step a second write to the same
// place would have no barrier between it and the first.
void replace(IDeviceContext& context,
             IBuffer& to,
             std::size_t offset,
             std::span<const std::byte> data,
             RESOURCE_STATE after) {
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    context.UpdateBuffer(
        &to, offset, data.size(), data.data(), RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    const StateTransitionDesc barrier{
        &to, RESOURCE_STATE_UNKNOWN, after, STATE_TRANSITION_FLAG_UPDATE_STATE};
    context.TransitionResourceStates(1, &barrier);
}
} // namespace

Diligent::IBuffer* FullscreenDevice::vertex_buffer(GeometryHandle handle) const {
    const auto* mesh = lookup(geometry_, handle);
    return mesh && !mesh->vertices.empty() ? mesh->vertices[0].RawPtr() : nullptr;
}

Diligent::IBuffer* FullscreenDevice::index_buffer(GeometryHandle handle) const {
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
    replace(context,
            *mesh->vertices[0],
            first_vertex * sizeof(VoxelVertex),
            std::as_bytes(vertices),
            RESOURCE_STATE_VERTEX_BUFFER);
    replace(context,
            *mesh->indices,
            first_index * sizeof(std::uint32_t),
            std::as_bytes(indices),
            RESOURCE_STATE_INDEX_BUFFER);
    return true;
}

bool FullscreenDevice::keep_lit_mesh(GeometryHandle mesh, std::span<const float> corners) {
    constexpr std::uint32_t floats = 6;
    if (!mesh || corners.empty() || corners.size() % (3 * floats))
        return false;
    const VertexLayout layout{{{0, 0, 3}, {1, 0, 3, VT_FLOAT32, false, 3 * sizeof(float)}},
                              {{floats * sizeof(float)}}};
    Geometry geometry{mesh, layout, {}, {}, static_cast<std::uint32_t>(corners.size() / floats)};
    geometry.vertex_count = geometry.count;
    geometry.vertices.push_back(room(device_.device(), corners.size_bytes(), BIND_VERTEX_BUFFER));
    if (!geometry.vertices[0])
        return false;
    store(geometry_, std::move(geometry));
    return change_mesh(mesh, 0, corners);
}

bool FullscreenDevice::change_mesh(GeometryHandle handle,
                                   std::size_t first_float,
                                   std::span<const float> corners) {
    const auto* mesh = lookup(geometry_, handle);
    if (!mesh || mesh->indices || mesh->vertices.size() != 1 || corners.empty())
        return false;
    const auto& desc = mesh->vertices[0]->GetDesc();
    const auto floats = desc.Size / sizeof(float);
    if (desc.Usage != USAGE_DEFAULT || (desc.BindFlags & BIND_UNORDERED_ACCESS) ||
        first_float > floats || corners.size() > floats - first_float)
        return false;
    replace(device_.context(),
            *mesh->vertices[0],
            first_float * sizeof(float),
            std::as_bytes(corners),
            RESOURCE_STATE_VERTEX_BUFFER);
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
