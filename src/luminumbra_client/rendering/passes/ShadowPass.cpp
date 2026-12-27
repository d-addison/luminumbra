#include "ShadowPass.h"
#include "../PerfLeverEnvironment.h"
#include "GBufferPass.h"
#include "core/Profiler.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "../RenderResourceRegistry.h"
#include "PassGlHelpers.h"
#include "core/Log.h"
#include "rendering/Shader.h"

#include "luminumbra/core/Types.h"

#include "../RenderContext.h"
#include "../RenderInputs.h"
#include "../TerrainSubmit.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <glm/ext/matrix_float4x4.hpp>
#include <glm/ext/vector_float4.hpp>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {

ShadowPass::ShadowPass() = default;
ShadowPass::~ShadowPass() = default;

void ShadowPass::init_shader(const std::filesystem::path& root_path) {
    m_schedule.invalidate();
    m_shadow_shader =
        std::make_unique<Shader>((root_path / "res/shaders/shadow_map.vert").string().c_str(),
                                 (root_path / "res/shaders/shadow_map.frag").string().c_str());
    m_caster_shader =
        std::make_unique<Shader>((root_path / "res/shaders/shadow_map.vert").string().c_str(),
                                 (root_path / "res/shaders/shadow_map.frag").string().c_str(),
                                 std::vector<std::string>{},
                                 std::vector<std::string>{"LUMIN_SHADOW_CASTER 1"});
    // the tinted-transmission occluder shader.
    m_tint_shader =
        std::make_unique<Shader>((root_path / "res/shaders/shadow_tint.vert").string().c_str(),
                                 (root_path / "res/shaders/shadow_tint.frag").string().c_str());
}

void ShadowPass::reset_bush_depth() {
    if (m_background) {
        (void)m_registry->release(m_background);
        m_background = {};
    }
    m_bushDepth = {};
    m_unusedBackgroundFrames = 0;
}

bool ShadowPass::init_shadow_map(RenderResourceRegistry& registry) {
    if ((m_registry && m_registry != &registry) || !Rhi::init_shadow_map(registry, m_shadow_map))
        return false;
    m_registry = &registry;
    reset_bush_depth();
    restore_cascade_splits();
    m_tint_layer_dirty.fill(false);
    m_schedule.invalidate();
    return true;
}

bool ShadowPass::set_resolution(RenderResourceRegistry& registry, u32 resolution) {
    if (m_registry && m_registry != &registry)
        return false;
    const auto previous = m_shadow_map.resolution;
    if (!Rhi::set_shadow_resolution(registry, m_shadow_map, resolution))
        return false;
    if (previous != resolution) {
        reset_bush_depth();
        m_tint_layer_dirty.fill(false);
        m_schedule.invalidate();
    }
    return true;
}

void ShadowPass::destroy_shadow_map(RenderResourceRegistry& registry) {
    if (m_registry != &registry)
        return;
    Rhi::destroy_shadow_map(registry, m_shadow_map);
    reset_bush_depth();
    m_registry = nullptr;
    m_tint_layer_dirty.fill(false);
    m_schedule.invalidate();
    m_shadow_map.light_space_matrices.clear();
    m_shadow_map.cascade_splits.clear();
}

void ShadowPass::reset_shader() {
    m_shadow_shader.reset();
    m_caster_shader.reset();
    m_tint_shader.reset();
    // The reloaded shader renders every cascade again before any stale layer is trusted.
    m_schedule.invalidate();
}

std::array<TerrainSubmitStats, ShadowMap::CASCADE_COUNT>
ShadowPass::execute_external(const RenderContext& ctx, const ShadowPassInput& input) {
    LUMIN_PROFILE_ZONE_N("GL ShadowPass.execute_external");
    PassGl::ScopedDebugMarker group("shadow");
    return execute(ctx, input, CallerState::QueryExternal());
}

