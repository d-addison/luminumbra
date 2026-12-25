#include "../GBufferDraw.h"
#include "../../DiagnosticReadback.h"
#include "../../InstanceCulling.h"
#include "../../RenderResourceRegistry.h"
#include "../../StaticModelTex.h"
#include "../../passes/StaticDrawPass.h"
#include "../SceneDraw.h"
#include "FullscreenDevice.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "rendering/TreeAtlas.h"

#include "TextureView.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <glm/gtc/type_ptr.hpp>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr float nothing[] = {0, 0, 0, 0};
constexpr std::uint32_t wind_location = 8;

bool is_array(const ImageStore::Image* image) {
    return image && image->texture->GetDesc().Type == RESOURCE_DIM_TEX_2D_ARRAY;
}
bool holds_layer(const ImageStore::Image* image, int layer) {
    return layer < 0 ||
           (is_array(image) && static_cast<Uint32>(layer) < image->texture->GetDesc().ArraySize);
}

bool is_model_array(const ImageStore::Image* image, bool color) {
    if (!is_array(image))
        return false;
    const auto format = image->texture->GetDesc().Format;
    return format == TEX_FORMAT_RGBA8_UNORM || format == TEX_FORMAT_BC7_UNORM ||
           (!color && format == TEX_FORMAT_BC5_UNORM) ||
           (color &&
            (format == TEX_FORMAT_RGBA8_UNORM_SRGB || format == TEX_FORMAT_BC7_UNORM_SRGB));
}

bool has_wind(const VertexLayout& layout) {
    return std::ranges::find(layout.attributes,
                             wind_location,
                             &VertexLayout::Attribute::location) != layout.attributes.end();
}

bool inside(std::span<const IndexRange> ranges, u32 indices) {
    return std::ranges::all_of(ranges, [&](const IndexRange& range) {
        return std::uint64_t{range.first} + range.count <= indices;
    });
}

// Replaces what the mesh may carry at the same place.
void add(VertexLayout& layout, VertexLayout::Attribute attribute) {
    std::erase_if(layout.attributes, [&](const VertexLayout::Attribute& known) {
        return known.location == attribute.location;
    });
    layout.attributes.push_back(attribute);
}
void add_columns(VertexLayout& layout, std::uint32_t location, std::uint32_t slot) {
    for (std::uint32_t i = 0; i < 4; ++i)
        add(layout,
            {location + i, slot, 4, VT_FLOAT32, false, i * std::uint32_t{sizeof(glm::vec4)}});
}
void surface_attributes(VertexLayout& layout, std::uint32_t slot, std::size_t base) {
    const auto at = [&](std::size_t field) {
        return static_cast<std::uint32_t>(base + field);
    };
    add(layout, {7, slot, 3, VT_FLOAT32, false, at(offsetof(StaticInstanceSurface, tint))});
    add(layout, {9, slot, 3, VT_FLOAT32, false, at(offsetof(StaticInstanceSurface, variation))});
    constexpr auto story = offsetof(StaticInstanceSurface, story);
    constexpr auto marks = story + offsetof(Props::StoryState, damage);
    static_assert(marks + 4 <= sizeof(StaticInstanceSurface));
    add(layout, {10, slot, 4, VT_UINT8, true, at(story)});
    add(layout, {11, slot, 4, VT_UINT8, true, at(marks)});
}
} // namespace

bool FullscreenDevice::bind_palette_history(std::span<const std::byte> matrices) {
    if (matrices.empty() || matrices.size() % sizeof(glm::mat4))
        return false;
    palette_history_.assign(matrices.begin(), matrices.end());
    return true;
}

// The images of the scene as attachments, with the reversed depth test of every draw.
bool FullscreenDevice::gbuffer_step(const GBufferBegin& stage, Step& step) {
    if (!stage.target || stage.target != stage.resources.fbo("gbuffer_fbo"))
        return refuse("the scene target is not the current one");
    constexpr std::array keys{"gbuffer_position",
                              "gbuffer_normal",
                              "gbuffer_albedo",
                              "gbuffer_material",
                              "gbuffer_motion",
                              "gbuffer_authored"};
    const auto image = [&](const char* key) {
        auto* found = texture(stage.resources.texture(key));
        const bool fits = found && found->GetDesc().Width == stage.extent.width &&
                          found->GetDesc().Height == stage.extent.height;
        return fits ? found : nullptr;
    };
    for (std::size_t i = 0; i < (stage.authored ? keys.size() : keys.size() - 1); ++i)
        if (!(step.outputs[i] = image(keys[i])))
            return refuse("'" + std::string(keys[i]) + "' is not registered at this size");
    step.depth = image("gbuffer_depth");
    if (!step.depth)
        return refuse("'gbuffer_depth' is not registered at this size");
    step.extent = stage.extent;
    step.state.depth_test = DepthTest::Greater;
    step.state.depth_write = true;
    return true;
}

