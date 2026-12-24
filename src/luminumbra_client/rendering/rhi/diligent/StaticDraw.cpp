#include "../../DiagnosticReadback.h"
#include "../../GBuffer.h"
#include "../../StaticCasters.h"
#include "../GlassDraw.h"
#include "../StaticStore.h"
#include "FullscreenDevice.h"

#include "GraphicsAccessories.hpp"
#include "Sampler.h"
#include "TextureView.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <span>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;
namespace Scenes = StaticScenes;

struct MeshObject : Scenes::MeshEntry {
    RefCntAutoPtr<IBuffer> vertices, wear, wind, indices;
};
struct TextureObject : Scenes::TextureEntry {
    RefCntAutoPtr<ITexture> image;
    bool empty() const {
        return !image;
    }
    void swap_images(TextureObject& other) {
        std::swap(image, other.image);
    }
};
struct LibraryObject : Scenes::LibraryEntry {
    RefCntAutoPtr<ITexture> base, data;
    bool empty() const {
        return !base;
    }
    void swap_images(LibraryObject& other) {
        std::swap(base, other.base);
        std::swap(data, other.data);
    }
};
struct SamplerObject : Scenes::Residency {
    RefCntAutoPtr<ISampler> sampler;
};
struct VulkanObjects {
    using Mesh = MeshObject;
    using Texture = TextureObject;
    using Library = LibraryObject;
    using Sampler = SamplerObject;
};

TEXTURE_ADDRESS_MODE address(std::uint32_t wrap) {
    return wrap == Scenes::wrap_repeat   ? TEXTURE_ADDRESS_WRAP
           : wrap == Scenes::wrap_mirror ? TEXTURE_ADDRESS_MIRROR
                                         : TEXTURE_ADDRESS_CLAMP;
}

SamplerDesc sampler_desc(const StaticSampler& source, float bias) {
    const auto linear_if = [](bool linear) {
        return linear ? FILTER_TYPE_LINEAR : FILTER_TYPE_POINT;
    };
    const auto smaller = source.min_filter;
    SamplerDesc desc;
    desc.Name = "Static scene";
    desc.MagFilter = linear_if(source.mag_filter == Scenes::filter_linear);
    desc.MinFilter = linear_if(smaller == Scenes::filter_linear ||
                               smaller == Scenes::filter_linear_mip_nearest ||
                               smaller == Scenes::filter_linear_mip_linear);
    desc.MipFilter = linear_if(smaller == Scenes::filter_nearest_mip_linear ||
                               smaller == Scenes::filter_linear_mip_linear);
    // The two plain filters read the first level only. A quarter of a level still lets
    // the driver tell a smaller image from a larger one, as the Vulkan specification
    // advises for this case.
    if (smaller == Scenes::filter_nearest || smaller == Scenes::filter_linear)
        desc.MaxLOD = .25f;
    desc.MipLODBias = bias;
    desc.AddressU = address(source.wrap_s);
    desc.AddressV = address(source.wrap_t);
    return desc;
}

TEXTURE_FORMAT image_format(const StaticTexture& texture) {
    const bool srgb = texture.encoding == StaticEncoding::Srgb;
    switch (texture.storage) {
        case StaticStorage::Rgba8:
            return srgb ? TEX_FORMAT_RGBA8_UNORM_SRGB : TEX_FORMAT_RGBA8_UNORM;
        case StaticStorage::Bc1:
            return TEX_FORMAT_BC1_UNORM_SRGB;
        case StaticStorage::Bc4:
            return TEX_FORMAT_BC4_UNORM;
        case StaticStorage::Bc5:
            return TEX_FORMAT_BC5_UNORM;
        case StaticStorage::Bc6h:
            return TEX_FORMAT_BC6H_UF16;
        case StaticStorage::Bc7:
            return srgb ? TEX_FORMAT_BC7_UNORM_SRGB : TEX_FORMAT_BC7_UNORM;
        case StaticStorage::Rgba16f:
            return TEX_FORMAT_RGBA16_FLOAT;
    }
    return TEX_FORMAT_UNKNOWN;
}

