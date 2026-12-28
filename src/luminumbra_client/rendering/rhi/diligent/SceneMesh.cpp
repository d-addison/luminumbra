#include "../../Mesh.h"
#include "../PlantDraw.h"
#include "../SceneDraw.h"
#include "FullscreenDevice.h"
#include "StaticImages.h"

#include <algorithm>
#include <bit>
#include <cstddef>

// The meshes that the scene itself owns: props, bodies, plants, and draws without vertices.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;
using luminumbra::animation::MorphDelta;

// The locations are those of the OpenGL vertex arrays.
VertexLayout scene_layout(bool skinned) {
    VertexLayout layout{
        {{0, 0, 3, VT_FLOAT32, false, offsetof(Vertex, pos)},
         {1, 0, 3, VT_FLOAT32, false, offsetof(Vertex, norm)},
         {2, 0, 2, VT_FLOAT32, false, offsetof(Vertex, uv)}},
        {{static_cast<std::uint32_t>(skinned ? sizeof(SkinnedVertex) : sizeof(Vertex))}}};
    if (skinned) {
        layout.attributes.push_back({3, 0, 4, VT_UINT8, false, offsetof(SkinnedVertex, joints)});
        layout.attributes.push_back({4, 0, 4, VT_UINT8, true, offsetof(SkinnedVertex, weights)});
    }
    return layout;
}

const VertexLayout& plant_layout() {
    static const VertexLayout layout{{{0, 0, 3, VT_FLOAT32, false, offsetof(PlantVertex, pos)},
                                      {1, 0, 3, VT_FLOAT32, false, offsetof(PlantVertex, normal)},
                                      {2, 0, 2, VT_FLOAT32, false, offsetof(PlantVertex, uv)},
                                      {3, 0, 3, VT_FLOAT32, false, offsetof(PlantVertex, color)}},
                                     {{sizeof(PlantVertex)}}};
    return layout;
}
} // namespace

TextureHandle FullscreenDevice::keep_map(const StaticTextureBinding& map) {
    const auto& mips = map.texture->mips;
    const auto size = std::max(mips.front().width, mips.front().height);
    if (mips.size() > static_cast<std::size_t>(std::bit_width(size)))
        return {};
    auto& device = device_.device();
    const auto image = static_image(device, *map.texture, 0);
    Ref<ISampler> sampler;
    device.CreateSampler(static_sampler(map.sampler, 0), &sampler);
    if (!image || !sampler)
        return {};
    const auto handle = handles_.insert<ResourceKind::Texture>(1, ViewDimension::Image2D);
    images_.bind(handle, *image, sampler);
    return handle;
}

bool FullscreenDevice::keep_scene_mesh(GeometryHandle handle, const SceneMesh& mesh) {
    if (mesh.data.empty())
        return bind_generated(handle, mesh.vertices);
    auto layout = scene_layout(mesh.skinned);
    std::vector<std::span<const std::byte>> buffers{mesh.data};
    if (!mesh.wind.empty()) {
        layout.attributes.push_back({8, 1, 4, VT_UINT8, true, 0});
        layout.slots.push_back({sizeof(mesh.wind[0])});
        buffers.push_back(std::as_bytes(mesh.wind));
    }
    for (std::uint32_t target = 0; target < mesh.morph.size() / mesh.vertices; ++target) {
        const auto slot = static_cast<std::uint32_t>(layout.slots.size());
        layout.attributes.push_back(
            {5 + target, slot, 3, VT_FLOAT32, false, offsetof(MorphDelta, position)});
        layout.attributes.push_back(
            {9 + target, slot, 3, VT_FLOAT32, false, offsetof(MorphDelta, normal)});
        layout.slots.push_back({sizeof(MorphDelta)});
        buffers.push_back(
            std::as_bytes(mesh.morph.subspan(std::size_t{target} * mesh.vertices, mesh.vertices)));
    }
    if (!bind_mesh(handle, std::move(layout), buffers, mesh.indices))
        return false;
    auto& kept = *lookup(geometry_, handle);
    kept.owns_maps = true;
    if (mesh.base)
        kept.base = keep_map(*mesh.base);
    if (mesh.emission)
        kept.emission = keep_map(*mesh.emission);
    if ((!mesh.base || kept.base) && (!mesh.emission || kept.emission))
        return true;
    drop_mesh(handle);
    return false;
}

bool FullscreenDevice::keep_plants(GeometryHandle handle,
                                   Diligent::IBuffer& vertices,
                                   std::uint32_t vertex_count,
                                   std::span<const std::uint32_t> indices) {
    if (!vertex_count || indices.empty() ||
        vertices.GetDesc().Size / sizeof(PlantVertex) < vertex_count)
        return false;
    const auto [lowest, highest] = std::ranges::minmax(indices);
    if (highest >= vertex_count)
        return false;
    BufferDesc desc;
    desc.Name = "Plant indices";
    desc.Size = indices.size_bytes();
    desc.BindFlags = BIND_INDEX_BUFFER;
    desc.Usage = USAGE_IMMUTABLE;
    const BufferData data{indices.data(), desc.Size};
    Geometry geometry{handle, plant_layout(), {}, {}, static_cast<std::uint32_t>(indices.size())};
    device_.device().CreateBuffer(desc, &data, &geometry.indices);
    if (!geometry.indices)
        return false;
    geometry.vertices.emplace_back(&vertices);
    geometry.vertex_count = vertex_count;
    geometry.lowest = lowest;
    geometry.highest = highest;
    store(geometry_, std::move(geometry));
    return true;
}

void FullscreenDevice::drop_mesh(GeometryHandle handle) {
    if (const auto* mesh = lookup(geometry_, handle); mesh && mesh->owns_maps)
        for (const auto image : {mesh->base, mesh->emission})
            if (image) {
                handles_.retire(image);
                images_.erase(image);
            }
    const auto same = [&](const auto& known) {
        return known.handle == handle;
    };
    std::erase_if(geometry_, same);
    std::erase_if(particles_, same);
    std::erase_if(foliage_, same);
}

void FullscreenDevice::drop_commands(BufferHandle handle) {
    std::erase_if(commands_, [&](const Commands& known) { return known.handle == handle; });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
