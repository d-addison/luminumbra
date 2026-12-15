#include "FroxelPass.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/AttributedGl.h"

#include "../FroxelGrid.h"
#include "../ShaderReflection.h"
#include "PassGlHelpers.h"
#include "core/Log.h"
#include "rendering/Camera.h"

#include <cmath>
#include <fstream>
#include <glad/glad.h>
#include <glm/gtc/matrix_transform.hpp>
#include <sstream>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

// Shared with the pipeline's luminance-meter compute stage.
Rhi::Program create_compute_program(const char* compute_source);

namespace {

// One initialization owns exactly two programs and two fixed-grid volumes.
// Unwind and every refusal release only resources created by this attempt.
struct PendingFroxelResources {
    Rhi::Program inject{};
    Rhi::Program integrate{};
    GLuint scatter = 0;
    GLuint integrated = 0;

    ~PendingFroxelResources() {
        if (scatter)
            glDeleteTextures(1, &scatter);
        if (integrated)
            glDeleteTextures(1, &integrated);
    }
};

bool ValidateLayout(const Rhi::Program& program, const ExpectedLayout& expected) {
    const ValidationResult result = ValidateReflectedLayout(program.reflected(), expected);
    if (!result.ok) {
        LUMINUMBRA_CORE_ERROR("[shader-reflect] {} -- {}", expected.pass_name, result.diagnostic);
    } else if (result.had_warning) {
        LUMINUMBRA_CORE_WARN("[shader-reflect] {} -- {}", expected.pass_name, result.diagnostic);
    }
    return result.ok;
}

} // namespace

// Program creation is the only link path; destroy resets these locations.
void FroxelPass::InjectUniforms::Cache(const Rhi::Program& program) noexcept {
    shadow_cascades = program.parameter_location("u_shadowCascades");
    shadow_tint_cascades = program.parameter_location("u_shadowTintCascades");
    shadow_tint_enabled = program.parameter_location("u_shadowTintEnabled");
    cascade_splits = program.parameter_location("u_cascadeSplits");
    inverse_view = program.parameter_location("u_inverseView");
    camera_pos = program.parameter_location("u_cameraPos");
    tan_half_fov_y = program.parameter_location("u_tanHalfFovY");
    aspect = program.parameter_location("u_aspect");
    sun_direction = program.parameter_location("u_sunDirection");
    sun_color = program.parameter_location("u_sunColor");
    ambient_color = program.parameter_location("u_ambientColor");
    base_density = program.parameter_location("u_baseDensity");
    base_height = program.parameter_location("u_baseHeight");
    density_falloff = program.parameter_location("u_densityFalloff");
    constexpr std::array names{"u_lightSpaceMatrices[0]",
                               "u_lightSpaceMatrices[1]",
                               "u_lightSpaceMatrices[2]",
                               "u_lightSpaceMatrices[3]"};
    for (std::size_t i = 0; i < names.size(); ++i) {
        light_space_matrices[i] = program.parameter_location(names[i]);
    }
}

FroxelPass::FroxelPass() = default;
FroxelPass::~FroxelPass() = default;