RefCntAutoPtr<ITexture>
make_image(IRenderDevice& device, const StaticTexture& source, unsigned first) {
    const auto& top = source.mips[first];
    Diligent::TextureDesc desc;
    desc.Name = "Static scene image";
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = top.width;
    desc.Height = top.height;
    desc.MipLevels = static_cast<Uint32>(source.mips.size() - first);
    desc.Format = image_format(source);
    desc.Usage = USAGE_IMMUTABLE;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    const auto& format = GetTextureFormatAttribs(desc.Format);
    std::vector<TextureSubResData> levels;
    for (const auto& mip : std::span(source.mips).subspan(first)) {
        const auto rows = (mip.height + format.BlockHeight - 1) / format.BlockHeight;
        levels.emplace_back(mip.rgba8.data(), mip.rgba8.size() / rows);
    }
    const TextureData data{levels.data(), desc.MipLevels};
    RefCntAutoPtr<ITexture> image;
    device.CreateTexture(desc, &data, &image);
    Scenes::Require(image, "Static texture GPU allocation/upload failed");
    return image;
}

// Square layers with every smaller level.
RefCntAutoPtr<ITexture> make_layers(DeviceVk& device,
                                    std::uint32_t edge,
                                    TEXTURE_FORMAT format,
                                    std::uint32_t layers,
                                    std::span<const std::uint8_t> pixels) {
    Diligent::TextureDesc desc;
    desc.Name = "Static scene library";
    desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
    desc.Width = desc.Height = edge;
    desc.ArraySize = layers;
    desc.MipLevels = static_cast<Uint32>(std::bit_width(edge));
    desc.Format = format;
    desc.BindFlags = BIND_SHADER_RESOURCE | BIND_RENDER_TARGET;
    desc.MiscFlags = MISC_TEXTURE_FLAG_GENERATE_MIPS;
    RefCntAutoPtr<ITexture> image;
    device.device().CreateTexture(desc, nullptr, &image);
    Scenes::Require(image, "Static material library upload failed");
    const std::size_t layer_bytes = std::size_t{4} * edge * edge;
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const TextureSubResData data{pixels.data() + layer * layer_bytes, Uint64{4} * edge};
        device.context().UpdateTexture(image,
                                       0,
                                       layer,
                                       Box{0, edge, 0, edge},
                                       data,
                                       RESOURCE_STATE_TRANSITION_MODE_TRANSITION,
                                       RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    }
    if (desc.MipLevels == 1)
        return image;
    TextureViewDesc view;
    view.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    view.Flags = TEXTURE_VIEW_FLAG_ALLOW_MIP_MAP_GENERATION;
    RefCntAutoPtr<ITextureView> all;
    image->CreateView(view, &all);
    Scenes::Require(all, "Static material library upload failed");
    device.context().GenerateMips(all);
    return image;
}

RefCntAutoPtr<ITexture> make_library(DeviceVk& device,
                                     const StaticTextureArray& source,
                                     unsigned first,
                                     TEXTURE_FORMAT format,
                                     std::uint32_t layers,
                                     std::span<const std::uint8_t> pixels) {
    std::vector<std::uint8_t> reduced;
    if (first) {
        reduced = Scenes::reduced_library(source, layers, first, pixels.data());
        pixels = reduced;
    }
    return make_layers(device, source.edge >> first, format, layers, pixels);
}

// The four close-up relief tiles, one array layer each.
RefCntAutoPtr<ITexture> make_grain_tiles(DeviceVk& device) {
    using namespace SurfaceStateModel;
    std::vector<std::uint8_t> pixels;
    for (std::size_t layer = 0; layer < kGrains.size(); ++layer) {
        const auto tile = GrainTile(static_cast<Grain>(layer));
        pixels.insert(pixels.end(), tile.begin(), tile.end());
    }
    return make_layers(device,
                       std::uint32_t{kGrainSide},
                       TEX_FORMAT_RGBA8_UNORM,
                       static_cast<std::uint32_t>(kGrains.size()),
                       pixels);
}

