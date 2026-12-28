#include "../AtlasBake.h"
#include "../../ImpostorBake.h"
#include "../../Mesh.h"
#include "../../RenderResourceRegistry.h"
#include "FullscreenDevice.h"

#include <algorithm>
#include <cstddef>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr float nothing[] = {0, 0, 0, 0};

const VertexLayout& part_layout() {
    static const VertexLayout layout{{{0, 0, 3, VT_FLOAT32, false, offsetof(Vertex, pos)},
                                      {1, 0, 3, VT_FLOAT32, false, offsetof(Vertex, norm)},
                                      {2, 0, 2, VT_FLOAT32, false, offsetof(Vertex, uv)}},
                                     {{sizeof(Vertex)}}};
    return layout;
}

int layers(const ITexture* image, bool color) {
    if (!image)
        return 0;
    const auto& desc = image->GetDesc();
    const bool readable =
        desc.Format == TEX_FORMAT_RGBA8_UNORM || desc.Format == TEX_FORMAT_BC7_UNORM ||
        (color &&
         (desc.Format == TEX_FORMAT_RGBA8_UNORM_SRGB || desc.Format == TEX_FORMAT_BC7_UNORM_SRGB));
    return desc.Type == RESOURCE_DIM_TEX_2D_ARRAY && readable ? static_cast<int>(desc.ArraySize)
                                                              : 0;
}

struct AtlasImages final : BakedAtlas::Images {
    AtlasImages(DeviceVk& device,
                PassStorage& storage,
                RefCntAutoPtr<ITexture> albedo,
                RefCntAutoPtr<ITexture> normal)
        : device(device)
        , storage(storage)
        , albedo(std::move(albedo))
        , normal(std::move(normal)) {}

    bool read_normal_rgb(std::span<u8> pixels, bool include_alpha) const override {
        const auto side = static_cast<int>(normal->GetDesc().Width);
        const std::size_t channels = include_alpha ? 4 : 3;
        const auto count = ImpostorRgbaBytes(side, side, 1) / 4;
        if (pixels.size() != count * channels)
            return false;
        const auto rgba = device.read(*normal, 4);
        if (rgba.size() != count * 4)
            return false;
        for (std::size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = std::to_integer<u8>(rgba[i / channels * 4 + i % channels]);
        return true;
    }
    void release_to(ImpostorAtlasTextures& result) override {
        result.albedoImage = storage.adopt(*albedo);
        result.normalImage = storage.adopt(*normal);
        result.imageSide = albedo->GetDesc().Width;
        result.imagePacked = false;
    }

    DeviceVk& device;
    PassStorage& storage;
    RefCntAutoPtr<ITexture> albedo, normal;
};
} // namespace

