#include "../WaterDraw.h"
#include "FullscreenDevice.h"

#include "TextureView.h"

#include <algorithm>
#include <limits>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr float transparent[] = {0, 0, 0, 0};

// OpenGL counts elements with a signed number and skips what does not fit.
bool drawn(const WaterDrawItem& item) {
    return item.element_count &&
           item.element_count <= static_cast<u32>(std::numeric_limits<std::int32_t>::max());
}

bool matches(const ITexture* image, Extent extent, TEXTURE_FORMAT format) {
    if (!image)
        return false;
    const auto& desc = image->GetDesc();
    return desc.Type == RESOURCE_DIM_TEX_2D && desc.Width == extent.width &&
           desc.Height == extent.height && desc.Format == format;
}
} // namespace

bool FullscreenDevice::plan_caustics(const CausticsDraw& draw, Steps& steps) {
    auto* program = lookup(programs_, draw.program);
    const auto* quad = lookup(geometry_, draw.quad);
    const auto* target = images_.find(draw.target);
    const Extent size{draw.resolution, draw.resolution};
    if (!program || !quad || quad->count != quad_vertices || !target ||
        !matches(target->color, size, TEX_FORMAT_RGBA8_UNORM))
        return refuse("the caustics pattern is not registered");
    const auto write = [&](ProgramHandle handle) {
        set_uniform(handle, "u_time", draw.time);
        set_uniform(handle, "u_resolution", glm::vec2(draw.resolution, draw.resolution));
    };
    if (!set_parameters(*program, ParameterWriter(write)))
        return false;
    Step step;
    use(*quad, step);
    step.outputs[0] = target->color;
    step.extent = size;
    return prepare(*program, Views(program->source.samplers.size()), std::move(step), steps);
}

// One step for each chunk, because the transform is a parameter of the program.
bool FullscreenDevice::plan_water_items(const WaterDraw& draw,
                                        Program& program,
                                        const Views& views,
                                        const Step& base,
                                        Steps& steps,
                                        void (*attribute)(const WaterDrawItem&)) {
    const auto model = program.source.locate("u_model");
    if (!model || model->type != UniformType::Mat4)
        return refuse("the water program has no 'u_model'");
    auto next = base;
    for (const auto& item : draw.items) {
        if (!drawn(item))
            continue;
        const auto* mesh = lookup(geometry_, item.geometry);
        if (!mesh || !mesh->indices || mesh->count < item.element_count)
            return refuse("a water mesh is not registered");
        set_uniform(program.handle, "u_model", item.model);
        if (attribute)
            attribute(item);
        auto step = next;
        use(*mesh, step);
        step.count = item.element_count;
        if (!prepare(program, views, std::move(step), steps))
            return false;
        next.clears = {}; // Only the first chunk may clear.
    }
    return true;
}

bool FullscreenDevice::plan_water(const WaterDraw& draw,
                                  Diligent::ITexture* visibility,
                                  Steps& steps) {
    auto* program = lookup(programs_, draw.program);
    if (!program || draw.textures.size() != 7)
        return refuse("the water program or its images are not registered");
    if (!set_parameters(*program, draw.write))
        return false;
    Views views;
    if (!resolve_inputs(*program, draw.textures, views))
        return false;
    if (std::ranges::none_of(draw.items, drawn))
        return true;

    const auto* target = images_.find(draw.target);
    if (!target || !target->color || (draw.depth && !target->depth))
        return refuse("the water target is not registered");
    const auto& size = target->color->GetDesc();
    if (size.Width != draw.extent.width || size.Height != draw.extent.height)
        return refuse("the water target has another size");
    const auto sampled = [&](std::size_t index, TEXTURE_FORMAT format) {
        const auto handle = draw.textures[index].texture;
        return !handle || matches(texture(handle), draw.extent, format);
    };
    if (!sampled(0, TEX_FORMAT_RGBA16_FLOAT) || !sampled(1, TEX_FORMAT_D32_FLOAT))
        return refuse("the opaque scene does not match the water target");

    Step step;
    step.outputs[0] = target->color;
    step.extent = draw.extent;
    if (draw.depth) {
        step.depth = target->depth;
        step.state.depth_test = DepthTest::Greater;
    }
    auto surface = step;
    // Keep the fraction of uncovered dome in the stored alpha.
    surface.state.blending[0] = {true,
                                 BLEND_FACTOR_SRC_ALPHA,
                                 BLEND_FACTOR_INV_SRC_ALPHA,
                                 BLEND_FACTOR_ZERO,
                                 BLEND_FACTOR_INV_SRC_ALPHA};
    name_program(draw.program);
    if (!plan_water_items(draw, *program, views, surface, steps, draw.attribute))
        return false;
    if (visibility) {
        auto replay = step;
        replay.outputs[0] = visibility;
        replay.clears[0] = transparent;
        if (!plan_water_items(draw, *program, views, replay, steps))
            return false;
    }
    return !draw.motion.motion_vectors || plan_water_motion(draw, step, steps);
}