void upload(DeviceVk& device, TextureObject& result) {
    result.image = make_image(device.device(), *result.source, result.first);
}
void upload(DeviceVk& device, LibraryObject& result) {
    const auto& source = *result.source;
    const auto entries = static_cast<std::uint32_t>(source.entries);
    result.base = make_library(device,
                               source,
                               result.first,
                               TEX_FORMAT_RGBA8_UNORM_SRGB,
                               entries,
                               source.base_srgb8_alpha8);
    result.data = make_library(
        device, source, result.first, TEX_FORMAT_RGBA8_UNORM, 2 * entries, source.data_rgba8);
}
void upload(IRenderDevice& device, MeshObject& result) {
    const auto make = [&](const auto& records, BIND_FLAGS use) {
        const auto bytes = std::as_bytes(std::span(records));
        BufferDesc desc;
        desc.Name = "Static scene mesh";
        desc.Size = bytes.size();
        desc.BindFlags = use;
        desc.Usage = USAGE_IMMUTABLE;
        const BufferData data(bytes.data(), desc.Size);
        RefCntAutoPtr<IBuffer> buffer;
        device.CreateBuffer(desc, &data, &buffer);
        Scenes::Require(buffer, "Static mesh GPU allocation/upload failed");
        return buffer;
    };
    const auto& mesh = *result.source;
    result.vertices = make(mesh.vertices, BIND_VERTEX_BUFFER);
    result.has_wear = !mesh.wear.empty();
    if (result.has_wear)
        result.wear = make(mesh.wear, BIND_VERTEX_BUFFER);
    result.has_wind = !mesh.wind.empty();
    if (result.has_wind)
        result.wind = make(mesh.wind, BIND_VERTEX_BUFFER);
    // The last one marks the mesh as complete.
    result.indices = make(mesh.indices, BIND_INDEX_BUFFER);
}

VertexLayout mesh_layout(bool wear, bool wind) {
    VertexLayout layout;
    layout.attributes = {{0, 0, 3, VT_FLOAT32, false, 0},
                         {1, 0, 3, VT_FLOAT32, false, 12},
                         {2, 0, 2, VT_FLOAT32, false, 24}};
    layout.slots = {{sizeof(StaticVertex), false}};
    if (wear) {
        layout.attributes.push_back({3, 1, 4, VT_UINT8, true, 0});
        layout.slots.push_back({4, false});
    }
    if (wind) {
        const auto slot = static_cast<std::uint32_t>(layout.slots.size());
        layout.attributes.push_back({4, slot, 4, VT_UINT8, true, 0});
        layout.slots.push_back({4, false});
    }
    return layout;
}
} // namespace

struct FullscreenDevice::StaticSet : Scenes::Store<VulkanObjects> {
    decltype(StaticGlass::resources) owner;
    SamplerObject library_sampler;
    RefCntAutoPtr<ITexture> grain_tiles; // Made for the first close-up draw that needs it.
    Ref<ITextureView> grain_view;
    // A view carries its sampler, so one image can need several. They are made again
    // when an image or a sampler changes.
    std::map<std::pair<const ITexture*, const ISampler*>, Ref<ITextureView>> views;

