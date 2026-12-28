#include "../../DiagnosticReadback.h"
#include "../../GBuffer.h"
#include "../../PerfLeverEnvironment.h"
#include "../../StaticCasters.h"
#include "../GlassDraw.h"
#include "../StaticStore.h"
#include "FullscreenDevice.h"
#include "StaticImages.h"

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
    void swap_handles(TextureObject& other) {
        std::swap(image, other.image);
    }
};
struct LibraryObject : Scenes::LibraryEntry {
    RefCntAutoPtr<ITexture> base, data;
    bool empty() const {
        return !base;
    }
    void swap_handles(LibraryObject& other) {
        std::swap(base, other.base);
        std::swap(data, other.data);
    }
};
struct SamplerObject : Scenes::Residency {
    RefCntAutoPtr<ISampler> sampler;
    void swap_handles(SamplerObject& other) {
        std::swap(sampler, other.sampler);
    }
};
struct VulkanObjects {
    using Mesh = MeshObject;
    using Texture = TextureObject;
    using Library = LibraryObject;
    using Sampler = SamplerObject;

    DeviceVk& device;
    void upload_mesh(Mesh& result) const;
    void upload_texture(Texture& result) const;
    void upload_texture(Library& result) const;
    void upload_sampler(Sampler& target, const StaticSampler& source, float bias) const {
        device.device().CreateSampler(static_sampler(source, bias), &target.sampler);
        Scenes::Require(target.sampler, "Static sampler allocation failed");
    }
};

RefCntAutoPtr<ITexture>
make_image(IRenderDevice& device, const StaticTexture& source, unsigned first) {
    auto image = static_image(device, source, first);
    Scenes::Require(image, "Static texture GPU allocation/upload failed");
    return image;
}

