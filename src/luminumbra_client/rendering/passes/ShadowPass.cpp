#include "ShadowPass.h"
#include "../FarWorldReplay.h"
#include "../PerfLeverEnvironment.h"
#include "GBufferPass.h"
#include "core/Profiler.h"
#include "rendering/AttributedGl.h"
#include "rendering/rhi/gl/Resources.h"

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

namespace {
enum TintUniform : std::size_t {
    kTintModel,
    kTintColor,
    kTintThickness,
    kTintLightSpaceMatrix,
};
constexpr std::array<const char*, 4> kTintUniformNames{
    "u_model", "u_tint", "u_thickness", "u_lightSpaceMatrix"};
static_assert(kTintLightSpaceMatrix + 1 == kTintUniformNames.size());

GLint QueryUniformLocation(std::uint32_t program, const char* name) {
    return glGetUniformLocation(program, name);
}
} // namespace

ShadowPass::ShadowPass() = default;
ShadowPass::~ShadowPass() = default;

void ShadowPass::init_shader(const std::filesystem::path& root_path) {
    m_schedule.invalidate();
    m_tint_locations.Reset();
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

bool ShadowPass::init_shadow_map(RenderResourceRegistry& registry) {
    // allocate the layered depth array + no-color FBO THROUGH
    // the registry. The desc reproduces the exact GL parameters of the retired
    // glTexImage3D/glTexParameter calls (DEPTH_COMPONENT32F, CASCADE_COUNT layers,
    // NEAREST, clamp-to-border white border, NO compare mode) so the object is
    // parameter-identical to the pass code it replaces; the struct caches the ids.
    TextureDesc depth_desc;
    depth_desc.width = m_shadow_map.resolution;
    depth_desc.height = m_shadow_map.resolution;
    depth_desc.layers = ShadowMap::CASCADE_COUNT;
    depth_desc.internal_format = GL_DEPTH_COMPONENT32F;
    depth_desc.format = GL_DEPTH_COMPONENT;
    depth_desc.type = GL_FLOAT;
    depth_desc.min_filter = GL_NEAREST;
    depth_desc.mag_filter = GL_NEAREST;
    depth_desc.wrap_s = GL_CLAMP_TO_BORDER;
    depth_desc.wrap_t = GL_CLAMP_TO_BORDER;
    depth_desc.has_border_color = true;
    depth_desc.border_color[0] = 1.0f;
    depth_desc.border_color[1] = 1.0f;
    depth_desc.border_color[2] = 1.0f;
    depth_desc.border_color[3] = 1.0f;
    depth_desc.expected_layout = "depth_attachment";
    depth_desc.debug_label = "shadow.depth_cascades";
    m_shadow_map.depth_texture_array = Rhi::Gl::Resources::name(
        registry, registry.create_texture("shadow_depth_cascades", depth_desc));
    if (!m_shadow_map.depth_texture_array)
        return false;

    FboDesc fbo_desc;
    fbo_desc.attachments = {{GL_DEPTH_ATTACHMENT, "shadow_depth_cascades"}};
    fbo_desc.no_color = true;
    fbo_desc.debug_label = "shadow.fbo";
    m_shadow_map.fbo_id =
        Rhi::Gl::Resources::name(registry, registry.create_fbo("shadow_fbo", fbo_desc));
    if (m_shadow_map.fbo_id == 0) {
        LUMINUMBRA_CORE_ERROR("Shadow Map FBO not complete!");
        destroy_shadow_map(registry);
        return false;
    }
    PassGl::set_default_shadow_cascade_splits(m_shadow_map);

    // the tinted-transmission cascade array. RGBA8,
    // one layer per cascade, LINEAR (tint samples bilinearly), clamp-to-border
    // WHITE — outside a cascade == no tint, matching the depth array's lit
    // convention. Init-cleared to WHITE so an empty-glass world multiplies the
    // sun by exactly 1.0 (pixel-identical to pre-C1).
    TextureDesc tint_desc;
    tint_desc.width = m_shadow_map.resolution;
    tint_desc.height = m_shadow_map.resolution;
    tint_desc.layers = ShadowMap::CASCADE_COUNT;
    tint_desc.internal_format = GL_RGBA8;
    tint_desc.format = GL_RGBA;
    tint_desc.type = GL_UNSIGNED_BYTE;
    tint_desc.min_filter = GL_LINEAR;
    tint_desc.mag_filter = GL_LINEAR;
    tint_desc.wrap_s = GL_CLAMP_TO_BORDER;
    tint_desc.wrap_t = GL_CLAMP_TO_BORDER;
    tint_desc.has_border_color = true;
    tint_desc.border_color[0] = 1.0f;
    tint_desc.border_color[1] = 1.0f;
    tint_desc.border_color[2] = 1.0f;
    tint_desc.border_color[3] = 1.0f;
    tint_desc.expected_layout = "color_attachment";
    tint_desc.debug_label = "shadow.tint_cascades";
    m_tint_texture_array = Rhi::Gl::Resources::name(
        registry, registry.create_texture("shadow_tint_cascades", tint_desc));
    if (!m_tint_texture_array) {
        destroy_shadow_map(registry);
        return false;
    }

    // The tint FBO: color = a tint layer, depth = the SAME cascade's opaque depth
    // layer (attached per cascade in the draw loop) so panes behind opaque
    // occluders are depth-rejected — the light never reached them.
    FboDesc tint_fbo_desc;
    tint_fbo_desc.attachments = {{GL_COLOR_ATTACHMENT0, "shadow_tint_cascades"},
                                 {GL_DEPTH_ATTACHMENT, "shadow_depth_cascades"}};
    tint_fbo_desc.debug_label = "shadow.tint_fbo";
    m_tint_fbo =
        Rhi::Gl::Resources::name(registry, registry.create_fbo("shadow_tint_fbo", tint_fbo_desc));
    if (m_tint_fbo == 0) {
        LUMINUMBRA_CORE_ERROR("Shadow tint FBO not complete!");
        destroy_shadow_map(registry);
        return false;
    }
    clear_tint();
    m_schedule.invalidate();
    return true;
}

bool ShadowPass::set_resolution(RenderResourceRegistry& registry, u32 resolution) {
    if (resolution != 1024 && resolution != 1536 && resolution != 2048)
        return false;
    if (m_shadow_map.resolution == resolution)
        return true;
    if (m_shadow_map.fbo_id != 0) {
        const std::array extents{
            RenderResourceRegistry::TargetExtent{"shadow_depth_cascades", resolution, resolution},
            RenderResourceRegistry::TargetExtent{"shadow_tint_cascades", resolution, resolution}};
        const auto* depth = registry.owned_texture_desc("shadow_depth_cascades");
        const auto* tint = registry.owned_texture_desc("shadow_tint_cascades");
        // The pipeline can include both atlases in a larger scene transaction.
        // In that case only refresh the cached handles and initialize the tint.
        const bool already_replaced = depth && tint && depth->width == resolution &&
                                      depth->height == resolution && tint->width == resolution &&
                                      tint->height == resolution;
        if (!already_replaced && !registry.replace_targets(extents))
            return false;
        m_shadow_map.depth_texture_array =
            Rhi::Gl::Resources::texture_name(registry, "shadow_depth_cascades");
        m_shadow_map.fbo_id = Rhi::Gl::Resources::target_name(registry, "shadow_fbo");
        m_tint_texture_array = Rhi::Gl::Resources::texture_name(registry, "shadow_tint_cascades");
        m_tint_fbo = Rhi::Gl::Resources::target_name(registry, "shadow_tint_fbo");
        clear_tint();
    }
    m_shadow_map.resolution = resolution;
    // The replaced depth array is empty: every cascade must render before it is sampled.
    m_schedule.invalidate();
    return true;
}

void ShadowPass::clear_tint() {
    // A live resize can follow UI rendering. Clear every texel even if that
    // caller left a scissor rectangle or a partial color write mask active.
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean color_mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    // One-time identity clear (all layers white).
    if (m_tint_fbo != 0 && m_tint_texture_array != 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_tint_fbo);
        glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
            glFramebufferTextureLayer(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, m_tint_texture_array, 0, i);
            // Color and depth must both refer to one layer; a layered depth
            // attachment with a single-layer color makes the FBO incomplete.
            glFramebufferTextureLayer(
                GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadow_map.depth_texture_array, 0, i);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
    m_tint_layer_dirty.fill(false);
}

void ShadowPass::destroy_shadow_map(RenderResourceRegistry& registry) {
    // Ownership contract: the registry deletes the owned GL objects.
    registry.destroy_owned("shadow_tint_fbo");
    registry.destroy_owned("shadow_tint_cascades");
    registry.destroy_owned("shadow_fbo");
    registry.destroy_owned("shadow_depth_cascades");
    m_shadow_map.fbo_id = 0;
    m_shadow_map.depth_texture_array = 0;
    m_tint_fbo = 0;
    m_tint_texture_array = 0;
    m_tint_layer_dirty.fill(false);
    m_schedule.invalidate();
    m_shadow_map.light_space_matrices.clear();
    m_shadow_map.cascade_splits.clear();
}

void ShadowPass::reset_shader() {
    m_tint_locations.Reset();
    m_shadow_shader.reset();
    m_caster_shader.reset();
    m_tint_shader.reset();
    // The reloaded shader renders every cascade again before any stale layer is trusted.
    m_schedule.invalidate();
}

ShadowPass::CallerState ShadowPass::CallerState::QueryExternal() {
    GLint origin = 0, mode = 0, face = 0;
    GLdouble clear = 0;
    glGetIntegerv(GL_CLIP_ORIGIN, &origin);
    glGetIntegerv(GL_CLIP_DEPTH_MODE, &mode);
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
    glGetIntegerv(GL_CULL_FACE_MODE, &face);
    return {.depth = PassDepthState::QueryExternal(),
            .clip_origin = static_cast<GLenum>(origin),
            .clip_depth = static_cast<GLenum>(mode),
            .clear_depth = clear,
            .cull_face = static_cast<GLenum>(face),
            .cull_enabled = glIsEnabled(GL_CULL_FACE)};
}

void ShadowPass::CallerState::Restore() const {
    glClipControl(clip_origin, clip_depth);
    glClearDepth(clear_depth);
    depth.Restore();
    glCullFace(cull_face);
    if (cull_enabled)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);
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
    if (!m_shadow_shader || m_shadow_map.fbo_id == 0 || m_shadow_map.depth_texture_array == 0) {
        LUMINUMBRA_CORE_ERROR("Shadow pass skipped because shadow resources are not initialized.");
        return cascade_stats;
    }

    const std::vector<glm::mat4>& light_space_matrices = input.light_space_matrices;
    if (light_space_matrices.size() < ShadowMap::CASCADE_COUNT) {
        LUMINUMBRA_CORE_ERROR(
            "Shadow pass skipped because light-space matrices could not be generated.");
        return cascade_stats;
    }

    // Shadow coordinates and shader PCF remain conventional. Restore the caller's
    // scene convention after both opaque and tinted shadow draws.
    ReplayRollback restore_raster([&caller]() noexcept { caller.Restore(); });
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);

    // Cascades the schedule skips keep their depth layer and the light-space matrix they
    // were rendered with; the lighting pass reads these matrices, so they stay paired.
    // Animated owners invalidate even amortised layers on entry, motion and removal.
    const bool has_body = body_casters && body_casters->has_body_caster() && !ctx.frozen_replay;
    if (has_body || m_had_body)
        m_schedule.invalidate();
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
    // Only reuse opaque terrain whose complete revision the caller owns.
    // Animated foliage and glass may change without a terrain upload. Preserve
    // explicit interval scheduling, capture refreshes and frozen replay.
    const bool cacheable = !has_body && PerformanceLevers().Enabled(PerfLever::ShadowReuse) &&
                           input.terrain_revision && !ctx.frozen_replay &&
                           !input.force_full_refresh && !m_schedule.amortised() &&
                           (!input.glass_items || input.glass_items->empty()) &&
                           m_shadow_shader->IsValid();
    for (std::size_t layer = 0; layer < m_layers.size(); ++layer) {
        auto& saved = m_layers[layer];
        if (!cacheable || (m_tree_casters_enabled && m_has_trees && m_tree_caster_draw &&
                           layer < static_cast<std::size_t>(kTreeCasterCascades))) {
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
    ShadowCascadeSchedule::MergeMatrices(
        m_shadow_map.light_space_matrices, light_space_matrices, render_cascade);
    glViewport(0,
               0,
               static_cast<GLsizei>(m_shadow_map.resolution),
               static_cast<GLsizei>(m_shadow_map.resolution));
    glBindFramebuffer(GL_FRAMEBUFFER, m_shadow_map.fbo_id);
    PreserveReplayObject(ReplayObjectKind::LayerFramebuffer, m_shadow_map.fbo_id);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glClearDepth(1.0);
    glCullFace(GL_FRONT);
    m_shadow_shader->use();
    // the shadow cascades draw the SAME live terrain chunks as the
    // G-buffer pass, now via glMultiDrawElementsIndirect from the shared pool.
    // The chunk world origin reaches shadow_map.vert through the instanced
    // aOrigin attribute (u_useInstanceOrigin == 1); the legacy per-chunk u_model
    // uniform path is left compiled but unused for live chunks.
    m_shadow_shader->setInt("u_useInstanceOrigin", 1);
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        if (!render_cascade[static_cast<std::size_t>(i)])
            continue;
        glFramebufferTextureLayer(
            GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadow_map.depth_texture_array, 0, i);
        // Reset each selected layer. Clearing before the loop only resets the
        // previous frame's final attachment and leaves stale depth in the others.
        glClear(GL_DEPTH_BUFFER_BIT);
        m_shadow_shader->setMat4("u_lightSpaceMatrix",
                                 light_space_matrices[static_cast<std::size_t>(i)]);

        glm::vec4 cascade_planes[6];
        PassGl::ExtractFrustumPlanes(light_space_matrices[static_cast<std::size_t>(i)],
                                     cascade_planes,
                                     PassGl::ClipDepth::NegativeOneToOne);
        // ONE submit per cascade via the shared callback
        // (reproduces CullHierarchical + draw_chunks_mdi exactly). Returns the
        // per-cascade counts; the call site folds them into stats with =/+=.
        cascade_stats[static_cast<std::size_t>(i)] = input.submit_terrain(cascade_planes);
        // Frozen replay can swap the G-buffer group map; never cast from that replay's groups.
        if (m_tree_casters_enabled && !ctx.frozen_replay && i < kTreeCasterCascades &&
            m_tree_caster_draw && m_caster_shader && m_caster_shader->IsValid()) {
            m_caster_shader->use();
            m_caster_shader->setMat4("u_lightSpaceMatrix",
                                     light_space_matrices[static_cast<std::size_t>(i)]);
            m_tree_caster_draw(*m_caster_shader, i);
            glCullFace(GL_FRONT);
            if (caller.cull_enabled)
                glEnable(GL_CULL_FACE);
            else
                glDisable(GL_CULL_FACE);
            m_shadow_shader->use();
        }
        if (has_body) {
            body_casters->draw_shadow_casters(light_space_matrices[static_cast<std::size_t>(i)]);
            m_shadow_shader->use();
        }
    }
    glCullFace(GL_BACK);

    // the tinted-transmission sub-pass. AFTER the opaque
    // depth is complete, draw each translucent pane into the tint cascade —
    // depth-TESTED against the opaque depth (write off: panes behind opaque
    // occluders contribute nothing) with GL_DST_COLOR/GL_ZERO multiply blending so
    // stacked panes accumulate the Beer-Lambert product (GlassTintModel.h).
    // Cost discipline: an empty glass frame after a non-empty one pays ONE
    // clear-to-white (back to identity); a persistently empty world pays zero.
    const bool have_glass = input.glass_items && !input.glass_items->empty() &&
                            input.glass_vao != 0 && m_tint_shader && m_tint_shader->IsValid() &&
                            m_tint_fbo != 0;
    // A tint layer is touched when its cascade rendered this frame, or when glass left
    // and the layer still needs its one identity clear.
    const auto tint_layer_active = [&](int layer) {
        const auto index = static_cast<std::size_t>(layer);
        return have_glass ? render_cascade[index] : m_tint_layer_dirty[index];
    };
    bool any_tint_layer = false;
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
        any_tint_layer = any_tint_layer || tint_layer_active(i);
    if (any_tint_layer && m_tint_fbo != 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, m_tint_fbo);
        PreserveReplayObject(ReplayObjectKind::LayerFramebuffer, m_tint_fbo);
        glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
        glDepthMask(GL_FALSE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDisable(GL_CULL_FACE); // panes are double-sided occluders
        glEnable(GL_BLEND);
        glBlendFunc(GL_DST_COLOR, GL_ZERO); // multiply accumulate
        PassUniformLocations<4>::Locations tint_loc{};
        if (have_glass) {
            m_tint_shader->use();
            tint_loc = ResolvePassUniformLocations(
                m_tint_locations, *m_tint_shader, kTintUniformNames, QueryUniformLocation);
        }
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
            if (!tint_layer_active(i))
                continue;
            glFramebufferTextureLayer(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, m_tint_texture_array, 0, i);
            glFramebufferTextureLayer(
                GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, m_shadow_map.depth_texture_array, 0, i);
            // Reset the layer to identity, then multiply the panes in.
            glDisable(GL_BLEND);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_BLEND);
            m_tint_layer_dirty[static_cast<std::size_t>(i)] = have_glass;
            if (!have_glass)
                continue;
            glUniformMatrix4fv(tint_loc[kTintLightSpaceMatrix],
                               1,
                               GL_FALSE,
                               &light_space_matrices[static_cast<std::size_t>(i)][0][0]);
            glBindVertexArray(input.glass_vao);
            for (const GlassPaneItem& pane : *input.glass_items) {
                glUniformMatrix4fv(tint_loc[kTintModel], 1, GL_FALSE, &pane.model[0][0]);
                glUniform3fv(tint_loc[kTintColor], 1, &pane.tint[0]);
                glUniform1f(tint_loc[kTintThickness], pane.thickness);
                Luminumbra::Rendering::AttributedGl::Submit(
                    glDrawArrays, GLenum{GL_TRIANGLES}, 0, 6);
            }
            glBindVertexArray(0);
        }
        glDisable(GL_BLEND);
        glEnable(GL_CULL_FACE);
        glDepthMask(GL_TRUE);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    m_last_frame = input.frame_index;
    return cascade_stats;
}

} // namespace Luminumbra::Rendering