    bool belongs_to(const decltype(StaticGlass::resources)& pass) const {
        return !owner.owner_before(pass) && !pass.owner_before(owner);
    }
    ITextureView* view(ITexture* image, ISampler* sampler) {
        auto& made = views[{image, sampler}];
        if (!made) {
            TextureViewDesc desc;
            desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
            image->CreateView(desc, &made);
            Scenes::Require(made, "Static texture view allocation failed");
            made->SetSampler(sampler);
        }
        return made;
    }
    ITextureView* grain(DeviceVk& device) {
        if (!grain_view) {
            if (!grain_tiles)
                grain_tiles = make_grain_tiles(device);
            RefCntAutoPtr<ISampler> sampler;
            device.device().CreateSampler(sampler_desc({}, 0), &sampler);
            Scenes::Require(sampler, "Static sampler allocation failed");
            TextureViewDesc desc;
            desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
            grain_tiles->CreateView(desc, &grain_view);
            Scenes::Require(grain_view, "Static texture view allocation failed");
            grain_view->SetSampler(sampler);
        }
        return grain_view;
    }
    // The mesh and the way it faces. The caller has set everything else.
    static void use_mesh(const StaticDraw& draw, const Prepared& prepared, Step& step) {
        auto& mesh = *prepared.mesh;
        step.state.layout = mesh_layout(mesh.has_wear, mesh.has_wind);
        step.vertices = {mesh.vertices};
        if (mesh.has_wear)
            step.vertices.push_back(mesh.wear);
        if (mesh.has_wind)
            step.vertices.push_back(mesh.wind);
        step.indices = mesh.indices;
        step.count = static_cast<std::uint32_t>(mesh.source->indices.size());
        step.state.cull = draw.material->double_sided ? Cull::None
                          : draw.reverse_front_face   ? Cull::BackMirrored
                                                      : Cull::Back;
        step.fill_attributes = true; // Most meshes have no wear and no wind.
    }
    void upload_images(DeviceVk& device, const StaticBatch& batch, bool changed) {
        const auto pool = Scenes::pool_of(batch);
        if ((batch.caller && batch.caller->replay) || !needs_plan(changed, pool))
            return;
        const auto uploaded = batch.stats.uploaded_textures;
        const auto next =
            exchange(batch, changed, pool, [&](auto& entry) { upload(device, entry); });
        if (changed || next.bias != residency.bias || uploaded != batch.stats.uploaded_textures) {
            views.clear();
            const auto make = [&](SamplerObject& entry, const StaticSampler& source) {
                entry.sampler.Release();
                device.device().CreateSampler(sampler_desc(source, float(next.bias)),
                                              &entry.sampler);
                Scenes::Require(entry.sampler, "Static sampler allocation failed");
            };
            for (auto& [key, entry] : samplers) {
                const auto [s, t, smaller, larger] = key;
                make(entry, {s, t, smaller, larger});
            }
            make(library_sampler, {});
        }
        residency = next;
    }
};

bool FullscreenDevice::plan_static(const StaticBatch& batch, Program& program, Steps& steps) {
    std::erase_if(static_sets_, [](const auto& set) { return set->owner.expired(); });
    const auto owner = batch.resources.identity();
    auto known =
        std::ranges::find_if(static_sets_, [&](const auto& set) { return set->belongs_to(owner); });
    if (known == static_sets_.end()) {
        auto created = std::make_shared<StaticSet>();
        created->owner = owner;
        StaticTexture white;
        white.mips = {{1, 1, {255, 255, 255, 255}}};
        created->white.image = make_image(device_.device(), white, 0);
        known = static_sets_.insert(static_sets_.end(), std::move(created));
    }
    auto& set = **known;
    const auto& draws = batch.snapshot->draws;
    const bool changed = set.generation.lock() != batch.snapshot;
    if (changed && batch.caller && batch.caller->replay)
        return refuse("a replay needs the images of the frame it repeats");

    Step base;
    const auto& target = batch.target;
    const auto& view = batch.view.description();
    const std::array outputs{target.position(),
                             target.normal(),
                             target.albedo(),
                             target.material(),
                             target.motion(),
                             target.authored()};
    const auto image = [&](TextureHandle handle) {
        auto* found = texture(handle);
        const bool fits =
            found && found->GetDesc().Width == view.width && found->GetDesc().Height == view.height;
        return fits ? found : nullptr;
    };
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        base.outputs[i] = image(outputs[i]);
        if (!base.outputs[i] ||
            std::count(base.outputs.begin(), base.outputs.end(), base.outputs[i]) != 1)
            return refuse("an image of the scene target is missing or not of the view's size");
    }
    base.depth = image(target.depth());
    if (!base.depth)
        return refuse("the depth of the scene target is missing or not of the view's size");
    base.extent = {view.width, view.height};
    base.state.depth_test = DepthTest::Greater;
    base.state.depth_write = true;

    // Every upload comes before the first draw. If one fails, the scene shown before
    // keeps its objects.
    StaticSet::UploadTransaction uploads{set, changed};
    if (changed) {
        set.prepare(draws);
        for (auto& item : set.prepared)
            if (!item.mesh->indices) {
                upload(device_.device(), *item.mesh);
                ++batch.stats.uploaded_meshes;
            }
    }
    set.upload_images(device_, batch, changed);

    Views empty;
    if (!empty_views(program, empty))
        return false;
    Scenes::view_parameters(batch);
    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        const auto& item = set.prepared[i];
        if (draw.material->alpha_mode == StaticAlphaMode::Blend)
            continue;
        if (Scenes::culled(batch, draw, *item.mesh)) {
            ++batch.stats.culled;
            continue;
        }
        const auto& eye = batch.view.eye();
        const auto grain = SelectStaticGrain(draw, item.grain, item.mesh->metres_per_uv, eye);
        Scenes::grain_parameters(batch.program, grain);
        Scenes::draw_parameters(batch.program,
                                draw,
                                item,
                                SelectStaticFinish(draw, eye),
                                batch.caller ? batch.caller->world_tick : 0);
        auto views = empty;
        if (grain.layer >= 0)
            give(program, views, "u_grain", set.grain(device_));
        if (item.library) {
            auto* sampler = set.library_sampler.sampler.RawPtr();
            give(program, views, "u_matlibBase", set.view(item.library->base, sampler));
            give(program, views, "u_matlibData", set.view(item.library->data, sampler));
        } else {
            for (std::size_t k = 0; k < Scenes::sampler_names.size(); ++k) {
                const auto& [map, sampler] = item.bindings[k];
                give(program,
                     views,
                     Scenes::sampler_names[k],
                     set.view(map->image, sampler->sampler));
            }
        }
        batch.write_identity(draw);
        auto step = base;
        StaticSet::use_mesh(draw, item, step);
        if (!prepare(program, views, std::move(step), steps))
            return false;
        ++batch.stats.draws;
        batch.stats.indices += draw.mesh->indices.size();
    }
    batch.stats.residency = set.residency;
    set.generation = batch.snapshot;
    uploads.committed = true;
    if (!set.blended.empty())
        batch.stats.glass = {owner, batch.snapshot, set.blended.size(), set.blended_indices};
    return true;
}