bool FullscreenDevice::gbuffer_views(const GBufferProgram& command,
                                     const Program& program,
                                     Views& views) {
    if (!empty_views(program, views))
        return false;
    const auto& samples = command.stage.samples;
    const auto sample = [&](const char* name, TextureHandle handle) {
        if (!handle)
            return true; // An untextured scene leaves it out and reads black.
        const auto* image = images_.find(handle);
        const auto* sampler = program.source.sampler(name);
        if (!image ||
            (sampler && is_array(image) != (sampler->dimension == ViewDimension::Array2D)))
            return refuse("sampled image '" + std::string(name) + "' is not registered");
        give(program, views, name, image->view);
        return true;
    };
    const auto either = [](TextureHandle first, TextureHandle second) {
        return first ? first : second;
    };
    if (!sample("u_materialLUT", samples.material) ||
        !sample("u_terrainTextures", samples.terrain) ||
        !sample("u_terrainNormals", samples.normals) ||
        !sample("u_skinnedTextures", either(samples.skin, samples.terrain)) ||
        !sample("u_terrainRoughness", either(samples.roughness, samples.terrain)))
        return false;
    return command.producer != GBufferProducer::Static ||
           (sample("u_staticNormals", either(command.models.normal, samples.normals)) &&
            sample("u_staticSurface", either(command.models.surface, samples.terrain)));
}

bool FullscreenDevice::begin_gbuffer(const GBufferBegin& command) {
    Step step;
    terrain_.reset();
    if (!gbuffer_step(command, step))
        return false;
    step.clears.fill(nothing);
    step.clear_depth = true;
    Steps steps;
    steps.push_back(std::move(step));
    return record(steps);
}

// Each draw names its program and images again, except terrain. The checks are made now
// because the pass acts on the answer.
bool FullscreenDevice::bind_gbuffer(const GBufferProgram& command) {
    terrain_.reset();
    const auto* program = lookup(programs_, command.program);
    if (!program)
        return refuse("the scene program is not registered");
    Step step;
    Views views;
    if (!gbuffer_step(command.stage, step) || !gbuffer_views(command, *program, views))
        return false;
    if (command.producer == GBufferProducer::Terrain) {
        step.state.cull = Cull::Back;
        keep_terrain(command.program, std::move(step), std::move(views));
    }
    name_program(command.program);
    refusal_.clear();
    return true;
}

