#pragma once

#include "../RenderContext.h"
#include "../RenderInputs.h"
#include "../ShadowCascadeSchedule.h"
#include "../ShadowMap.h"
#include "../rhi/ShadowDraw.h"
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
    using CallerState = Rhi::RasterState;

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
    // cascade. Bushes can refresh separately over retained depth and its light-space matrix.
    void set_cascade_update_intervals(const ShadowCascadeSchedule::Intervals& intervals) noexcept {
        m_schedule.set_intervals(intervals);
    }
    // Near plane and the far edge of each cascade, in metres; the last one is the shadow
    // distance. Kept across target recreation. A change re-renders every cascade, because
    // a skipped one would keep a matrix fitted to the old range.
    using CascadeSplits = std::array<float, ShadowMap::CASCADE_COUNT + 1>;
    void set_cascade_splits(const CascadeSplits& splits) {
        if (splits != m_cascade_splits)
            m_schedule.invalidate();
        m_cascade_splits = splits;
        restore_cascade_splits();
    }
    void restore_cascade_splits() {
        m_shadow_map.cascade_splits.assign(m_cascade_splits.begin(), m_cascade_splits.end());
    }
    const CascadeSplits& cascade_splits() const noexcept {
        return m_cascade_splits;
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
    Rhi::TextureHandle tint_texture_array() const {
        return m_shadow_map.targets.tint;
    }

private:
    void reset_bush_depth();
    // Empties every layer, which readers see as full light.
    void clear_to_lit(const std::vector<glm::mat4>& light_space_matrices,
                      const CallerState& caller);

    RenderResourceRegistry* m_registry = nullptr;
    ShadowMap m_shadow_map;
    CascadeSplits m_cascade_splits{0.1f, 15.0f, 40.0f, 100.0f, 250.0f};
    std::unique_ptr<Shader> m_shadow_shader;
    std::unique_ptr<Shader> m_caster_shader;
    std::function<void(Shader&, int)> m_tree_caster_draw;
    glm::vec3 m_tree_caster_camera{0.0f};
    float m_tree_caster_time = 0.0f;
    bool m_tree_casters_enabled = false;
    //  the tint cascade + its per-cascade FBO (color = tint layer,
    // depth = the SAME opaque depth layer, depth-test on / write off) + shader.
    std::unique_ptr<Shader> m_tint_shader;
    Rhi::ShadowParameters m_parameters;
    // Per layer: true while that tint cascade holds non-white texels. An empty glass
    // frame pays one clear per dirty layer to return to identity, then zero GPU cost
    // until glass returns.
    std::array<bool, ShadowMap::CASCADE_COUNT> m_tint_layer_dirty{};
    ShadowCascadeSchedule m_schedule;
    bool m_had_body = false;
    Rhi::ProgramHandle m_creature_program{};
    std::uint64_t m_creature_revision = 0;
    bool m_had_held = false;
    bool m_has_trees = true;
    struct Layer {
        std::uint64_t terrain, resize, shader;
        glm::mat4 matrix;
        glm::vec3 camera, forward, light;
        bool cull;
        bool operator==(const Layer&) const = default;
    };
    std::array<std::optional<Layer>, ShadowMap::CASCADE_COUNT> m_layers{};
    // Separate from terrain so motion and removal override an interval skip too.
    struct BushDepth {
        const GBufferPass* owner = nullptr;
        std::uint64_t revision = 0;
        std::uint64_t shader = 0;
        float time = 0;
        bool operator==(const BushDepth&) const = default;
    };
    std::array<BushDepth, kTreeCasterCascades> m_bushDepth{};
    Rhi::TextureHandle m_background{};
    int m_unusedBackgroundFrames = 0;
    std::optional<std::uint64_t> m_last_frame;
};

} // namespace Luminumbra::Rendering