bool FullscreenDevice::atlas_steps(const AtlasBake& bake,
                                   Diligent::ITexture* albedo,
                                   Diligent::ITexture* normal,
                                   Diligent::ITexture* depth,
                                   Steps& steps) {
    // The first step clears the whole atlas and keeps what the others share.
    Step first;
    const auto side = static_cast<std::uint32_t>(bake.grid * bake.tile);
    std::array<Step, 3> parts;
    std::array<Views, 3> views;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = bake.parts[i];
        if (part.absent)
            continue;
        const auto& maps = part_maps(bake, part);
        const SampledTexture inputs[] = {
            {"uTex", maps.albedo, ViewDimension::Array2D},
            {"uNormals", maps.normal, ViewDimension::Array2D},
            {"uSurface", maps.surface, ViewDimension::Array2D},
        };
        if (!resolve_inputs(atlas_, inputs, views[i]))
            return false;
        auto& step = parts[i];
        step.outputs = {albedo, normal};
        step.depth = depth;
        step.extent = {static_cast<std::uint32_t>(bake.tile),
                       static_cast<std::uint32_t>(bake.tile)};
        step.state.layout = part_layout();
        step.state.depth_test = DepthTest::Greater;
        step.state.depth_write = true;
        step.count = static_cast<std::uint32_t>(part.indices.size());
        step.vertices = {own(first, std::as_bytes(part.vertices), BIND_VERTEX_BUFFER, "Tree part")};
        step.indices = own(first, std::as_bytes(part.indices), BIND_INDEX_BUFFER, "Tree part");
        if (!step.vertices[0] || !step.indices)
            return refuse("a tree part could not be uploaded");
    }
    first.outputs = {albedo, normal};
    first.depth = depth;
    first.extent = {side, side};
    first.clears = {nothing, nothing};
    first.clear_depth = true;
    steps.push_back(std::move(first));

    assign(atlas_, "uLeafLight", int{bake.leaf_light});
    for (std::size_t view = 0; view < bake.views.size(); ++view) {
        assign(atlas_, "uMVP", bake.views[view]);
        const auto column =
            static_cast<std::uint32_t>(view) % static_cast<std::uint32_t>(bake.grid);
        const auto row = static_cast<std::uint32_t>(view) / static_cast<std::uint32_t>(bake.grid);
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& part = bake.parts[i];
            if (part.absent)
                continue;
            assign(atlas_, "uTransmitted", part.transmitted_light);
            assign(atlas_, "uLayer", part.layer);
            assign(atlas_, "uNormalLayer", part.normal_layer);
            assign(atlas_, "uAlphaTest", int{part.alpha_test});
            assign(atlas_, "uDoubleSided", int{part.double_sided});
            auto step = parts[i];
            step.left = column * step.extent.width;
            step.bottom = row * step.extent.height;
            if (!prepare(atlas_, views[i], std::move(step), steps))
                return false;
        }
    }
    return true;
}

BakedAtlas FullscreenDevice::bake_atlas(const AtlasBake& bake, std::string& error) {
    const auto fail = [&](std::string reason) {
        error = std::move(reason);
        refuse(error);
        return BakedAtlas();
    };
    std::array<AtlasLayers, 3> counts;
    for (std::size_t i = 0; i < counts.size(); ++i) {
        const auto& maps = part_maps(bake, bake.parts[i]);
        counts[i] = {layers(texture(maps.albedo), true),
                     layers(texture(maps.normal), false),
                     layers(texture(maps.surface), false)};
    }
    if (!can_bake(bake, counts))
        return fail("invalid impostor atlas input");
    if (!atlas_.fragment) {
        const auto [vertex, fragment] = atlas_shader();
        std::string problem;
        auto source = to_vulkan(vertex, fragment, problem);
        if (source)
            atlas_.source = std::move(*source);
        if (!source || !link(atlas_, problem))
            return fail("bake shader: " + problem);
    }
    const auto side = static_cast<std::uint32_t>(bake.grid * bake.tile);
    auto albedo = device_.create_target("Tree atlas color", side, side, TEX_FORMAT_RGBA8_UNORM);
    auto normal = device_.create_target("Tree atlas normal", side, side, TEX_FORMAT_RGBA8_UNORM);
    if (!albedo || !normal)
        return fail("the atlas images could not be created");
    Diligent::TextureDesc desc;
    desc.Name = "Tree atlas depth";
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = desc.Height = side;
    desc.Format = TEX_FORMAT_D32_FLOAT;
    desc.BindFlags = BIND_DEPTH_STENCIL;
    Ref<ITexture> depth;
    device_.device().CreateTexture(desc, nullptr, &depth);
    if (!depth)
        return fail("the atlas depth image could not be created");
    Steps steps;
    if (!atlas_steps(bake, albedo, normal, depth, steps)) {
        error = refusal_;
        return {};
    }
    if (!record(steps)) {
        error = refusal_;
        return {};
    }
    const auto pixels = device_.read(*albedo, 4);
    if (pixels.size() != bake.rgba.size())
        return fail("the atlas could not be read back");
    std::ranges::transform(pixels, bake.rgba.begin(), std::to_integer<u8>);
    return BakedAtlas(
        std::make_unique<AtlasImages>(device_, storage_, std::move(albedo), std::move(normal)));
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
