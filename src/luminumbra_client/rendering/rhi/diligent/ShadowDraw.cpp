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

// Clears what the callbacks of a shadow draw use, also after a failure.
template<class Target, class Terrain>
struct Finish {
    Target& target;
    Terrain& terrain;
    ~Finish() {
        target.reset();
        terrain.reset();
    }
};

bool has_layers(const ITexture* image, u32 resolution, std::size_t layers) {
    if (!image)
        return false;
    const auto& desc = image->GetDesc();
    return desc.Type == RESOURCE_DIM_TEX_2D_ARRAY && desc.Width == resolution &&
           desc.Height == resolution && desc.ArraySize == layers;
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

bool FullscreenDevice::check_shadow_layers(const ShadowLayers& draw) {
    if (!draw.caller.valid() || draw.matrices.size() < draw.layers.size())
        return refuse("the shadow draw is incomplete");
    if (draw.background && !texture(draw.background)) {
        return refuse("the shadow background is unavailable");
    }
    const auto* terrain = lookup(programs_, draw.terrain);
    if (!has_parameter(terrain, "u_useInstanceOrigin", UniformType::Int) ||
        !has_parameter(terrain, "u_lightSpaceMatrix", UniformType::Mat4))
        return refuse("the terrain shadow program is not registered");
    return std::ranges::none_of(draw.layers, &ShadowLayer::caster) ||
           has_parameter(lookup(programs_, draw.caster), "u_lightSpaceMatrix", UniformType::Mat4) ||
           refuse("the caster program is not registered");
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
        !has_layers(texture(depth), draw.resolution, ShadowMap::CASCADE_COUNT) ||
        !has_layers(texture(tint), draw.resolution, ShadowMap::CASCADE_COUNT))
        return refuse("the shadow images are not the current ones");
    const bool panes = !draw.panes.empty();
    bool any_tint = false;
    for (const auto& layer : draw.layers) {
        if ((layer.caster && !layer.depth) || (panes && layer.tint != layer.depth))
            return refuse("the parts of a shadow layer do not match");
        any_tint |= layer.tint;
    }
    if (!draw.depth_layers().valid_loads(draw.resources)) {
        return refuse("the shadow layer cannot load that background");
    }
    if (!check_shadow_layers(draw.depth_layers()))
        return false;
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
bool FullscreenDevice::draw_shadow_depth(const ShadowLayers& draw, TextureHandle image) {
    const Extent extent{draw.resolution, draw.resolution};
    Views views;
    if (!empty_views(*lookup(programs_, draw.terrain), views))
        return false;
    for (std::size_t index = 0; index < draw.layers.size(); ++index) {
        if (!draw.layers[index].depth)
            continue;
        const auto i = static_cast<int>(index);
        shadow_ = ShadowLayerTarget{texture(image), i, extent, draw.caller.cull_enabled};
        const auto matrix = light_space(draw.matrices[index]);
        const auto load = draw.layers[index].load;
        if (load == ShadowLoad::Clear) {
            Step clear;
            clear.depth = shadow_->depth;
            clear.layer = i;
            clear.extent = extent;
            clear.clear_depth = true;
            clear.cleared_depth = 1;
            if (!make_layer_views(clear)) {
                return false;
            }
            Steps steps;
            steps.push_back(std::move(clear));
            if (!record(steps)) {
                return false;
            }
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
        } else if (load == ShadowLoad::Save || load == ShadowLoad::Restore) {
            auto& context = device_.context();
            context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
            auto* background = texture(draw.background);
            const bool save = load == ShadowLoad::Save;
            constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
            CopyTextureAttribs copy(save ? shadow_->depth : background,
                                    transition,
                                    save ? background : shadow_->depth,
                                    transition);
            copy.SrcSlice = copy.DstSlice = static_cast<Uint32>(index);
            context.CopyTexture(copy);
        }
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
    const Finish finish{shadow_, terrain_};
    // Planned first, so that a pane which cannot be drawn leaves the images alone.
    auto* program = draw.panes.empty() ? nullptr : lookup(programs_, draw.tint);
    Steps tint;
    parameter_error_.clear();
    if (!plan_shadow_tint(draw, program, tint) ||
        !draw_shadow_depth(draw.depth_layers(), draw.targets.depth))
        return false;
    if (!tint.empty() && !record(tint))
        return false;
    refusal_.clear();
    return true;
}

bool FullscreenDevice::draw_local_shadow(const LocalShadowDraw& draw) {
    const auto [depth, target] = draw.targets;
    if (shadow_)
        return refuse("a shadow draw cannot start inside another one");
    if (!depth || !target || draw.resources.texture("local_shadow_depth") != depth ||
        draw.resources.fbo("local_shadow_fbo") != target ||
        draw.faces.layers.size() != kLocalShadowFaces || !draw.faces.valid_loads(draw.resources) ||
        !has_layers(texture(depth), draw.faces.resolution, kLocalShadowFaces)) {
        return refuse("the images of the local shadow are not the current ones");
    }
    if (!check_shadow_layers(draw.faces))
        return false;
    const DeviceScope scope(*this);
    const Finish finish{shadow_, terrain_};
    parameter_error_.clear();
    if (!draw_shadow_depth(draw.faces, depth))
        return false;
    refusal_.clear();
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
