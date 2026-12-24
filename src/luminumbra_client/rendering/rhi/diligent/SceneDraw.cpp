#include "../SceneDraw.h"
#include "../../DiagnosticReadback.h"
#include "../../RenderResourceRegistry.h"
#include "FullscreenDevice.h"

#include "GraphicsAccessories.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t max_count = std::numeric_limits<std::int32_t>::max();
constexpr std::size_t max_textures = 3;
// Vulkan reads the commands as they are.
static_assert(sizeof(ArrayRange) == 16 && sizeof(IndexedRange) == 20);

bool valid_count(std::uint32_t count, std::uint32_t instances, std::uint32_t base) {
    return count && count <= max_count && instances && instances <= max_count &&
           instances - 1 <= std::numeric_limits<std::uint32_t>::max() - base;
}

bool takes(ITexture& image, SceneColor color) {
    const auto type = GetTextureFormatAttribs(image.GetDesc().Format).ComponentType;
    const auto actual = type == COMPONENT_TYPE_UINT   ? SceneColor::Uint
                        : type == COMPONENT_TYPE_SINT ? SceneColor::Int
                                                      : SceneColor::Float;
    return actual == color;
}
} // namespace

bool FullscreenDevice::bind_generated(GeometryHandle handle, std::uint32_t vertices) {
    if (!handle || !vertices || vertices > max_count)
        return false;
    Geometry geometry{handle, {}, {}, {}, vertices};
    geometry.vertex_count = vertices;
    store(geometry_, std::move(geometry));
    return true;
}

bool FullscreenDevice::fits(const Geometry& geometry, const ArrayRange& range) {
    return valid_count(range.count, range.instances, range.base_instance) &&
           range.first <= geometry.vertex_count &&
           range.count <= geometry.vertex_count - range.first;
}
bool FullscreenDevice::fits(const Geometry& geometry, const IndexedRange& range) {
    return geometry.indices && valid_count(range.count, range.instances, range.base_instance) &&
           range.first_index <= geometry.count &&
           range.count <= geometry.count - range.first_index &&
           std::int64_t{geometry.lowest} + range.base_vertex >= 0 &&
           std::int64_t{geometry.highest} + range.base_vertex < geometry.vertex_count;
}

template<class Range>
bool FullscreenDevice::keep_commands(BufferHandle handle,
                                     GeometryHandle geometry,
                                     std::span<const Range> ranges) {
    const auto* mesh = lookup(geometry_, geometry);
    if (!handle || !mesh || ranges.empty() || ranges.size() > max_count ||
        !std::ranges::all_of(ranges, [&](const Range& range) { return fits(*mesh, range); }))
        return false;
    const bool moves =
        std::ranges::any_of(ranges, [](const Range& range) { return range.base_instance != 0; });
    Commands commands{
        handle, geometry, std::is_same_v<Range, IndexedRange>, moves, ranges.size_bytes(), {}};
    BufferDesc desc;
    desc.Name = "Scene commands";
    desc.Size = ranges.size_bytes();
    desc.BindFlags = BIND_INDIRECT_DRAW_ARGS;
    desc.Usage = USAGE_IMMUTABLE;
    const BufferData data{ranges.data(), ranges.size_bytes()};
    device_.device().CreateBuffer(desc, &data, &commands.buffer);
    if (!commands.buffer)
        return false;
    store(commands_, std::move(commands));
    return true;
}
bool FullscreenDevice::bind_commands(BufferHandle handle,
                                     GeometryHandle geometry,
                                     std::span<const ArrayRange> ranges) {
    return keep_commands(handle, geometry, ranges);
}
bool FullscreenDevice::bind_commands(BufferHandle handle,
                                     GeometryHandle geometry,
                                     std::span<const IndexedRange> ranges) {
    return keep_commands(handle, geometry, ranges);
}