bool FullscreenDevice::draw_static(const StaticBatch& batch) {
    if (batch.diagnostic || GBufferDiagnosticCapture::Current())
        return refuse("diagnostic captures are only available on OpenGL");
    auto* program = lookup(programs_, batch.program);
    if (!program)
        return refuse("the static scene program is not registered");
    if (!batch.snapshot || batch.snapshot->draws.size() > 65536)
        return refuse("there is no static scene to draw, or it is too large");
    const auto kept = program->values;
    try {
        return run(*program, [&](Steps& steps) { return plan_static(batch, *program, steps); });
    } catch (const std::invalid_argument& error) {
        program->values = kept;
        return refuse(error.what());
    }
}

bool FullscreenDevice::plan_static_casters(const StaticCasterBatch& batch,
                                           Program& program,
                                           Steps& steps) {
    const auto owner = batch.resources.identity();
    const auto known =
        std::ranges::find_if(static_sets_, [&](const auto& set) { return set->belongs_to(owner); });
    const auto& group = batch.group;
    if (!group.mesh || !group.material || group.models.empty() ||
        group.material->alpha_mode == StaticAlphaMode::Blend)
        return refuse("the authored casters are not valid");
    if (known == static_sets_.end())
        return refuse("no authored scene was drawn yet");
    auto& set = **known;
    const auto found = set.meshes.find(group.mesh->identity);
    if (found == set.meshes.end() || !found->second.indices)
        return refuse("the mesh of the authored casters was not drawn yet");
    auto& mesh = found->second;
    const auto& material = *group.material;
    Step step;
    Views views;
    if (!caster_step(step) || !empty_views(program, views))
        return false;
    int alpha_test = 0;
    if (material.alpha_mode == StaticAlphaMode::Mask && !material.library &&
        material.textures[0].texture) {
        const auto& binding = material.textures[0];
        const auto& [wrap_s, wrap_t, smaller, larger] = binding.sampler;
        const auto image = set.textures.find(binding.texture->identity);
        const auto sampler = set.samplers.find({wrap_s, wrap_t, smaller, larger});
        if (image == set.textures.end() || image->second.empty() || sampler == set.samplers.end() ||
            !sampler->second.sampler)
            return refuse("the image of the authored casters was not drawn yet");
        alpha_test = 4;
        give(program, views, "u_cutout", set.view(image->second.image, sampler->second.sampler));
        set_uniform(batch.program, "u_cutoutUv", Scenes::uv_transform(binding));
        set_uniform(batch.program, "u_cutoutAlpha", Scenes::Value(material.base_color[3]));
        set_uniform(batch.program, "u_cutoutCutoff", Scenes::Value(material.alpha_cutoff));
    }
    set_uniform(batch.program, "u_alphaTest", alpha_test);
    set_uniform(batch.program, "u_albedoLayer", -1);
    set_uniform(batch.program, "u_windStrength", mesh.has_wind ? batch.wind : 0.0f);
    set_uniform(batch.program, "u_hasWind", int{mesh.has_wind});
    step.state.layout = {
        .attributes = {{0, 0, 3, VT_FLOAT32, false, offsetof(StaticVertex, position)},
                       {2, 0, 2, VT_FLOAT32, false, offsetof(StaticVertex, uv)}},
        .slots = {{sizeof(StaticVertex), false}, {sizeof(glm::mat4), true}}};
    for (std::uint32_t column = 0; column < 4; ++column)
        step.state.layout.attributes.push_back(
            {3 + column, 1, 4, VT_FLOAT32, false, column * std::uint32_t{sizeof(glm::vec4)}});
    step.vertices = {
        mesh.vertices,
        own(step, std::as_bytes(std::span(group.models)), BIND_VERTEX_BUFFER, "Authored casters")};
    if (!step.vertices.back())
        return refuse("the authored casters could not be uploaded");
    if (mesh.has_wind) {
        step.state.layout.attributes.push_back({8, 2, 4, VT_UINT8, true, 0});
        step.state.layout.slots.push_back({4, false});
        step.vertices.push_back(mesh.wind);
    }
    step.indices = mesh.indices;
    step.count = static_cast<std::uint32_t>(mesh.source->indices.size());
    step.instances = static_cast<std::uint32_t>(group.models.size());
    // Casters render back faces. A mirrored placement winds the other way.
    step.state.cull = material.double_sided || group.reversed ? Cull::None : Cull::Front;
    return prepare(program, views, std::move(step), steps);
}

