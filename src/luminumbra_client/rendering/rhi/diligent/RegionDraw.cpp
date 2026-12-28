#include "FullscreenDevice.h"
#include "luminumbra_common/world/Chunk.h"

#include <algorithm>
#include <cstddef>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

struct Region final : RegionMesh {
    RefCntAutoPtr<IBuffer> vertices, indices;
    std::uint32_t count = 0;
};

RefCntAutoPtr<IBuffer>
fixed_buffer(IRenderDevice& device, std::span<const std::byte> bytes, BIND_FLAGS use) {
    BufferDesc desc;
    desc.Name = "Distant region";
    desc.Size = bytes.size();
    desc.BindFlags = use;
    desc.Usage = USAGE_IMMUTABLE;
    const BufferData data{bytes.data(), bytes.size()};
    RefCntAutoPtr<IBuffer> buffer;
    device.CreateBuffer(desc, &data, &buffer);
    return buffer;
}
} // namespace

std::unique_ptr<RegionMesh> FullscreenDevice::create_region(std::span<const VoxelVertex> vertices,
                                                            std::span<const u32> indices) {
    const auto outside = [&](u32 index) {
        return index >= vertices.size();
    };
    if (vertices.empty() || indices.empty() || std::ranges::any_of(indices, outside)) {
        refuse("a distant region has no triangles or an index outside its vertices");
        return nullptr;
    }
    auto region = std::make_unique<Region>();
    region->vertices = fixed_buffer(device_.device(), std::as_bytes(vertices), BIND_VERTEX_BUFFER);
    region->indices = fixed_buffer(device_.device(), std::as_bytes(indices), BIND_INDEX_BUFFER);
    region->count = static_cast<std::uint32_t>(indices.size());
    if (!region->vertices || !region->indices) {
        refuse("a distant region could not be uploaded");
        return nullptr;
    }
    return region;
}

bool FullscreenDevice::draw_region(const RegionMesh& mesh, u32 count) {
    const auto* region = dynamic_cast<const Region*>(&mesh);
    if (!region || !count || count > region->count)
        return refuse("the distant region is not one of this device or is too small");
    if (!terrain_)
        return refuse("no pass is drawing terrain");
    auto* program = lookup(programs_, terrain_->program);
    if (!program)
        return refuse("the terrain program is not registered");
    auto step = terrain_->step;
    step.state.layout = {
        .attributes = {{0, 0, 3, VT_FLOAT32, false, offsetof(VoxelVertex, position)},
                       {1, 0, 3, VT_FLOAT32, false, offsetof(VoxelVertex, normal)},
                       {2, 0, 1, VT_UINT32, false, offsetof(VoxelVertex, material_id)}},
        .slots = {{sizeof(VoxelVertex), false}}};
    step.vertices = {region->vertices};
    step.indices = region->indices;
    step.count = count;
    step.fill_attributes = true; // Like the near terrain.
    // glPolygonOffset(-2, -4) in FarRegionPass: near land wins where both exist.
    step.state.slope_bias = -2;
    step.state.depth_bias = -4;
    return run(*program, [&](Steps& steps) {
        return prepare(*program, terrain_->views, std::move(step), steps);
    });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