bool FullscreenDevice::select(const Geometry& geometry, const ArrayRange& range, Step& step) {
    if (!fits(geometry, range))
        return refuse("the vertices of the draw are out of range");
    step.indices = nullptr; // A mesh with indices can still be drawn in its own order.
    step.count = range.count;
    step.first = range.first;
    step.instances = range.instances;
    step.first_instance = range.base_instance;
    return true;
}
bool FullscreenDevice::select(const Geometry& geometry, const IndexedRange& range, Step& step) {
    if (!fits(geometry, range))
        return refuse("the indices of the draw are out of range");
    step.count = range.count;
    step.first = range.first_index;
    step.instances = range.instances;
    step.base_vertex = range.base_vertex;
    step.first_instance = range.base_instance;
    return true;
}
bool FullscreenDevice::select(const Geometry& geometry, const IndirectRange& range, Step& step) {
    const auto* known = lookup(commands_, range.commands);
    const bool indexed = range.indexing == SceneIndexing::Indexed;
    if (!known || known->geometry != geometry.handle || known->indexed != indexed || !range.draws ||
        range.draws > max_count)
        return refuse("the indirect draws do not belong to the mesh");
    const std::uint64_t size = indexed ? sizeof(IndexedRange) : sizeof(ArrayRange);
    const std::uint64_t stride = range.stride ? range.stride : size;
    // Even a padded selection must start each draw at a record that was checked.
    if (stride > max_count || stride % size || range.offset % size ||
        range.offset > known->bytes - size ||
        range.draws - 1 > (known->bytes - size - range.offset) / stride)
        return refuse("the range of indirect draws is not valid");
    const auto& limits = device_.device().GetAdapterInfo().DrawCommand;
    if (!(limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT) ||
        !(limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_FIRST_INSTANCE) ||
        range.draws > limits.MaxDrawIndirectCount)
        return refuse("the graphics card cannot take this many indirect draws");
    if (!indexed)
        step.indices = nullptr;
    step.indirect.commands = known->buffer;
    step.indirect.offset = range.offset;
    step.indirect.capacity = range.draws;
    step.indirect.stride = static_cast<std::uint32_t>(stride);
    return true;
}

// The images behind the target. The scene keeps its own under known names.
bool FullscreenDevice::scene_target(const SceneDraw& draw, Step& step) {
    const auto& target = draw.target;
    const bool stage = target.destination == SceneDestination::InheritedStage;
    if (static_cast<unsigned>(target.destination) >
            static_cast<unsigned>(SceneDestination::InheritedStage) ||
        (!stage && target.first_color) || target.first_color >= max_outputs ||
        target.colors.size() > max_outputs - target.first_color ||
        (target.diagnostic_ids &&
         (!stage || target.first_color + target.colors.size() >= max_outputs)))
        return refuse("the outputs of the draw are not valid");
    const bool deep = draw.raster.depth != Rhi::DepthTest::Disabled;
    if (!target.extent.width || !target.extent.height || (target.colors.empty() && !deep) ||
        (draw.raster.blend == SceneBlend::AccumulateAndReveal && target.colors.size() != 2))
        return refuse("the target of the draw is not valid");
    std::array<ITexture*, max_outputs> colors{};
    ITexture* depth = nullptr;
    if (target.destination == SceneDestination::Window) {
        if (target.framebuffer || target.colors.size() != 1)
            return refuse("the outputs of a window draw are not valid");
        if (!window_.color)
            return refuse("there is no Vulkan window");
        colors[0] = window_.color;
        depth = window_.depth;
    } else if (target.framebuffer && target.framebuffer == draw.resources.fbo("gbuffer_fbo")) {
        constexpr std::array keys{"gbuffer_position",
                                  "gbuffer_normal",
                                  "gbuffer_albedo",
                                  "gbuffer_material",
                                  "gbuffer_motion",
                                  "gbuffer_authored"};
        for (std::size_t i = 0; i < keys.size(); ++i)
            colors[i] = texture(draw.resources.texture(keys[i]));
        depth = texture(draw.resources.texture("gbuffer_depth"));
    } else if (const auto* known = images_.find(target.framebuffer)) {
        colors[0] = known->color;
        for (std::size_t i = 0; i < std::min(known->more.size(), max_outputs - 1); ++i)
            colors[i + 1] = known->more[i];
        depth = known->depth;
    } else {
        return refuse("the target is not registered");
    }
    for (std::size_t i = 0; i < target.colors.size(); ++i) {
        auto* image = colors[target.first_color + i];
        if (!image || !takes(*image, target.colors[i]))
            return refuse("output " + std::to_string(i) + " has no image of its kind");
        step.outputs[i] = image;
    }
    if (deep && !(step.depth = depth))
        return refuse("the target has no depth image");
    step.extent = target.extent;
    return true;
}