std::array<TerrainSubmitStats, ShadowMap::CASCADE_COUNT>
ShadowPass::execute(const RenderContext& ctx,
                    const ShadowPassInput& input,
                    const CallerState& caller,
                    GBufferPass* body_casters) {
    LUMIN_PROFILE_ZONE_N("GL ShadowPass.execute");
    std::array<TerrainSubmitStats, ShadowMap::CASCADE_COUNT> cascade_stats{};
    if (!m_shadow_shader || !m_shadow_shader->IsValid() || !m_registry ||
        (ctx.registry && ctx.registry != m_registry) || !input.submit_terrain) {
        LUMINUMBRA_CORE_ERROR("Shadow pass skipped because shadow resources are not initialized.");
        return cascade_stats;
    }

    const std::vector<glm::mat4>& light_space_matrices = input.light_space_matrices;
    if (light_space_matrices.size() < ShadowMap::CASCADE_COUNT) {
        LUMINUMBRA_CORE_ERROR(
            "Shadow pass skipped because light-space matrices could not be generated.");
        return cascade_stats;
    }

    if (input.unshadowed) {
        clear_to_lit(light_space_matrices, caller);
        return cascade_stats;
    }

    // Cascades the schedule skips keep their depth layer and the light-space matrix they
    // were rendered with; the lighting pass reads these matrices, so they stay paired.
    // An explicit owner-only submission is redundant when the same pass already
    // prepared the shared list. The owner counts against its budget exactly once.
    const bool creatures = input.creature_casters && !ctx.frozen_replay &&
                           input.creature_casters->has_creature_casters();
    const bool has_body = body_casters && body_casters->has_body_caster() && !ctx.frozen_replay &&
                          !(creatures && input.creature_casters == body_casters);
    const bool held =
        input.held_items && !ctx.frozen_replay && m_caster_shader && m_caster_shader->IsValid();
    if (has_body || m_had_body || held != m_had_held) {
        m_schedule.invalidate();
    }
    m_had_held = held;
    m_had_body = has_body;
    const bool consecutive = m_last_frame && input.frame_index == *m_last_frame + 1;
    if (!consecutive || m_schedule.refresh_pending())
        for (auto& layer : m_layers)
            layer.reset();
    m_last_frame.reset(); // Exceptions must invalidate every partially updated layer.
    auto render_cascade = m_schedule.plan({.frame_index = input.frame_index,
                                           .camera_position = input.camera_position,
                                           .camera_forward = input.camera_forward,
                                           .light_direction = input.light_direction,
                                           .resize_generation = input.resize_generation,
                                           .force_full_refresh = input.force_full_refresh});
    // An amortised near layer must still follow a changing pose and clear the last
    // silhouette on departure. Leave the far layers on their usual schedule.
    // Each producer owns its shader. A new producer or successful reload changes the handle.
    const auto program = creatures ? input.creature_casters->skinned_caster_shader()->handle()
                                   : Rhi::ProgramHandle{};
    const auto revision = creatures ? input.creature_casters->creature_caster_revision() : 0;
    if (program != m_creature_program || revision != m_creature_revision) {
        std::fill_n(render_cascade.begin(), kTreeCasterCascades, true);
    }
    // Terrain needs a complete revision. Bushes have their own depth key below.
    // Other animated casters and glass may change without a terrain upload.
    const bool cacheable =
        !has_body && !held && PerformanceLevers().Enabled(PerfLever::ShadowReuse) &&
        input.terrain_revision && !ctx.frozen_replay && !input.force_full_refresh &&
        !m_schedule.amortised() && (!input.glass_items || input.glass_items->empty()) &&
        m_shadow_shader->IsValid();
    for (std::size_t layer = 0; layer < m_layers.size(); ++layer) {
        auto& saved = m_layers[layer];
        const bool trees = m_tree_casters_enabled && m_has_trees && m_tree_caster_draw;
        if (!cacheable ||
            ((trees || creatures) && layer < static_cast<std::size_t>(kTreeCasterCascades))) {
            saved.reset();
            continue;
        }
        const Layer key{*input.terrain_revision,
                        input.resize_generation,
                        m_shadow_shader->ProgramGeneration(),
                        light_space_matrices[layer],
                        input.camera_position,
                        input.camera_forward,
                        input.light_direction,
                        caller.cull_enabled};
        if (saved && *saved == key)
            render_cascade[layer] = false;
        saved = key;
    }
    if (held) {
        input.held_items->plan_held_shadows(render_cascade, light_space_matrices);
    }
    const bool have_glass = input.glass_items && !input.glass_items->empty() && input.pane &&
                            m_tint_shader && m_tint_shader->IsValid();
    const bool bushesEnabled =
        m_tree_casters_enabled && PerformanceLevers().Enabled(PerfLever::BushShadows);
    // Bush culling and glass both need the projection paired with the final depth,
    // including when a departing bush is restored without a second draw.
    std::array<glm::mat4, ShadowMap::CASCADE_COUNT> matrices;
    for (std::size_t i = 0; i < matrices.size(); ++i) {
        matrices[i] =
            render_cascade[i] ? light_space_matrices[i] : m_shadow_map.light_space_matrices.at(i);
    }
    std::array<Rhi::ShadowLayer, ShadowMap::CASCADE_COUNT> layers{}, overlays{};
    std::array<BushDepth, kTreeCasterCascades> bushDepth{};
    if (bushesEnabled && input.bush_casters && !ctx.frozen_replay && m_caster_shader &&
        m_caster_shader->IsValid()) {
        input.bush_casters->prepare_bush_casters(
            ctx, input, {m_cascade_splits[1], m_cascade_splits[2]}, matrices);
        for (std::size_t i = 0; i < bushDepth.size(); ++i) {
            const auto revision = input.bush_casters->bush_caster_revision(i);
            if (revision != 0) {
                bushDepth[i] = {input.bush_casters,
                                revision,
                                m_caster_shader->ProgramGeneration(),
                                ctx.time_seconds};
                overlays[i].caster = render_cascade[i] || bushDepth[i] != m_bushDepth[i];
            }
        }
    }
    const bool updateBushes = std::ranges::any_of(overlays, &Rhi::ShadowLayer::caster);
    Rhi::TextureHandle restore{};
    bool cast = false;
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (!render_cascade[index]) {
            // Erase a departing bush once. A scheduled clear already does this for free.
            if (index < bushDepth.size() && m_bushDepth[index].owner && !bushDepth[index].owner) {
                layers[index].depth = true;
                layers[index].load = Rhi::ShadowLoad::Restore;
                restore = m_background;
            }
            continue;
        }
        layers[index].depth = true;
        if (held) {
            layers[index].caster = true;
            cast = true;
        }
        if (m_tree_casters_enabled && !ctx.frozen_replay && i < kTreeCasterCascades &&
            m_tree_caster_draw && m_caster_shader && m_caster_shader->IsValid()) {
            layers[index].caster = true;
            cast = true;
        }
    }

    // Tint after the final opaque write, including a restore or a moving bush on a
    // skipped layer. Unchanged layers retain their tint until glass leaves the scene.
    auto& tintLayers = have_glass && updateBushes ? overlays : layers;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        tintLayers[i].tint =
            have_glass ? layers[i].depth || overlays[i].caster : m_tint_layer_dirty[i];
    }
    const auto attachPanes = [&](Rhi::ShadowDraw& command) {
        if (have_glass && std::ranges::any_of(command.layers, &Rhi::ShadowLayer::tint)) {
            command.tint = m_tint_shader->handle();
            command.quad = Rhi::shadow_quad(*m_registry, input);
            command.panes = *input.glass_items;
        }
    };

    const auto terrain = [&](int i) {
        glm::vec4 cascade_planes[6];
        PassGl::ExtractFrustumPlanes(light_space_matrices[static_cast<std::size_t>(i)],
                                     cascade_planes,
                                     PassGl::ClipDepth::NegativeOneToOne);
        cascade_stats[static_cast<std::size_t>(i)] = input.submit_terrain(cascade_planes);
        // Animated bodies cast into every depth layer the schedule renders; the
        // adapter binds no program between this callback and the next cascade.
        if (has_body) {
            body_casters->draw_shadow_casters(light_space_matrices[static_cast<std::size_t>(i)]);
            m_shadow_shader->use();
        }
        if (creatures && i < kTreeCasterCascades) {
            const auto index = static_cast<std::size_t>(i);
            const auto skinned = input.creature_casters->draw_creature_casters(
                light_space_matrices[index], cascade_planes);
            cascade_stats[index].draws += skinned.draws;
            cascade_stats[index].indices += skinned.indices;
            m_shadow_shader->use();
        }
    };
    const auto casterView = [&](int i) {
        const auto index = static_cast<std::size_t>(i);
        return GBufferPass::ShadowCasterView{
            .camera_position = input.camera_position,
            .time_seconds = ctx.time_seconds,
            .cascade = i,
            .static_model_texture_array = input.static_model_texture_array,
            .static_model_tex = input.static_model_tex,
            .detail = index < input.cascade_detail.size() ? &input.cascade_detail[index] : nullptr};
    };
    const auto caster = [&](int i) {
        if (m_tree_casters_enabled && i < kTreeCasterCascades && m_tree_caster_draw) {
            m_tree_caster_draw(*m_caster_shader, i);
        }
        if (held) {
            input.held_items->draw_held_casters(*m_caster_shader, casterView(i));
        }
    };
    Rhi::ShadowDraw draw{.resources = *m_registry,
                         .targets = m_shadow_map.targets,
                         .resolution = m_shadow_map.resolution,
                         .caller = caller,
                         .terrain = m_shadow_shader->handle(),
                         .caster = cast ? m_caster_shader->handle() : Rhi::ProgramHandle{},
                         .parameters = m_parameters,
                         .matrices = matrices,
                         .layers = layers,
                         .submit_terrain = Rhi::ShadowSubmit(terrain),
                         .submit_caster = Rhi::ShadowSubmit(caster),
                         .background = restore};
    attachPanes(draw);
    if (!Rhi::current_device().graphics().draw_shadow(draw)) {
        m_schedule.invalidate();
        return cascade_stats;
    }
    ShadowCascadeSchedule::MergeMatrices(
        m_shadow_map.light_space_matrices, light_space_matrices, render_cascade);
    Rhi::TextureHandle overlayBackground{};
    bool reusableBushes = false;
    for (std::size_t i = 0; i < bushDepth.size(); ++i) {
        const bool reusable = m_layers[i] || m_schedule.intervals()[i] > 1;
        reusableBushes |= reusable && bushDepth[i].owner;
        if (!overlays[i].caster) {
            continue;
        }
        auto load = Rhi::ShadowLoad::Keep;
        if (!render_cascade[i] && m_bushDepth[i].owner) {
            load = Rhi::ShadowLoad::Restore;
        } else if (reusable) {
            // Only layers eligible for reuse need a copy of their original depth.
            if (!m_background) {
                m_background = Rhi::create_shadow_background(
                    *m_registry, m_shadow_map.resolution, kTreeCasterCascades);
            }
            if (!m_background) {
                overlays[i].caster = false;
                bushDepth[i] = {};
                continue;
            }
            load = Rhi::ShadowLoad::Save;
        }
        if (load != Rhi::ShadowLoad::Keep) {
            overlayBackground = m_background;
        }
        overlays[i].depth = true;
        overlays[i].load = load;
    }
    if (updateBushes) {
        const auto bushes = [&](int i) {
            if (!input.bush_casters->draw_bush_casters(*m_caster_shader, casterView(i))) {
                // Keep the saved background but retry an incomplete batch.
                bushDepth[static_cast<std::size_t>(i)].revision = 0;
            }
        };
        auto overlay = draw;
        overlay.caster = m_caster_shader->handle();
        overlay.layers = overlays;
        overlay.submit_caster = Rhi::ShadowSubmit(bushes);
        overlay.background = overlayBackground;
        attachPanes(overlay);
        if (!Rhi::current_device().graphics().draw_shadow(overlay)) {
            m_schedule.invalidate();
            return cascade_stats;
        }
    }
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (layers[i].tint || overlays[i].tint) {
            m_tint_layer_dirty[i] = have_glass;
        }
    }
    m_creature_program = program;
    m_creature_revision = revision;
    m_last_frame = input.frame_index;
    m_bushDepth = bushDepth;
    // Keep saved depth while a skipped layer could still need it. Count successful
    // submissions so a paused, skipped or rewound frame index cannot change the grace period.
    constexpr int retention = 120;
    if (reusableBushes) {
        m_unusedBackgroundFrames = 0;
    } else if (m_background && (!bushesEnabled || ++m_unusedBackgroundFrames >= retention)) {
        reset_bush_depth();
    }
    return cascade_stats;
}

