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
    for (int i = 0; i < 2; ++i) {
        m_images[i] = Rhi::create_color(registry,
                                        i == 0 ? "taau_history_0" : "taau_history_1",
                                        {width, height},
                                        Rhi::ColorFormat::RGBA16,
                                        Rhi::Sampling::LinearClamp,
                                        "taau.history",
                                        Rhi::ColorUse::History);
        m_history[i] = Rhi::Gl::Resources::name(registry, m_images[i]);
    }
    m_history_write = 0;
    invalidate_history(HistoryReset::FirstVisibility);
}

void TaauPass::resize(RenderResourceRegistry& registry, u32 width, u32 height) {
    release_replay(registry);
    invalidate_history(HistoryReset::Resize);
    m_history_write = 0;
    for (int i = 0; i < 2; ++i) {
        const auto* key = i == 0 ? "taau_history_0" : "taau_history_1";
        if (!registry.resize_texture(key, width, height)) {
            // Never sample a partially resized pair.
            destroy(registry);
            init(registry, width, height);
            return;
        }
        m_images[i] = registry.texture(key);
    }
}

bool TaauPass::prepare_replay(RenderResourceRegistry& registry) {
    if (replay_available())
        return true;
    const auto* history = registry.owned_texture_desc("taau_history_0");
    if (!m_replay_fbo || !m_history[0] || !m_history[1] || !history || history->width == 0 ||
        history->height == 0 ||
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
    m_images[0] = m_images[1] = {};
    // The history textures are registry-owned.
    registry.destroy_owned("reactive");
    registry.destroy_owned("transparency_composition");
    registry.destroy_owned("disocclusion");
    registry.destroy_owned("taau_history_0");
    registry.destroy_owned("taau_history_1");
    m_history[0] = 0;
    m_history[1] = 0;
    invalidate_history(HistoryReset::DeviceReset);
}

void TaauPass::reset_shader() {
    m_shader.reset();
}

void TaauPass::invalidate_history(HistoryReset reason) {
    m_planes.reset(reason);
}

void TaauPass::execute(const RenderContext& ctx, const TaauHistoryState* frozen) {
    LUMIN_PROFILE_ZONE_N("GL TaauPass.execute");
    ReplayRollback rollback(
        [this, replay = frozen != nullptr, write = m_history_write, planes = m_planes]() noexcept {
            if (replay) {
                m_history_write = write;
                m_planes = planes;
            }
        });
    if (!m_registry || !m_shader || !m_shader->IsValid()) {
        if (ctx.temporal_resolve && !frozen)
            invalidate_history();
        return;
    }
    const auto input = frozen ? *frozen : history_state();
    if ((input.write_index != 0 && input.write_index != 1) || input.textures[0] != m_history[0] ||
        input.textures[1] != m_history[1])
        return;
    const auto plan = PlanTaauResolve(input, m_replay_output, frozen != nullptr);
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const auto& [scene, depth, quad] = inputs.shared;
    const auto masks = ctx.transparency;
    const bool masked = static_cast<bool>(masks);
    const auto textures = std::to_array<Rhi::SampledTexture>({
        {"u_current", scene.color},
        {"u_history", m_images[1 - input.write_index]},
        {"u_motion", inputs.motion},
        {"u_sceneDepth", depth},
        {"u_reactive", masks.reactive, Rhi::ViewDimension::Image2D, !masked},
        {"u_composition", masks.composition, Rhi::ViewDimension::Image2D, !masked},
        {"u_disocclusion", masks.disocclusion, Rhi::ViewDimension::Image2D, !masked},
    });
    // A missing mask allocation must never fall back to unguarded temporal blending.
    const bool valid = plan.history_valid && (masked || !ctx.temporal_resolve);
    const auto parameters = std::to_array<Rhi::Parameter>({
        {"u_texel",
         Vec2(1.0f / static_cast<float>(ctx.internal_w()),
              1.0f / static_cast<float>(ctx.internal_h()))},
        {"u_blend", 0.9f},
        {"u_sharpness", 0.4f},
        {"u_history_valid", valid ? 1 : 0},
        {"u_masked", masked ? 1 : 0},
    });
    // Validate the write attachment and feedback copy together. A rejected
    // resolve must not advance history or publish a partial replay.
    const Rhi::Resolve resolve{frozen ? m_scratch : m_images[input.write_index],
                               scene.target,
                               {ctx.internal_w(), ctx.internal_h()},
                               masks.disocclusion};
    if (!Rhi::current_device().graphics().draw_fullscreen({.program = m_shader->handle(),
                                                           .resources = *m_registry,
                                                           .target = frozen ? m_replay_fbo : m_fbo,
                                                           .width = ctx.screen_width,
                                                           .height = ctx.screen_height,
                                                           .geometry = quad,
                                                           .state = resolve,
                                                           .binding_exit = Rhi::BindingExit::Keep,
                                                           .textures = textures,
                                                           .parameters = parameters})) {
        if (ctx.temporal_resolve && !frozen)
            invalidate_history();
        return;
    }
    if (plan.commit_history) {
        HistoryWrites writes;
        writes.set(static_cast<std::size_t>(HistoryResource::Color));
        writes.set(static_cast<std::size_t>(HistoryResource::Depth),
                   masked || !ctx.temporal_resolve);
        writes.set(static_cast<std::size_t>(HistoryResource::Motion));
        if (m_planes.publish(m_planes.next_write(), writes))
            m_history_write = 1 - input.write_index;
    }
}

} // namespace Luminumbra::Rendering
