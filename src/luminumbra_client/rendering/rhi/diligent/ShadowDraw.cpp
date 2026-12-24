#include "../ShadowDraw.h"
#include "../../RenderInputs.h"
#include "../../RenderResourceRegistry.h"
#include "FullscreenDevice.h"

#include <algorithm>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr float white[] = {1, 1, 1, 1};
constexpr std::uint32_t pane_vertices = 6;

bool is_cascades(const ITexture* image, u32 resolution) {
    if (!image)
        return false;
    const auto& desc = image->GetDesc();
    return desc.Type == RESOURCE_DIM_TEX_2D_ARRAY && desc.Width == resolution &&
           desc.Height == resolution && desc.ArraySize == ShadowMap::CASCADE_COUNT;
}
} // namespace

glm::mat4 FullscreenDevice::light_space(const glm::mat4& matrix) {
    // Shadow matrices put depth between -1 and 1. Vulkan clips and stores 0 to 1, which
    // OpenGL reaches only after the vertex stage.
    glm::mat4 halved(1);
    halved[2][2] = halved[3][2] = .5f;
    return halved * matrix;
}

bool FullscreenDevice::has_parameter(const Program* program,
                                     std::string_view name,
                                     UniformType type) {
    const auto field = program ? program->source.locate(name) : std::nullopt;
    return field && field->type == type;
}

bool FullscreenDevice::check_shadow(const ShadowDraw& draw) {
    const auto& [depth, tint, depth_target, tint_target] = draw.targets;
    if (shadow_)
        return refuse("a shadow draw cannot start inside another one");
    if (!depth || !tint || depth == tint || !depth_target || !tint_target ||
        depth_target == tint_target || draw.resources.texture("shadow_depth_cascades") != depth ||
        draw.resources.texture("shadow_tint_cascades") != tint ||
        draw.resources.fbo("shadow_fbo") != depth_target ||
        draw.resources.fbo("shadow_tint_fbo") != tint_target ||
        !is_cascades(texture(depth), draw.resolution) ||
        !is_cascades(texture(tint), draw.resolution))
        return refuse("the shadow images are not the current ones");
    if (!draw.caller.valid() || draw.matrices.size() < draw.layers.size())
        return refuse("the shadow draw is incomplete");
    const bool panes = !draw.panes.empty();
    bool any_caster = false, any_tint = false;
    for (const auto& layer : draw.layers) {
        if ((layer.caster && !layer.depth) || (panes && layer.tint != layer.depth))
            return refuse("the parts of a shadow layer do not match");
        any_caster |= layer.caster;
        any_tint |= layer.tint;
    }
    const auto* terrain = lookup(programs_, draw.terrain);
    if (!has_parameter(terrain, "u_useInstanceOrigin", UniformType::Int) ||
        !has_parameter(terrain, "u_lightSpaceMatrix", UniformType::Mat4))
        return refuse("the terrain shadow program is not registered");
    if (any_caster &&
        !has_parameter(lookup(programs_, draw.caster), "u_lightSpaceMatrix", UniformType::Mat4))
        return refuse("the caster program is not registered");
    if (!panes)
        return (!draw.quad && !draw.tint) || refuse("there are no panes to tint the shadow");
    const auto* quad = lookup(geometry_, draw.quad);
    const auto* program = lookup(programs_, draw.tint);
    if (!program || !quad || quad->indices || quad->count < pane_vertices)
        return refuse("the panes of the shadow are not registered");
    if (any_tint && (!has_parameter(program, "u_model", UniformType::Mat4) ||
                     !has_parameter(program, "u_tint", UniformType::Vec3) ||
                     !has_parameter(program, "u_thickness", UniformType::Float) ||
                     !has_parameter(program, "u_lightSpaceMatrix", UniformType::Mat4)))
        return refuse("the tint program lacks a parameter");
    return true;
}