bool FroxelPass::ensure_initialized(const RenderContext& ctx,
                                    const std::filesystem::path& root_path) {
    if (m_initialization_state == InitializationState::Failed)
        return false;
    if (m_initialization_state == InitializationState::Uninitialized) {
        if (ctx.frozen_replay)
            return false;
        // Latch even an exception; only an explicit destroy permits a retry.
        m_initialization_state = InitializationState::Failed;
        PendingFroxelResources pending;
        // Lazy init: both kernels + both 3D volumes, together.
        auto load_comp = [&](const char* rel) -> Rhi::Program {
            Filesystem::ContentInput file(std::filesystem::path(root_path) / rel);
            if (!file) {
                LUMINUMBRA_CORE_ERROR("froxel: missing {}", rel);
                return {};
            }
            std::stringstream source;
            source << file.rdbuf();
            if (file.bad() || source.fail())
                return {};
            return create_compute_program(source.str().c_str());
        };
        pending.inject = load_comp("res/shaders/froxel_inject.comp");
        pending.integrate = load_comp("res/shaders/froxel_integrate.comp");
        if (!pending.inject || !pending.integrate) {
            LUMINUMBRA_CORE_ERROR("froxel: kernel compile failed; volumetrics disabled");
            return false;
        }
        pending.inject.label("shader.froxel_inject");
        pending.integrate.label("shader.froxel_integrate");
        ExpectedLayout inject_layout;
        inject_layout.pass_name = "froxel_inject";
        inject_layout.samplers = {{"u_shadowCascades", SamplerType::Sampler2DArray, -1},
                                  {"u_shadowTintCascades", SamplerType::Sampler2DArray, -1}};
        if (!ValidateLayout(pending.inject, inject_layout))
            return false;
        auto make_volume = [](GLuint& t, const char* label) -> bool {
            // The pending owner holds the name before labeling can allocate.
            glGenTextures(1, &t);
            if (t == 0)
                return false;
            glBindTexture(GL_TEXTURE_3D, t);
            glTexStorage3D(
                GL_TEXTURE_3D, 1, GL_RGBA16F, Froxel::kGridX, Froxel::kGridY, Froxel::kGridZ);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
            GLint immutable = GL_FALSE;
            glGetTexParameteriv(GL_TEXTURE_3D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
            PassGl::label_gl_object(GL_TEXTURE, t, label);
            glBindTexture(GL_TEXTURE_3D, 0);
            return immutable == GL_TRUE;
        };
        if (!make_volume(pending.scatter, "froxel.scatter") ||
            !make_volume(pending.integrated, "froxel.integrated")) {
            LUMINUMBRA_CORE_ERROR("froxel: volume allocation failed; volumetrics disabled");
            return false;
        }
        m_inject_program = std::move(pending.inject);
        m_integrate_program = std::move(pending.integrate);
        m_scatter_tex = std::exchange(pending.scatter, 0);
        m_integrated_tex = std::exchange(pending.integrated, 0);
        m_inject_uniforms.Cache(m_inject_program);
        m_initialization_state = InitializationState::Ready;
    }
    return true;
}

bool FroxelPass::prewarm(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.prewarm");
    // Same gates as the first injection: quality 0 is a zero-GL no-op, a latched failure
    // stays latched, and frozen replay never initializes.
    if (ctx.volumetric_quality <= 0) {
        return true;
    }
    return ensure_initialized(ctx, root_path);
}

bool FroxelPass::execute_inject(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.execute_inject");
    //  rendering: per-froxel media density + in-scatter into
    // the scatter volume, sampling the shadow depth AND the  tint cascade so
    // stained glass throws COLORED shafts. Quality 0 = zero-GL no-op.
    if (ctx.volumetric_quality <= 0) {
        return true;
    }
    if (!ensure_initialized(ctx, root_path)) {
        return false;
    }

    m_inject_program.use_for_replay();
    glBindImageTexture(0, m_scatter_tex, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.shadow_depth_array.id);
    glUniform1i(m_inject_uniforms.shadow_cascades, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.shadow_tint_array.id);
    glUniform1i(m_inject_uniforms.shadow_tint_cascades, 1);
    glUniform1i(m_inject_uniforms.shadow_tint_enabled, ctx.shadow_tint_array.id != 0 ? 1 : 0);
    if (ctx.light_space_matrices) {
        for (int i = 0; i < 4 && i < static_cast<int>(ctx.light_space_matrices->size()); ++i) {
            glUniformMatrix4fv(m_inject_uniforms.light_space_matrices[static_cast<std::size_t>(i)],
                               1,
                               GL_FALSE,
                               &(*ctx.light_space_matrices)[static_cast<std::size_t>(i)][0][0]);
        }
    }
    glUniform4fv(m_inject_uniforms.cascade_splits, 1, &ctx.cascade_splits[0]);
    const Camera& camera = *ctx.camera;
    const glm::mat4 inv_view = glm::inverse(camera.GetViewMatrix());
    glUniformMatrix4fv(m_inject_uniforms.inverse_view, 1, GL_FALSE, &inv_view[0][0]);
    glUniform3fv(m_inject_uniforms.camera_pos, 1, &camera.Position[0]);
    glUniform1f(m_inject_uniforms.tan_half_fov_y, std::tan(glm::radians(camera.Zoom) * 0.5f));
    glUniform1f(m_inject_uniforms.aspect,
                static_cast<float>(ctx.screen_width) / static_cast<float>(ctx.screen_height));
    // Toward-sun (sun-disc convention — matches the aerial pass's u_sunDirection).
    const glm::vec3 toward_sun = -ctx.sun.direction;
    glUniform3fv(m_inject_uniforms.sun_direction, 1, &toward_sun[0]);
    glUniform3fv(m_inject_uniforms.sun_color, 1, &ctx.sun.color[0]);
    glUniform3fv(m_inject_uniforms.ambient_color, 1, &ctx.sky_ambient_color[0]);
    // v1 media tuning (checkpoint-ratified): a gentle ground-hugging haze layer.
    glUniform1f(m_inject_uniforms.base_density, 0.012f);
    glUniform1f(m_inject_uniforms.base_height, 40.0f);
    glUniform1f(m_inject_uniforms.density_falloff, 0.05f);

    Luminumbra::Rendering::AttributedGl::Submit(glDispatchCompute,
                                                GLuint{Froxel::kGridX / 8},
                                                GLuint{Froxel::kGridY / 8 + 1},
                                                GLuint{Froxel::kGridZ});
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, 0);
    glActiveTexture(GL_TEXTURE0);
    return true;
}

void FroxelPass::execute_integrate(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.execute_integrate");
    //  rendering: front-to-back march of the scatter volume —
    // per-column accumulated in-scatter L + transmittance T.
    if (ctx.volumetric_quality <= 0 || m_initialization_state != InitializationState::Ready) {
        return;
    }
    m_integrate_program.use_for_replay();
    glBindImageTexture(0, m_scatter_tex, 0, GL_TRUE, 0, GL_READ_ONLY, GL_RGBA16F);
    glBindImageTexture(1, m_integrated_tex, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    Luminumbra::Rendering::AttributedGl::Submit(
        glDispatchCompute, GLuint{Froxel::kGridX / 8}, GLuint{Froxel::kGridY / 8 + 1}, GLuint{1});
    // The aerial composite samples the integrated volume as a texture.
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
    Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, 0);
}

void FroxelPass::destroy() {
    m_inject_program.reset();
    m_integrate_program.reset();
    if (m_scatter_tex) {
        glDeleteTextures(1, &m_scatter_tex);
        m_scatter_tex = 0;
    }
    if (m_integrated_tex) {
        glDeleteTextures(1, &m_integrated_tex);
        m_integrated_tex = 0;
    }
    m_inject_uniforms = {};
    m_initialization_state = InitializationState::Uninitialized;
}

} // namespace Luminumbra::Rendering