bool FullscreenDevice::plan_instances(const InstanceDraw& draw, Program& program, Steps& steps) {
    const auto& batch = draw.batch;
    const auto& models = draw.pipeline.models;
    const auto& samples = draw.pipeline.stage.samples;
    const auto* model = draw.texture;
    const bool moving = !draw.previous_models.empty();
    const auto* mesh = lookup(geometry_, batch.geometry);
    if (draw.pipeline.producer != GBufferProducer::Static || !batch.streams ||
        (draw.split_ids && (draw.indirect || !draw.pipeline.diagnostic)) ||
        batch.matrices.size() != draw.surfaces.size() ||
        batch.matrices.empty() != (draw.indirect != nullptr) ||
        (moving && (draw.indirect || draw.previous_models.size() != batch.matrices.size())))
        return refuse("the instances do not match each other");
    if (!mesh || !mesh->indices || !batch.indices || mesh->count != batch.indices)
        return refuse("the mesh of the instances is not registered");
    Step step;
    Views views;
    if (!gbuffer_step(draw.pipeline.stage, step) || !gbuffer_views(draw.pipeline, program, views))
        return false;
    // A kit page replaces the shared arrays for its own draw.
    const auto page = model ? model->maps : std::array<TextureHandle, 3>{};
    const bool own_page = page[0] || page[1] || page[2];
    if (model) {
        const auto* albedo = images_.find(own_page ? page[0] : models.albedo);
        const auto* normal = images_.find(own_page        ? page[1]
                                          : models.normal ? models.normal
                                                          : samples.normals);
        const auto* surface = images_.find(own_page         ? page[2]
                                           : models.surface ? models.surface
                                                            : samples.terrain);
        if (!is_array(albedo) || !holds_layer(albedo, model->albedoLayer) ||
            !holds_layer(normal, model->normalLayer) || !holds_layer(surface, model->surfaceLayer))
            return refuse("a layer of the model textures does not exist");
        give(program, views, "u_skinnedTextures", albedo->view);
        if (own_page) {
            if (!is_model_array(albedo, true) || !is_model_array(normal, false) ||
                !is_model_array(surface, false))
                return refuse("a page of a kit has an unsupported format");
            give(program, views, "u_staticNormals", normal->view);
            give(program, views, "u_staticSurface", surface->view);
        }
    }
    const auto set = [&](std::string_view name, const UniformWrite& value) {
        set_uniform(program.handle, name, value);
    };
    set("u_materialId", draw.material);
    set("u_leafLight", model && own_page ? model->leafLight : glm::vec4(1, 1, 1, 0));
    set("u_skinnedAlbedoLayer", model ? model->albedoLayer : -1);
    set("u_skinnedNormalLayer", model ? model->normalLayer : -1);
    set("u_alphaTest", draw.alpha_test);
    set("u_staticNormalsBound", int{model != nullptr});
    set("u_staticSurfaceLayer", model ? model->surfaceLayer : -1);
    set("u_staticDoubleSided", int{model && model->doubleSided && model->flipBackNormals});
    if (model)
        set("u_staticMetallicFactor", model->metallicFactor);
    set("u_windStrength", draw.wind);
    set("u_hasWind", int{has_wind(mesh->layout)});
    set("u_forceFlat", int{draw.flat});
    set("u_leafSurface", int{draw.leaf_surface});
    const auto& material = draw.compiled_material;
    const auto* base = images_.find(mesh->base);
    const auto* emission = images_.find(mesh->emission);
    const int flags = (material != Authoring::LMeshMaterial{} ? 1 : 0) |
                      (material.alpha_mode == Authoring::LMeshAlphaMode::Mask ? 2 : 0) |
                      (base ? 4 : 0) | (emission ? 8 : 0);
    set("u_kitFlags", flags);
    if (flags) {
        set("u_kitBaseFactor", glm::make_vec4(material.base_color.data()));
        set("u_kitEmission",
            glm::vec4(glm::make_vec3(material.emissive.data()), material.emission_intensity));
        set("u_kitCutoff", material.alpha_cutoff);
        if (base)
            give(program, views, "u_kitBase", base->view);
        if (emission)
            give(program, views, "u_kitMask", emission->view);
    }
    set("u_hasPreviousModel", int{moving});

    use(*mesh, step);
    step.state.cull = draw.cull ? Cull::Back : Cull::None;
    // A mesh without wind, or one that stands still, leaves attributes out.
    step.fill_attributes = true;
    if (draw.indirect)
        return plan_indirect(draw, std::move(step), steps, program, views);
    const auto first = static_cast<std::uint32_t>(step.state.layout.slots.size());
    auto& layout = step.state.layout;
    layout.slots.push_back({sizeof(Mat4), true});
    add_columns(layout, 3, first);
    layout.slots.push_back({sizeof(StaticInstanceSurface), true});
    surface_attributes(layout, first + 1, 0);
    if (moving) {
        layout.slots.push_back({sizeof(Mat4), true});
        add_columns(layout, 12, first + 2);
    }
    const auto capacity = StaticInstanceBatchCapacity(moving);
    for (std::size_t offset = 0; offset < batch.matrices.size(); offset += capacity) {
        const auto count = std::min(capacity, batch.matrices.size() - offset);
        auto part = step;
        const auto stream = [&](auto records) {
            auto* buffer = own(part,
                               std::as_bytes(records.subspan(offset, count)),
                               BIND_VERTEX_BUFFER,
                               "Instances");
            part.vertices.push_back(buffer);
            return buffer != nullptr;
        };
        if (!stream(batch.matrices) || !stream(draw.surfaces) ||
            (moving && !stream(draw.previous_models)))
            return refuse("the instances could not be uploaded");
        // Under a diagnostic capture every instance has an identity of its own.
        part.instances = draw.split_ids ? 1 : static_cast<std::uint32_t>(count);
        for (std::size_t one = 0; one < (draw.split_ids ? count : 1); ++one) {
            if (draw.split_ids)
                draw.identity(program.handle);
            part.first_instance = static_cast<std::uint32_t>(one);
            if (!prepare(program, views, part, steps))
                return false;
        }
    }
    return true;
}