// The callbacks draw through this same encoder. shadow_ tells them into which layer.
bool FullscreenDevice::draw_shadow_depth(const ShadowDraw& draw) {
    const Extent extent{draw.resolution, draw.resolution};
    Views views;
    if (!empty_views(*lookup(programs_, draw.terrain), views))
        return false;
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (!draw.layers[index].depth)
            continue;
        shadow_ =
            ShadowLayerTarget{texture(draw.targets.depth), i, extent, draw.caller.cull_enabled};
        Step clear;
        clear.depth = shadow_->depth;
        clear.layer = i;
        clear.extent = extent;
        clear.clear_depth = true;
        clear.cleared_depth = 1;
        if (!make_layer_views(clear))
            return false;
        Steps steps;
        steps.push_back(std::move(clear));
        if (!record(steps))
            return false;
        const auto matrix = light_space(draw.matrices[index]);
        set_uniform(draw.terrain, "u_useInstanceOrigin", 1);
        set_uniform(draw.terrain, "u_lightSpaceMatrix", matrix);
        Step terrain;
        terrain.depth = shadow_->depth;
        terrain.layer = i;
        terrain.extent = extent;
        terrain.state.depth_test = DepthTest::Less;
        terrain.state.depth_write = true;
        terrain.state.cull = shadow_->cull ? Cull::Front : Cull::None;
        keep_terrain(draw.terrain, std::move(terrain), views);
        draw.submit_terrain(i);
        terrain_.reset();
        if (draw.layers[index].caster) {
            set_uniform(draw.caster, "u_lightSpaceMatrix", matrix);
            draw.submit_caster(i);
        }
    }
    return true;
}

bool FullscreenDevice::plan_shadow_tint(const ShadowDraw& draw, Program* program, Steps& steps) {
    Views views;
    if (program && !empty_views(*program, views))
        return false;
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (!draw.layers[index].tint)
            continue;
        Step base;
        base.outputs[0] = texture(draw.targets.tint);
        base.depth = texture(draw.targets.depth);
        base.layer = i;
        base.extent = {draw.resolution, draw.resolution};
        auto clear = base;
        clear.clears[0] = white;
        if (!make_layer_views(clear))
            return false;
        steps.push_back(std::move(clear));
        if (!program)
            continue;
        // Each pane takes away light, but only where nothing solid stands before it.
        use(*lookup(geometry_, draw.quad), base);
        base.count = pane_vertices;
        base.state.depth_test = DepthTest::Less;
        base.state.blending[0] = {true,
                                  BLEND_FACTOR_DEST_COLOR,
                                  BLEND_FACTOR_ZERO,
                                  BLEND_FACTOR_DEST_ALPHA,
                                  BLEND_FACTOR_ZERO};
        set_uniform(draw.tint, "u_lightSpaceMatrix", light_space(draw.matrices[index]));
        for (const auto& pane : draw.panes) {
            set_uniform(draw.tint, "u_model", pane.model);
            set_uniform(draw.tint, "u_tint", pane.tint);
            set_uniform(draw.tint, "u_thickness", pane.thickness);
            if (!prepare(*program, views, base, steps))
                return false;
        }
    }
    return true;
}

bool FullscreenDevice::draw_shadow(const ShadowDraw& draw) {
    if (!check_shadow(draw))
        return false;
    const DeviceScope scope(*this);
    struct Finish {
        std::optional<ShadowLayerTarget>& target;
        std::optional<TerrainState>& terrain;
        ~Finish() {
            target.reset();
            terrain.reset();
        }
    } finish{shadow_, terrain_};
    // Planned first, so that a pane which cannot be drawn leaves the images alone.
    auto* program = draw.panes.empty() ? nullptr : lookup(programs_, draw.tint);
    Steps tint;
    parameter_error_.clear();
    if (!plan_shadow_tint(draw, program, tint) || !draw_shadow_depth(draw))
        return false;
    if (!tint.empty() && !record(tint))
        return false;
    refusal_.clear();
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
