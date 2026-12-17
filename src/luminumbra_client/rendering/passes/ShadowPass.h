#pragma once

#include "../RenderContext.h"
#include "../RenderInputs.h"
#include "../ShadowCascadeSchedule.h"
#include "../ShadowMap.h"
#include "PassDepthState.h"
#include "PassUniformLocations.h"
#include "core/GraphicsPresets.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

class Camera;
class GBufferPass;
class Shader;
class RenderResourceRegistry;

inline constexpr int kTreeCasterCascades = 2;
inline constexpr bool TreeCastersForPreset(luminumbra::core::GraphicsPreset preset) {
    return preset != luminumbra::core::GraphicsPreset::Low;
}

// Shared reload decision, also usable by GL-free schedule clients.
inline void InvalidateShadowScheduleAfterReload(ShadowCascadeSchedule& schedule,
                                                std::string_view name,
                                                bool succeeded) noexcept {
    if (succeeded && name == "shadow_caster")
        schedule.invalidate();
}

// Cascaded shadow-map render pass extracted from RenderPipeline.
// Owns the shadow depth FBO/texture array and the shadow shader. The pipeline
// keeps orchestration order, the shared chunk GPU slots, the culling
// hierarchy, stats collection, and the GPU timer issue/collect calls.
class ShadowPass {
public:
    struct CallerState {
        PassDepthState depth{};
        GLenum clip_origin = GL_LOWER_LEFT;
        GLenum clip_depth = GL_NEGATIVE_ONE_TO_ONE;
        GLdouble clear_depth = 1.0;
        GLenum cull_face = GL_BACK;
        GLboolean cull_enabled = GL_FALSE;

        static CallerState QueryExternal();
        void Restore() const;
    };
    bool tint_dirty() const noexcept {
        return std::any_of(
            m_tint_layer_dirty.begin(), m_tint_layer_dirty.end(), [](bool dirty) { return dirty; });
    }
    // Conservative: a restored dirty state marks every layer for one identity clear.
    void restore_tint_dirty(bool dirty) noexcept {
        m_tint_layer_dirty.fill(dirty);
    }
    ShadowPass();
    ~ShadowPass();

    void init_shader(const std::filesystem::path& root_path);
    // the cascaded shadow atlas (layered depth array + no-color
    // FBO) is REGISTRY-OWNED (allocated/destroyed by the registry, the
    // pilot-gate ownership leg). The ShadowMap struct caches the owned GL ids so
    // every downstream reader is unchanged.
    bool init_shadow_map(RenderResourceRegistry& registry);
    // Accept only supported sizes, seed before startup or transactionally resize
    // both opaque depth and tinted transmission. Failure keeps the old atlas.
    bool set_resolution(RenderResourceRegistry& registry, u32 resolution);
    void destroy_shadow_map(RenderResourceRegistry& registry);
    void reset_shader();

    void on_shader_reload(std::string_view name, bool succeeded) noexcept {
        InvalidateShadowScheduleAfterReload(m_schedule, name, succeeded);
    }
    void set_tree_casters_enabled(bool enabled) noexcept {
        if (m_tree_casters_enabled != enabled) {
            m_tree_casters_enabled = enabled;
            m_schedule.invalidate();
        }
    }
    bool tree_casters_enabled() const noexcept {
        return m_tree_casters_enabled;
    }
    void set_tree_caster_draw(std::function<void(Shader&, int)> draw) {
        m_tree_caster_draw = std::move(draw);
    }
    void set_tree_caster_frame(const glm::vec3& camera_position,
                               float time_seconds,
                               bool has_trees = true) noexcept {
        m_has_trees = has_trees;
        m_tree_caster_camera = camera_position;
        m_tree_caster_time = time_seconds;
    }
    const glm::vec3& tree_caster_camera() const noexcept {
        return m_tree_caster_camera;
    }
    float tree_caster_time() const noexcept {
        return m_tree_caster_time;
    }

    // Per-cascade re-render intervals in frames (1 = every frame). A change, a resize, a
    // shader reset and resource recreation all force the next execute to render every
    // cascade. Cascades the schedule skips keep their depth layer and light-space matrix.
    void set_cascade_update_intervals(const ShadowCascadeSchedule::Intervals& intervals) noexcept {
        m_schedule.set_intervals(intervals);
    }
    const ShadowCascadeSchedule& cascade_schedule() const noexcept {
        return m_schedule;
    }

    // RenderContext seam. Terrain submission goes through
    // input.submit_terrain (make_terrain_submitter) once per cascade; light-space
    // matrices are precomputed at the call site. Returns per-cascade submit stats.
    std::array<TerrainSubmitStats, ShadowMap::CASCADE_COUNT>
    execute(const RenderContext& ctx,
            const ShadowPassInput& input,
            const CallerState& caller,
            GBufferPass* body_casters = nullptr);
    // Explicit unknown-state boundary for tools and direct pass callers.
    // RenderPipeline must always supply its known CallerState to execute().
    std::array<TerrainSubmitStats, ShadowMap::CASCADE_COUNT>
    execute_external(const RenderContext& ctx, const ShadowPassInput& input);

    ShadowMap& shadow_map() {
        return m_shadow_map;
    }
    const ShadowMap& shadow_map() const {
        return m_shadow_map;
    }
    const std::unique_ptr<Shader>& shader() const {
        return m_shadow_shader;
    }
    const std::unique_ptr<Shader>& caster_shader() const {
        return m_caster_shader;
    }
    const std::unique_ptr<Shader>& tint_shader() const {
        return m_tint_shader;
    }
    // the tinted-transmission cascade array (RGBA8,
    // CASCADE_COUNT layers). Init-cleared to WHITE, so with no glass the lighting
    // pass multiplies by 1.0 — pixel-identical to the pre-C1 render.
    unsigned int tint_texture_array() const {
        return m_tint_texture_array;
    }

private:
    void clear_tint();
    ShadowMap m_shadow_map;
    std::unique_ptr<Shader> m_shadow_shader;
    std::unique_ptr<Shader> m_caster_shader;
    std::function<void(Shader&, int)> m_tree_caster_draw;
    glm::vec3 m_tree_caster_camera{0.0f};
    float m_tree_caster_time = 0.0f;
    bool m_tree_casters_enabled = false;
    //  the tint cascade + its per-cascade FBO (color = tint layer,
    // depth = the SAME opaque depth layer, depth-test on / write off) + shader.
    std::unique_ptr<Shader> m_tint_shader;
    PassUniformLocations<4> m_tint_locations;
    unsigned int m_tint_texture_array = 0;
    unsigned int m_tint_fbo = 0;
    // Per layer: true while that tint cascade holds non-white texels. An empty glass
    // frame pays one clear per dirty layer to return to identity, then zero GPU cost
    // until glass returns.
    std::array<bool, ShadowMap::CASCADE_COUNT> m_tint_layer_dirty{};
    ShadowCascadeSchedule m_schedule;
    bool m_had_body = false;
    bool m_has_trees = true;
    struct Layer {
        std::uint64_t terrain, resize, shader;
        glm::mat4 matrix;
        glm::vec3 camera, forward, light;
        GLboolean cull;
        bool operator==(const Layer&) const = default;
    };
    std::array<std::optional<Layer>, ShadowMap::CASCADE_COUNT> m_layers{};
    std::optional<std::uint64_t> m_last_frame;
};

} // namespace Luminumbra::Rendering
