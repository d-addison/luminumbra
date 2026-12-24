#include "TaauPass.h"
#include "../FarWorldReplay.h"
#include "core/Profiler.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/gl/Resources.h"

#include "../PassShaderLayouts.h"
#include "../RenderResourceRegistry.h"

#include "rendering/Shader.h"

#include <array>
#include <limits>

namespace Luminumbra::Rendering {

TaauPass::TaauPass() = default;
TaauPass::~TaauPass() = default;

void TaauPass::init_shader(const std::filesystem::path& root_path) {
    //  TAAU resolve. Reuses the SSAO fullscreen-quad vertex stage.
    m_shader =
        std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                 (root_path / "res/shaders/taau_resolve.frag").string().c_str());
    if (m_shader && m_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("taau_resolve");
            layout && !m_shader->ValidateLayout(*layout)) {
            m_shader.reset();
        }
    }
}

void TaauPass::init(RenderResourceRegistry& registry, u32 width, u32 height) {
    if (width == 0 || height == 0)
        return;
    m_registry = &registry;
    m_fbo = Rhi::create_dynamic_target(registry, "taau.fbo");
    m_replay_fbo = Rhi::create_dynamic_target(registry, "taau.replay_fbo");
    for (std::size_t i = 0; i < m_images.size(); ++i) {
        m_images[i] = Rhi::create_color(registry,
                                        i == 0 ? "taau_history_0" : "taau_history_1",
                                        {width, height},
                                        Rhi::ColorFormat::RGBA16,
                                        Rhi::Sampling::LinearClamp,
                                        "taau.history",
                                        Rhi::ColorUse::History);
        m_names[i] = Rhi::Gl::Resources::name(registry, m_images[i]);
        m_depths[i] = Rhi::create_color(registry,
                                        i == 0 ? "taau_depth_0" : "taau_depth_1",
                                        {width, height},
                                        Rhi::ColorFormat::R32,
                                        Rhi::Sampling::Nearest,
                                        "taau.depth",
                                        Rhi::ColorUse::History);
    }
    m_history_write = 0;
    invalidate_history(HistoryReset::FirstVisibility);
}

void TaauPass::resize(RenderResourceRegistry& registry, u32 width, u32 height) {
    release_replay(registry);
    invalidate_history(HistoryReset::Resize);
    m_history_write = 0;
    for (std::size_t i = 0; i < m_images.size(); ++i) {
        const auto* key = i == 0 ? "taau_history_0" : "taau_history_1";
        const auto* depth = i == 0 ? "taau_depth_0" : "taau_depth_1";
        if (!registry.resize_texture(key, width, height) ||
            !registry.resize_texture(depth, width, height)) {
            // Never sample a partially resized pair.
            destroy(registry);
            init(registry, width, height);
            invalidate_history(HistoryReset::Resize);
            return;
        }
        m_images[i] = registry.texture(key);
        m_depths[i] = registry.texture(depth);
    }
}

bool TaauPass::prepare_replay(RenderResourceRegistry& registry) {
    if (replay_available())
        return true;
    const auto* history = registry.owned_texture_desc("taau_history_0");
    if (!m_replay_fbo || !m_names[0] || !m_names[1] || !m_depths[0] || !m_depths[1] || !history ||
        history->width == 0 || history->height == 0 ||
        history->width > static_cast<u32>(std::numeric_limits<int>::max()) ||
        history->height > static_cast<u32>(std::numeric_limits<int>::max()) ||
        static_cast<std::size_t>(history->width) >
            std::numeric_limits<std::size_t>::max() / history->height / 8u)
        return false;
    // One output-sized RGBA16F texture (8 bytes/texel), retained only during replay.
    auto replay = *history;
    replay.lifetime = ResourceLifetime::Persistent; // Replay scratch holds no frame history.
    replay.debug_label = "taau.replay_output";
    m_scratch = Rhi::create_scratch(registry, "taau_replay_output", replay);
    m_replay_output = Rhi::Gl::Resources::name(registry, m_scratch);
    return replay_available();
}

void TaauPass::release_replay(RenderResourceRegistry& registry) {
    if (!m_replay_output)
        return;
    Rhi::detach_color(registry, m_replay_fbo);
    m_scratch = {};
    registry.destroy_owned("taau_replay_output");
    m_replay_output = 0;
}

void TaauPass::destroy(RenderResourceRegistry& registry) {
    release_replay(registry);
    Rhi::destroy_dynamic_target(registry, m_fbo);
    Rhi::destroy_dynamic_target(registry, m_replay_fbo);
    m_registry = nullptr;
    m_images = {};
    m_depths = {};
    // The history textures are registry-owned.
    registry.destroy_owned("reactive");
    registry.destroy_owned("transparency_composition");
    registry.destroy_owned("disocclusion");
    registry.destroy_owned("taau_history_0");
    registry.destroy_owned("taau_history_1");
    registry.destroy_owned("taau_depth_0");
    registry.destroy_owned("taau_depth_1");
    m_names = {};
    invalidate_history(HistoryReset::DeviceReset);
}

