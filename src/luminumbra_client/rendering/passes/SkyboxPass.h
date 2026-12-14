#pragma once

#include "../RenderContext.h"

#include <glad/glad.h>

#include <filesystem>
#include <memory>
#include <optional>

namespace Luminumbra::Rendering {

class Camera;
class Shader;

// Skybox render pass extracted from RenderPipeline. Owns the
// skybox shader and cube geometry; the pipeline keeps orchestration order,
// sun/moon state, stats collection, and the GPU timer issue/collect calls.
// also owns the optional screen-space weather overlay
// (weather_system.frag). The pipeline can defer the overlay so transparent
// water still blends over the sky before rain/fog composite over the full scene.
//
// converted to the RenderContext seam. execute and the
// weather overlay read frame state through a const RenderContext& (built by
// RenderPipeline::make_skybox_context) instead of RenderPipeline&. The cross-pass
// opaque-snapshot copy that the overlay used to perform via m_lighting_pass is
// RELOCATED to the RenderPipeline call site (done under the same guard, at the
// same sequence point); skybox_draws is bumped through ctx.skybox_draw_counter.
class SkyboxPass {
public:
    struct CallerState {
        GLboolean cull_enabled = GL_FALSE;
        static CallerState QueryExternal();
    };
    SkyboxPass();
    ~SkyboxPass();

    void init_shader(const std::filesystem::path& root_path);
    void init_geometry();
    void destroy_geometry();
    void reset_shader();

    // Shipping dispatch supplies known enable state; direct hosts preserve arbitrary state.
    void execute(const RenderContext& ctx,
                 const Camera& camera,
                 bool draw_weather_overlay,
                 const CallerState& caller);
    // Only the pipeline-owned reduced-resolution texture persists across frames.
    // Returns true when the composite can use the previous dome.
    bool execute_dome(const RenderContext& ctx,
                      const Camera& camera,
                      const CallerState& caller,
                      GLuint target);
    void invalidate_dome() {
        m_dome.reset();
    }

    void execute_external(const RenderContext& ctx,
                          const Camera& camera,
                          bool draw_weather_overlay = true);
    // Preserve the existing direct-call boundary for previews and pass consumers.
    void execute(const RenderContext& ctx, const Camera& camera, bool draw_weather_overlay = true) {
        return execute_external(ctx, camera, draw_weather_overlay);
    }
    void execute_weather_overlay(const RenderContext& ctx, const Camera& camera);

    const std::unique_ptr<Shader>& shader() const {
        return m_skybox_shader;
    }
    const std::unique_ptr<Shader>& weather_shader() const {
        return m_weather_shader;
    }
    u32 vao() const {
        return m_skybox_vao;
    }
    u32 vbo() const {
        return m_skybox_vbo;
    }

private:
    void execute_weather_overlay(const RenderContext& ctx,
                                 const Camera& camera,
                                 const glm::mat4& projection);

    struct DomeKey {
        std::uint64_t program;
        GLuint texture;
        glm::mat3 view;
        float zoom, near_plane, far_plane;
        int width, height, backdrop;
        glm::vec3 sun, moon;
        float intensity, illumination, day, animation_time, storm;
        bool lut_ready;
        GLuint sky_lut, transmittance;
        glm::vec2 scroll;
        float coverage, variation, plane_height, shadow;
        bool operator==(const DomeKey&) const = default;
    };
    std::optional<DomeKey> m_dome;
    std::unique_ptr<Shader> m_skybox_shader;
    std::unique_ptr<Shader> m_weather_shader;
    u32 m_skybox_vao = 0;
    u32 m_skybox_vbo = 0;
};

} // namespace Luminumbra::Rendering