bool FullscreenDevice::plan_water_motion(const WaterDraw& draw, const Step& base, Steps& steps) {
    const auto& motion = draw.motion;
    auto* program = lookup(programs_, motion.program);
    if (!program || motion.textures.size() != 2)
        return refuse("the water motion program or its images are not registered");
    if (!set_parameters(*program, motion.write))
        return false;
    Views views;
    if (!resolve_inputs(*program, motion.textures, views))
        return false;
    auto step = base;
    step.outputs[0] = texture(motion.motion_vectors);
    if (!matches(step.outputs[0], draw.extent, TEX_FORMAT_RG16_FLOAT))
        return refuse("the motion image does not match the water target");
    return plan_water_items(draw, *program, views, step, steps);
}

WaterResult FullscreenDevice::draw_water(const WaterDraw& draw) {
    const auto& motion = draw.motion;
    if ((motion.program || motion.motion_vectors) &&
        !(motion.program && motion.motion_vectors && motion.target)) {
        refuse("the water motion draw is incomplete");
        return {};
    }
    // The pattern is generated just before the water samples it.
    const auto* generator = images_.find(draw.caustics.target);
    if (draw.caustics.target && (!generator || !generator->color || draw.textures.size() != 7 ||
                                 texture(draw.textures[4].texture) != generator->color.RawPtr())) {
        refuse("the caustics pattern must be the fifth sampled image");
        return {};
    }
    const bool active = std::ranges::any_of(draw.items, drawn);
    const auto [width, height] = draw.extent;
    const bool capture =
        draw.capture_visibility && draw.depth && WaterVisibilityMask::valid_extent(width, height);
    Ref<ITexture> visibility;
    if (capture && active) {
        visibility =
            device_.create_target("Water visibility", width, height, TEX_FORMAT_RGBA8_UNORM);
        if (!visibility) {
            refuse("the water visibility image could not be created");
            return {};
        }
    }

    std::vector<std::pair<Program*, std::vector<std::byte>>> kept;
    for (const auto handle : {draw.program, draw.caustics.program, motion.program})
        if (auto* program = lookup(programs_, handle))
            kept.emplace_back(program, program->values);
    Steps steps;
    if ((draw.caustics.target && !plan_caustics(draw.caustics, steps)) ||
        !plan_water(draw, visibility, steps)) {
        for (auto& [program, values] : kept)
            program->values = std::move(values);
        return {};
    }
    if (!record(steps))
        return {};

    WaterResult result;
    result.generated = static_cast<bool>(draw.caustics.target);
    result.motion_written = active && motion.motion_vectors;
    for (const auto& item : draw.items)
        if (drawn(item)) {
            ++result.stats.water_draws;
            result.stats.water_indices += item.element_count;
        }
    if (capture) {
        std::vector<unsigned char> rgba(std::size_t{width} * height * 4);
        if (visibility) {
            const auto pixels = device_.read(*visibility, 4);
            if (pixels.size() != rgba.size())
                return result;
            std::ranges::transform(pixels, rgba.begin(), std::to_integer<unsigned char>);
        }
        result.visibility =
            WaterVisibilityMask::FromRgba(static_cast<int>(width), static_cast<int>(height), rgba);
    }
    return result;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