void TaauPass::reset_shader() {
    m_shader.reset();
}

void TaauPass::invalidate_history(HistoryReset reason) {
    m_history.reset(reason);
    m_replay_input.reset();
}

void TaauPass::invalidate_history(HistoryResource resource, HistoryReset reason) {
    m_history.reset(resource, reason);
    m_replay_input.reset();
}

void TaauPass::execute(const RenderContext& ctx, const TaauHistoryState* frozen) {
    LUMIN_PROFILE_ZONE_N("GL TaauPass.execute");
    // Standalone hosts can preview the current state. Paired replay instead
    // uses the last draw's input, which is still in the untouched bank.
    const auto current = history_state();
    if (frozen && (!replay_available() || (*frozen != current && m_replay_input != *frozen)))
        return;
    if (!m_registry || !m_shader || !m_shader->IsValid()) {
        if (!frozen)
            invalidate_history();
        return;
    }
    const auto& input = frozen ? *frozen : current;
    const auto plan = PlanTaauResolve(input, m_replay_output, frozen != nullptr);
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const auto& [scene, depth, quad] = inputs.shared;
    const auto read = static_cast<std::size_t>(1 - input.write_index);
    const auto write = static_cast<std::size_t>(input.write_index);
    const auto masks = ctx.transparency;
    const bool masked = static_cast<bool>(masks);
    // Bind current inputs on a cold start. Even speculative fetches cannot
    // touch a retired plane or a bank that has never been written.
    const auto textures = std::to_array<Rhi::SampledTexture>({
        {"u_current", scene.color},
        {"u_history", plan.history_valid ? m_images[read] : scene.color},
        {"u_motion", inputs.motion},
        {"u_sceneDepth", depth},
        {"u_historyDepth", plan.history_valid ? m_depths[read] : depth},
        {"u_reactive", masks.reactive, Rhi::ViewDimension::Image2D, !masked},
        {"u_composition", masks.composition, Rhi::ViewDimension::Image2D, !masked},
        {"u_disocclusion", masks.disocclusion, Rhi::ViewDimension::Image2D, !masked},
    });
    // A missing mask allocation must never fall back to unguarded temporal blending.
    const bool valid = plan.history_valid && (masked || !ctx.temporal_resolve);
    const auto previous_clip =
        ctx.prev_view_proj == glm::mat4(0.0f)
            ? glm::mat4(1.0f)
            : ctx.prev_view_proj * glm::inverse(ctx.view) * ctx.gbuffer_inverse_projection;
    const auto parameters = std::to_array<Rhi::Parameter>({
        {"u_texel",
         Vec2(1.0f / static_cast<float>(ctx.internal_w()),
              1.0f / static_cast<float>(ctx.internal_h()))},
        {"u_previousClip", previous_clip},
        {"u_blend", 0.9f},
        {"u_sharpness", 0.4f},
        {"u_history_valid", valid ? 1 : 0},
        {"u_masked", masked ? 1 : 0},
    });
    // Validate the write attachment and feedback copy together. A rejected
    // resolve must not advance history or publish a partial replay.
    const Rhi::Resolve resolve{frozen ? m_scratch : m_images[write],
                               scene.target,
                               {ctx.internal_w(), ctx.internal_h()},
                               masks.disocclusion,
                               frozen ? Rhi::TextureHandle{} : m_depths[write]};
    if ((!frozen && !m_depths[write]) ||
        !Rhi::current_device().graphics().draw_fullscreen({.program = m_shader->handle(),
                                                           .resources = *m_registry,
                                                           .target = frozen ? m_replay_fbo : m_fbo,
                                                           .width = ctx.screen_width,
                                                           .height = ctx.screen_height,
                                                           .geometry = quad,
                                                           .state = resolve,
                                                           .binding_exit = Rhi::BindingExit::Keep,
                                                           .textures = textures,
                                                           .parameters = parameters})) {
        if (!frozen)
            invalidate_history();
        return;
    }
    if (!plan.commit_history)
        return;
    if (ctx.temporal_resolve && !masked) {
        // Missing coverage metadata makes this frame unsafe as a future source.
        invalidate_history();
        return;
    }
    if (m_history.publish(input.pending, ResolveWrites())) {
        m_replay_input = input;
        m_history_write = 1 - input.write_index;
    }
}

} // namespace Luminumbra::Rendering