bool FullscreenDevice::plan_scene(const SceneDraw& draw, Program& program, Steps& steps) {
    const auto& raster = draw.raster;
    const auto* mesh = lookup(geometry_, draw.geometry);
    if (!mesh)
        return refuse("the mesh of the draw is not registered");
    if (draw.textures.size() > max_textures ||
        (draw.binding_exit != BindingExit::Keep && draw.binding_exit != BindingExit::Unbind))
        return refuse("the images of the draw are not valid");
    Step step;
    Views views;
    if (!scene_target(draw, step) || !resolve_inputs(program, draw.textures, views))
        return false;
    use(*mesh, step);
    step.fill_attributes = true;
    if (!std::visit([&](const auto& range) { return select(*mesh, range, step); }, draw.range))
        return false;
    // gl_InstanceID starts at zero on OpenGL but at the first instance on Vulkan.
    const auto* indirect = std::get_if<IndirectRange>(&draw.range);
    if (program.source.counts_instances &&
        (indirect ? lookup(commands_, indirect->commands)->moves_instances
                  : step.first_instance != 0))
        return refuse("a program that counts its instances must start at the first");

    auto& state = step.state;
    switch (raster.topology) {
        case Topology::Triangles:
            state.topology = PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            break;
        case Topology::TriangleStrip:
            state.topology = PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            break;
        case Topology::Lines:
            state.topology = PRIMITIVE_TOPOLOGY_LINE_LIST;
            break;
        case Topology::Points:
            state.topology = PRIMITIVE_TOPOLOGY_POINT_LIST;
            break;
        default:
            return refuse("the topology is not known");
    }
    switch (raster.depth) {
        case Rhi::DepthTest::Disabled:
            break;
        case Rhi::DepthTest::Less:
            state.depth_test = DepthTest::Less;
            break;
        case Rhi::DepthTest::Greater:
            state.depth_test = DepthTest::Greater;
            break;
        case Rhi::DepthTest::GreaterEqual:
            state.depth_test = DepthTest::GreaterEqual;
            break;
        case Rhi::DepthTest::Always:
            state.depth_test = DepthTest::Always;
            break;
        default:
            return refuse("the depth test is not known");
    }
    // OpenGL writes no depth without a test either.
    state.depth_write = raster.depth_write && step.depth;
    switch (raster.cull) {
        case Rhi::Cull::None:
            break;
        case Rhi::Cull::Back:
            state.cull = Cull::Back;
            break;
        case Rhi::Cull::Front:
            state.cull = Cull::Front;
            break;
        default:
            return refuse("the culled side is not known");
    }
    const auto blend = [&](std::size_t output, BLEND_FACTOR source, BLEND_FACTOR destination) {
        state.blending[output] = {true, source, destination, source, destination};
    };
    for (std::size_t i = 0; i < draw.target.colors.size(); ++i)
        switch (raster.blend) {
            case SceneBlend::Disabled:
                break;
            case SceneBlend::Additive:
                blend(i, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE);
                break;
            case SceneBlend::SourceAlpha:
                blend(i, BLEND_FACTOR_SRC_ALPHA, BLEND_FACTOR_INV_SRC_ALPHA);
                // The marks on the ground keep the roughness in the alpha of the albedo.
                if (draw.target.destination == SceneDestination::InheritedStage) {
                    state.blending[i].source_alpha = BLEND_FACTOR_ZERO;
                    state.blending[i].destination_alpha = BLEND_FACTOR_ONE;
                }
                break;
            case SceneBlend::SourceAlphaAdditive:
                blend(i, BLEND_FACTOR_SRC_ALPHA, BLEND_FACTOR_ONE);
                break;
            case SceneBlend::AccumulateAndReveal:
                if (i == 0)
                    blend(i, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE);
                else
                    blend(i, BLEND_FACTOR_ZERO, BLEND_FACTOR_INV_SRC_ALPHA);
                break;
            default:
                return refuse("the blending is not known");
        }
    // Integers do not blend. OpenGL ignores the request, Vulkan forbids it.
    for (std::size_t i = 0; i < draw.target.colors.size(); ++i)
        if (draw.target.colors[i] != SceneColor::Float)
            state.blending[i].enabled = false;
    for (const auto& parameter : draw.parameters)
        std::visit([&](const auto& value) { set_uniform(program.handle, parameter.name, value); },
                   parameter.value);
    draw.write(program.handle);
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::draw_scene(const SceneDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the program of the draw is not registered");
    return run(*program, [&](Steps& steps) { return plan_scene(draw, *program, steps); });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
