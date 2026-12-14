#include "LuminanceMeterPass.h"
#include "app/FrameAttribution.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/AttributedGl.h"

#include "PassGlHelpers.h"
#include "core/Log.h"
#include "rendering/Shader.h"

#include <fstream>
#include <sstream>

namespace Luminumbra::Rendering {

namespace {
// Matches the 512-byte info-log buffer the pass used before the shared factory.
constexpr std::size_t kLuminanceInfoLogChars = 511;
} // namespace

AttributedGl::Program create_compute_program(const char* compute_source) {
    auto result = CreateLegacyCachedComputeProgram(compute_source);
    if (result.failure == ComputeProgramFailure::Compile) {
        LUMINUMBRA_CORE_ERROR("Compute shader compilation failed: {}",
                              result.log.substr(0, kLuminanceInfoLogChars));
    } else if (result.failure == ComputeProgramFailure::Link) {
        LUMINUMBRA_CORE_ERROR("Compute program linking failed: {}",
                              result.log.substr(0, kLuminanceInfoLogChars));
    }
    return result.program;
}

LuminanceMeterPass::LuminanceMeterPass() = default;
LuminanceMeterPass::~LuminanceMeterPass() = default;

bool LuminanceMeterPass::ensure_reduce_program(const std::filesystem::path& root_path) {
    if (m_reduce_program == 0) {
        const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
        // Build the reduce kernel and 1-float SSBO during world-entry prewarm, or
        // lazily on the first metered frame when prewarm did not run.
        Filesystem::ContentInput file(root_path / "res/shaders/luminance_reduce.comp");
        if (!file) {
            LUMINUMBRA_CORE_ERROR("luminance_meter: missing res/shaders/luminance_reduce.comp");
            return false;
        }
        std::stringstream source;
        source << file.rdbuf();
        m_reduce_program = create_compute_program(source.str().c_str());
        if (m_reduce_program == 0) {
            LUMINUMBRA_CORE_ERROR("luminance_meter: compute compile failed; metering disabled");
            return false;
        }
        PassGl::label_gl_object(GL_PROGRAM, m_reduce_program, "shader.luminance_reduce");
        glGenBuffers(1, &m_reduce_ssbo);
        if (m_reduce_ssbo == 0) {
            Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_reduce_program);
            m_reduce_program = {};
            return false;
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_reduce_ssbo);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(float), nullptr, GL_DYNAMIC_COPY);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        PassGl::label_gl_object(GL_BUFFER, m_reduce_ssbo, "luminance_reduce.ssbo");
    }
    return true;
}

bool LuminanceMeterPass::prewarm(const RenderContext& ctx, const std::filesystem::path& root_path) {
    if (ctx.frozen_replay) {
        return false;
    }
    return ensure_reduce_program(root_path);
}

bool LuminanceMeterPass::execute(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL LuminanceMeterPass.execute");
    if (!ensure_reduce_program(root_path)) {
        return false;
    }
    Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_reduce_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.lit_scene_color.id);
    glUniform1i(glGetUniformLocation(m_reduce_program, "u_scene"), 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_reduce_ssbo);
    Luminumbra::Rendering::AttributedGl::Submit(glDispatchCompute, GLuint{1}, GLuint{1}, GLuint{1});
    // The ring's GPU->GPU copy must observe the SSBO write.
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, 0);
    if (m_readback.ensure(sizeof(float), 3) && m_readback.begin()) {
        m_readback.copy_region(m_reduce_ssbo, 0, 0, sizeof(float));
        m_readback.submit();
    }
    return true;
}

void LuminanceMeterPass::destroy() {
    if (m_reduce_program) {
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_reduce_program);
        m_reduce_program = {};
    }
    if (m_reduce_ssbo) {
        glDeleteBuffers(1, &m_reduce_ssbo);
        m_reduce_ssbo = 0;
    }
    m_readback.shutdown();
}

} // namespace Luminumbra::Rendering