// The culling dispatch has written the instances, the commands and how many there are.
bool FullscreenDevice::plan_indirect(
    const InstanceDraw& draw, Step step, Steps& steps, Program& program, const Views& views) {
    const auto& args = *draw.indirect;
    const std::uint64_t instances = args.instances, end = std::uint64_t{args.first} + args.capacity;
    if (!instances || instances > kStaticInstanceCapacity || !args.capacity ||
        args.capacity > instances || end > kStaticPropLodCount * instances ||
        args.bin >= kStaticPropLodCount * instances)
        return refuse("the range of indirect draws is not valid");
    const auto find =
        [&](BufferHandle handle, BufferUsage usage, NextUse next, std::uint64_t bytes) {
            const auto* found = compute_.find(handle);
            const bool ready = found && found->usage == usage &&
                               (found->after | next) == found->after &&
                               found->buffer->GetDesc().Size >= bytes;
            return ready ? found->buffer.RawPtr() : nullptr;
        };
    auto* items =
        find(args.items, BufferUsage::Vertex, NextUse::Vertex, instances * sizeof(CullInstance));
    auto* commands =
        find(args.commands, BufferUsage::Indirect, NextUse::Indirect, end * sizeof(IndexedRange));
    const auto count_offset = sizeof(CullCounters) + std::uint64_t{args.bin} * sizeof(u32);
    auto* counts =
        find(args.counts, BufferUsage::Indirect, NextUse::Indirect, count_offset + sizeof(u32));
    if (!items || !commands || !counts)
        return refuse("the indirect draws were not prepared for drawing");
    const auto& limits = device_.device().GetAdapterInfo().DrawCommand;
    if (!(limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT) ||
        !(limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_FIRST_INSTANCE) ||
        args.capacity > limits.MaxDrawIndirectCount)
        return refuse("the graphics card cannot take this many indirect draws");
    const auto slot = static_cast<std::uint32_t>(step.state.layout.slots.size());
    step.state.layout.slots.push_back({sizeof(CullInstance), true});
    add_columns(step.state.layout, 3, slot);
    surface_attributes(step.state.layout, slot, offsetof(CullInstance, surface));
    step.vertices.push_back(items);
    step.indirect.commands = commands;
    step.indirect.offset = std::uint64_t{args.first} * sizeof(IndexedRange);
    step.indirect.capacity = args.capacity;
    // Without a counter the unused commands draw no instances, as on OpenGL.
    if (limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_COUNTER_BUFFER) {
        step.indirect.counts = counts;
        step.indirect.count_offset = count_offset;
    }
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::draw_instances(const InstanceDraw& draw) {
    auto* program = lookup(programs_, draw.pipeline.program);
    if (!program)
        return refuse("the scene program is not registered");
    return run(*program, [&](Steps& steps) { return plan_instances(draw, *program, steps); });
}

bool FullscreenDevice::plan_skinned(const SkinnedDraw& draw, Program& program, Steps& steps) {
    const auto* mesh = lookup(geometry_, draw.geometry);
    if (draw.pipeline.producer != GBufferProducer::Skinned || !draw.palette || !draw.joints ||
        draw.matrices.size() != std::size_t{draw.joints} * 16)
        return refuse("the joint matrices do not match the skeleton");
    if (!mesh || !mesh->indices || !draw.indices || mesh->count != draw.indices ||
        !inside(draw.ranges, draw.indices))
        return refuse("the skinned mesh is not registered");
    Step step;
    Views views;
    if (!gbuffer_step(draw.pipeline.stage, step) || !gbuffer_views(draw.pipeline, program, views))
        return false;
    if (draw.maps[0]) {
        constexpr auto names = std::to_array<const char*>(
            {"u_skinnedTextures", "u_staticNormals", "u_staticSurface"});
        for (std::size_t map = 0; map < names.size(); ++map) {
            const auto* image = images_.find(draw.maps[map] ? draw.maps[map] : draw.maps[0]);
            if (!is_model_array(image, map == 0 || !draw.maps[map]))
                return refuse("a texture of the moving model is not registered");
            give(program, views, names[map], image->view);
        }
    }
    const auto palette = std::as_bytes(draw.matrices);
    set_uniform(program.handle, "model", draw.model);
    set_uniform(program.handle, "u_materialId", draw.material);
    set_uniform(program.handle, "u_albedo_tint", draw.tint);
    const auto* previous =
        draw.entity == entt::null
            ? nullptr
            : draw.pipeline.stage.resources.motion_history().find(static_cast<u32>(draw.entity),
                                                                  draw.geometry,
                                                                  draw.skeleton,
                                                                  draw.joints,
                                                                  draw.frozen);
    set_uniform(program.handle, "u_hasPreviousPose", int{previous != nullptr});
    use(*mesh, step);
    step.state.cull = Cull::Back;
    step.fill_attributes = true; // Most meshes have no morph targets.
    step.storage.emplace_back(0, own(step, palette, BIND_SHADER_RESOURCE, "Joints"));
    if (previous) {
        if (previous->offset > palette_history_.size() ||
            palette.size() > palette_history_.size() - previous->offset)
            return refuse("the joint matrices of the last frame are not registered");
        set_uniform(program.handle, "u_previousModel", previous->pose.model);
        set_uniform(program.handle, "u_previousMorphWeights", previous->pose.morph);
        const auto last = std::span(palette_history_)
                              .subspan(static_cast<std::size_t>(previous->offset), palette.size());
        step.storage.emplace_back(1, own(step, last, BIND_SHADER_RESOURCE, "Previous joints"));
    }
    for (const auto& [binding, buffer] : step.storage)
        if (!buffer)
            return refuse("the joint matrices could not be uploaded");
    draw.identity(program.handle);
    const IndexRange whole{0, draw.indices};
    for (const auto& range : draw.ranges.empty() ? std::span(&whole, 1) : draw.ranges) {
        if (!range.count)
            continue;
        auto part = step;
        part.first = range.first;
        part.count = range.count;
        if (!prepare(program, views, std::move(part), steps))
            return false;
    }
    return true;
}

bool FullscreenDevice::draw_skinned(const SkinnedDraw& draw) {
    auto* program = lookup(programs_, draw.pipeline.program);
    if (!program)
        return refuse("the scene program is not registered");
    return run(*program, [&](Steps& steps) { return plan_skinned(draw, *program, steps); });
}

bool FullscreenDevice::plan_impostors(const ImpostorDraw& draw, Program& program, Steps& steps) {
    const auto* albedo = images_.find(draw.images.albedo);
    const auto* normal = images_.find(draw.images.normal);
    if (!draw.streams || draw.instances.empty() || draw.grid <= 0 || !albedo || !normal ||
        albedo->texture == normal->texture)
        return refuse("the images or instances of the distant trees are missing");
    const auto& one = albedo->texture->GetDesc();
    const auto& other = normal->texture->GetDesc();
    if (one.Type != RESOURCE_DIM_TEX_2D || other.Type != RESOURCE_DIM_TEX_2D ||
        one.Width != one.Height || other.Width != one.Width || other.Height != one.Height ||
        !ValidTreeAtlasGrid(one.Width, draw.grid))
        return refuse("the images of the distant trees do not match the grid");
    Step step;
    Views views;
    if (!gbuffer_step(draw.stage, step) || !empty_views(program, views))
        return false;
    give(program, views, "u_albedo", albedo->view);
    give(program, views, "u_normal", normal->view);
    draw.parameters(program.handle);
    auto& layout = step.state.layout;
    layout.strip = true;
    layout.slots.push_back({sizeof(ImpostorInstance), true});
    add_columns(layout, 0, 0);
    add(layout, {4, 0, 4, VT_FLOAT32, false, offsetof(ImpostorInstance, tint)});
    step.count = quad_vertices;
    for (std::size_t offset = 0; offset < draw.instances.size();
         offset += kStaticInstanceCapacity) {
        const auto count = std::min(kStaticInstanceCapacity, draw.instances.size() - offset);
        auto part = step;
        part.vertices.push_back(own(part,
                                    std::as_bytes(draw.instances.subspan(offset, count)),
                                    BIND_VERTEX_BUFFER,
                                    "Distant trees"));
        if (!part.vertices.back())
            return refuse("the distant trees could not be uploaded");
        part.instances = static_cast<std::uint32_t>(count);
        if (!prepare(program, views, std::move(part), steps))
            return false;
    }
    return true;
}

bool FullscreenDevice::draw_impostors(const ImpostorDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the program of the distant trees is not registered");
    return run(*program, [&](Steps& steps) { return plan_impostors(draw, *program, steps); });
}

bool FullscreenDevice::caster_step(Step& step) {
    if (!shadow_)
        return refuse("a caster can only be drawn inside a shadow draw");
    step.depth = shadow_->depth;
    step.layer = shadow_->layer;
    step.extent = shadow_->extent;
    step.state.depth_test = DepthTest::Less;
    step.state.depth_write = true;
    step.fill_attributes = true; // Many meshes have no wind and no morph targets.
    return true;
}

bool FullscreenDevice::caster_step(const Geometry* mesh, std::uint32_t indices, Step& step) {
    if (!caster_step(step))
        return false;
    if (!mesh || !mesh->indices || !indices || mesh->count != indices)
        return refuse("the mesh of the caster is not registered");
    use(*mesh, step);
    return true;
}

bool FullscreenDevice::plan_casters(const CasterDraw& draw, Program& program, Steps& steps) {
    const auto& batch = draw.batch;
    const auto* mesh = lookup(geometry_, batch.geometry);
    const auto* albedo = images_.find(draw.albedo);
    if (!batch.streams || batch.matrices.empty() || batch.matrices.size() > kStaticInstanceCapacity)
        return refuse("the casters are not valid");
    if ((draw.albedo && !is_array(albedo)) || !holds_layer(albedo, draw.albedo_layer))
        return refuse("a layer of the caster images does not exist");
    Step step;
    Views views;
    if (!caster_step(mesh, batch.indices, step) || !empty_views(program, views))
        return false;
    if (albedo)
        give(program, views, "u_staticTextures", albedo->view);
    set_uniform(program.handle, "u_alphaTest", draw.alpha_test);
    set_uniform(program.handle, "u_albedoLayer", draw.albedo_layer);
    set_uniform(program.handle, "u_windStrength", draw.wind);
    set_uniform(program.handle, "u_hasWind", int{has_wind(mesh->layout)});
    // Only the far side casts, which keeps the lit side free of its own shadow.
    step.state.cull = draw.two_sided ? Cull::None : Cull::Front;
    const auto slot = static_cast<std::uint32_t>(step.state.layout.slots.size());
    step.state.layout.slots.push_back({sizeof(Mat4), true});
    add_columns(step.state.layout, 3, slot);
    step.vertices.push_back(
        own(step, std::as_bytes(batch.matrices), BIND_VERTEX_BUFFER, "Caster instances"));
    if (!step.vertices.back())
        return refuse("the casters could not be uploaded");
    step.instances = static_cast<std::uint32_t>(batch.matrices.size());
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::draw_casters(const CasterDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the caster program is not registered");
    return run(*program, [&](Steps& steps) { return plan_casters(draw, *program, steps); });
}

bool FullscreenDevice::plan_skinned_caster(const SkinnedCasterDraw& draw,
                                           Program& program,
                                           Steps& steps) {
    if (!shadow_)
        return refuse("no pass is drawing shadows");
    const auto& shadow = *shadow_;
    if (!draw.palette || !draw.joints ||
        draw.joints > luminumbra::animation::kMaxJointsPerSkeleton ||
        draw.matrices.size() != std::size_t{draw.joints} * 16 || !inside(draw.ranges, draw.indices))
        return refuse("the joint matrices do not match the skeleton");
    Step step;
    Views views;
    if (!caster_step(lookup(geometry_, draw.geometry), draw.indices, step) ||
        !empty_views(program, views))
        return false;
    set_uniform(program.handle, "u_lightSpaceMatrix", light_space(draw.light_space));
    set_uniform(program.handle, "u_model", draw.model);
    set_uniform(program.handle, "u_alphaTest", 0);
    step.state.cull = shadow.cull ? Cull::Front : Cull::None;
    step.storage.emplace_back(
        0, own(step, std::as_bytes(draw.matrices), BIND_SHADER_RESOURCE, "Caster joints"));
    if (!step.storage.back().second)
        return refuse("the joint matrices could not be uploaded");
    const IndexRange whole{0, draw.indices};
    for (const auto& range : draw.ranges.empty() ? std::span(&whole, 1) : draw.ranges) {
        if (!range.count)
            continue;
        auto part = step;
        part.first = range.first;
        part.count = range.count;
        if (!prepare(program, views, std::move(part), steps))
            return false;
    }
    return true;
}

bool FullscreenDevice::draw_skinned_caster(const SkinnedCasterDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the caster program is not registered");
    return run(*program, [&](Steps& steps) { return plan_skinned_caster(draw, *program, steps); });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