// Only uses what the last static scene left here, like OpenGL.
bool FullscreenDevice::draw_static_casters(const StaticCasterBatch& batch) {
    auto* program = lookup(programs_, batch.program);
    if (!program)
        return refuse("the caster program is not registered");
    return run(*program, [&](Steps& steps) { return plan_static_casters(batch, *program, steps); });
}

// The scene was uploaded by its own draw earlier in the frame.
bool FullscreenDevice::plan_static_glass(
    const StaticGlass& glass, Program& program, const Views& views, Step& next, Steps& steps) {
    const auto snapshot = glass.snapshot.lock();
    const auto known = std::ranges::find_if(
        static_sets_, [&](const auto& set) { return set->belongs_to(glass.resources); });
    if (!snapshot || glass.resources.expired() || known == static_sets_.end() ||
        !glass.write_identity || (*known)->generation.lock() != snapshot ||
        (*known)->blended.size() != glass.draws || (*known)->blended_indices != glass.indices)
        return refuse("the static scene of this glass is not the one drawn last");
    auto& set = **known;
    set_uniform(program.handle, "u_mesh", 1);
    set_uniform(program.handle, "u_runtimeMesh", 0);
    set_uniform(program.handle, "u_lodFade", 0);
    for (const auto index : set.blended) {
        const auto& draw = snapshot->draws[index];
        const auto& item = set.prepared[index];
        Scenes::draw_parameters(program.handle, draw, item, {}, 0);
        auto maps = views;
        for (std::size_t k = 0; k < Scenes::glass_units.size(); ++k) {
            const auto unit = Scenes::glass_units[k];
            if (!unit || (unit > 2 && !draw.material->glass))
                continue;
            const auto& [map, sampler] = item.bindings[k];
            give(program,
                 maps,
                 Scenes::glass_sampler_names[k],
                 set.view(map->image, sampler->sampler));
        }
        glass.write_identity(draw);
        auto step = next;
        StaticSet::use_mesh(draw, item, step);
        if (!prepare(program, maps, std::move(step), steps))
            return false;
        next.clears = {};
    }
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