void ShadowPass::clear_to_lit(const std::vector<glm::mat4>& light_space_matrices,
                              const CallerState& caller) {
    // The layers hold no caster now, so the next shadowed frame must draw them all.
    m_schedule.invalidate();
    m_last_frame.reset();
    std::array<Rhi::ShadowLayer, ShadowMap::CASCADE_COUNT> layers{};
    std::array<bool, ShadowMap::CASCADE_COUNT> all{};
    all.fill(true);
    for (auto& layer : layers) {
        layer.depth = true;
        layer.tint = true;
    }
    const auto nothing = [](int) {
    };
    const Rhi::ShadowDraw draw{.resources = *m_registry,
                               .targets = m_shadow_map.targets,
                               .resolution = m_shadow_map.resolution,
                               .caller = caller,
                               .terrain = m_shadow_shader->handle(),
                               .parameters = m_parameters,
                               .matrices = light_space_matrices,
                               .layers = layers,
                               .submit_terrain = Rhi::ShadowSubmit(nothing),
                               .submit_caster = Rhi::ShadowSubmit(nothing)};
    if (!Rhi::current_device().graphics().draw_shadow(draw))
        return;
    ShadowCascadeSchedule::MergeMatrices(
        m_shadow_map.light_space_matrices, light_space_matrices, all);
    reset_bush_depth();
    m_tint_layer_dirty.fill(false);
}

} // namespace Luminumbra::Rendering