// Square layers with every smaller level.
RefCntAutoPtr<ITexture> make_layers(DeviceVk& device,
                                    std::uint32_t edge,
                                    TEXTURE_FORMAT format,
                                    std::uint32_t layers,
                                    std::span<const std::uint8_t> pixels,
                                    const StaticTextureArray* data_maps = nullptr,
                                    unsigned first = 0) {
    Diligent::TextureDesc desc;
    desc.Name = "Static scene library";
    desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
    desc.Width = desc.Height = edge;
    desc.ArraySize = layers;
    desc.MipLevels = static_cast<Uint32>(std::bit_width(edge));
    desc.Format = format;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    if (!data_maps) {
        desc.BindFlags |= BIND_RENDER_TARGET;
        desc.MiscFlags = MISC_TEXTURE_FLAG_GENERATE_MIPS;
    }
    RefCntAutoPtr<ITexture> image;
    device.device().CreateTexture(desc, nullptr, &image);
    Scenes::Require(image, "Static material library upload failed");
    if (data_maps) {
        Scenes::library_data(*data_maps, first, [&](auto layer, auto level, auto side, auto plane) {
            const TextureSubResData data{plane.data(), Uint64{4} * side};
            device.context().UpdateTexture(image,
                                           level,
                                           layer,
                                           Box{0, side, 0, side},
                                           data,
                                           RESOURCE_STATE_TRANSITION_MODE_TRANSITION,
                                           RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
        });
        return image;
    }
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

void VulkanObjects::upload_texture(TextureObject& result) const {
    result.image = make_image(device.device(), *result.source, result.first);
}
void VulkanObjects::upload_texture(LibraryObject& result) const {
    const auto& source = *result.source;
    const auto edge = source.edge >> result.first;
    std::vector<std::uint8_t> reduced;
    std::span<const std::uint8_t> pixels = source.base_srgb8_alpha8;
    if (result.first) {
        reduced = Scenes::reduced_colour(source, result.first);
        pixels = reduced;
    }
    result.base = make_layers(device, edge, TEX_FORMAT_RGBA8_UNORM_SRGB, source.entries, pixels);
    result.data = make_layers(
        device, edge, TEX_FORMAT_RGBA8_UNORM, 2 * source.entries, {}, &source, result.first);
}
void VulkanObjects::upload_mesh(MeshObject& result) const {
    const auto make = [&](const auto& records, BIND_FLAGS use) {
        const auto bytes = std::as_bytes(std::span(records));
        BufferDesc desc;
        desc.Name = "Static scene mesh";
        desc.Size = bytes.size();
        desc.BindFlags = use;
        desc.Usage = USAGE_IMMUTABLE;
        const BufferData data(bytes.data(), desc.Size);
        RefCntAutoPtr<IBuffer> buffer;
        device.device().CreateBuffer(desc, &data, &buffer);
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
    RefCntAutoPtr<ITexture> grain_tiles; // Made for the first close-up draw that needs it.
    Ref<ITextureView> grain_view;
    // A view carries its sampler, so one image can need several. They are made again
    // when an image or a sampler changes.
    std::map<std::pair<const ITexture*, const ISampler*>, Ref<ITextureView>> views;

    bool belongs_to(const decltype(StaticGlass::resources)& pass) const {
        return !owner.owner_before(pass) && !pass.owner_before(owner);
    }
    ITextureView* view(ITexture* image, ISampler* sampler) {
        const std::pair<const ITexture*, const ISampler*> key{image, sampler};
        if (const auto found = views.find(key); found != views.end())
            return found->second;
        TextureViewDesc desc;
        desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
        Ref<ITextureView> made;
        image->CreateView(desc, &made);
        Scenes::Require(made, "Static texture view allocation failed");
        made->SetSampler(sampler);
        return views.emplace(key, std::move(made)).first->second;
    }
    ITextureView* grain(DeviceVk& device) {
        if (!grain_view) {
            auto tiles = make_grain_tiles(device);
            RefCntAutoPtr<ISampler> sampler;
            device.device().CreateSampler(static_sampler({}, 0), &sampler);
            Scenes::Require(sampler, "Static sampler allocation failed");
            TextureViewDesc desc;
            desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
            Ref<ITextureView> made;
            tiles->CreateView(desc, &made);
            Scenes::Require(made, "Static texture view allocation failed");
            made->SetSampler(sampler);
            grain_tiles = std::move(tiles);
            grain_view = std::move(made);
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
};

// Keep the previous views alive until recording succeeds. Each view owns its
// image and sampler, so rejected views must retire with their replacements.
struct FullscreenDevice::StaticUploads : StaticSet::UploadTransaction {
    StaticSet& set;
    decltype(StaticSet::views) previous_views;
    bool invalidate = false;

    StaticUploads(StaticSet& owner, StaticPreparation input)
        : UploadTransaction(owner, input)
        , set(owner) {}

    void transfer(DeviceVk& device, bool reuse = false) {
        upload(VulkanObjects{device}, reuse);
        invalidate = changed || !textures.saved.empty() || !libraries.saved.empty() ||
                     !samplers.saved.empty();
        if (invalidate)
            previous_views.swap(set.views);
    }

    ~StaticUploads() {
        if (invalidate && !committed)
            previous_views.swap(set.views);
    }
};

FullscreenDevice::StaticSet& FullscreenDevice::static_set(StaticResources& resources) {
    std::erase_if(static_sets_, [](const auto& set) { return set->owner.expired(); });
    const auto owner = resources.identity();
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
    return **known;
}

void FullscreenDevice::prepare_static_casters(const StaticPreparation& batch) {
    StaticUploads uploads{static_set(batch.resources), batch};
    uploads.prepare();
    uploads.transfer(device_);
    uploads.commit();
}

bool FullscreenDevice::plan_static(const StaticBatch& batch,
                                   Program& program,
                                   Steps& steps,
                                   StaticUploads& uploads) {
    auto& set = uploads.set;
    const auto& draws = batch.snapshot->draws;
    if (uploads.changed && batch.caller && batch.caller->replay)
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
    const bool replay = batch.caller && batch.caller->replay;
    uploads.prepare(replay);
    uploads.transfer(device_, replay || batch.prepared);

    Views empty;
    if (!empty_views(program, empty))
        return false;
    Scenes::view_parameters(batch);
    const bool reuse = PerformanceLevers().Enabled(PerfLever::DrawSubmissionReuse);
    const StaticMaterial* previous = nullptr;
    bool grain_bound = false;
    Views previous_views;
    for (std::size_t i = 0; i < draws.size(); ++i) {
        const auto& draw = draws[i];
        const auto& item = set.prepared[i];
        if (draw.shadow_only || draw.material->alpha_mode == StaticAlphaMode::Blend)
            continue;
        if (Scenes::culled(batch, draw, *item.mesh)) {
            ++batch.stats.culled;
            continue;
        }
        const auto& eye = batch.view.eye();
        const auto grain = SelectStaticGrain(draw, item.grain, item.mesh->metres_per_uv, eye);
        Scenes::grain_parameters(batch.program, grain);
        const bool same_material = previous == draw.material.get();
        Scenes::draw_parameters(batch.program,
                                draw,
                                item,
                                SelectStaticFinish(draw, eye),
                                batch.caller ? batch.caller->world_tick : 0,
                                same_material);
        Views per_draw;
        auto& views = reuse ? previous_views : per_draw;
        // Grain can cross its distance cutoff between two placements of the same part.
        if (!same_material || grain_bound != (grain.layer >= 0)) {
            views = empty;
            grain_bound = grain.layer >= 0;
            if (grain_bound) {
                give(program, views, "u_grain", set.grain(device_));
            }
            if (item.library) {
                auto* sampler = item.library_sampler->sampler.RawPtr();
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
            if (auto* probe = PerfLeverProbe::current) {
                ++probe->vulkan_material_view_builds;
            }
            if (reuse) {
                previous = draw.material.get();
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
    return true;
}

bool FullscreenDevice::draw_static(const StaticBatch& batch) {
    auto* program = lookup(programs_, batch.program);
    if (!program)
        return refuse("the static scene program is not registered");
    if (!batch.snapshot || batch.snapshot->draws.size() > 65536)
        return refuse("there is no static scene to draw, or it is too large");
    const auto kept = program->values;
    try {
        const auto pool = Scenes::pool_of(batch);
        auto& set = static_set(batch.resources);
        StaticUploads uploads{set,
                              {batch.resources, batch.view, batch.snapshot, pool, batch.stats}};
        if (!run(*program,
                 [&](Steps& steps) { return plan_static(batch, *program, steps, uploads); }))
            return false;
        uploads.commit();
        if (!set.blended.empty())
            batch.stats.glass = {batch.resources.identity(),
                                 batch.snapshot,
                                 set.blended.size(),
                                 set.blended_indices};
        return true;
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

// Shadow submission only reads prepared meshes and cutouts.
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
        if (draw.shadow_only)
            continue;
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
