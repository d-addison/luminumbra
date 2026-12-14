#include "HizPyramidPass.h"
#include "../HizPyramidReference.h"
#include "FoliagePass.h"
#include "LuminanceMeterPass.h"
#include "PassGlHelpers.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/AttributedGl.h"

#include <cstdint>
#include <filesystem>
#include <sstream>

namespace Luminumbra::Rendering {

namespace {
constexpr GLuint kWorkgroupSize = 8; // Matches local_size_x and local_size_y in hiz_pyramid.comp.
constexpr const char* kShaderPath = "res/shaders/hiz_pyramid.comp";
} // namespace

bool HizPyramidPass::ensure_program(const std::filesystem::path& root_path) {
    if (m_program != 0) {
        return true;
    }
    const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
    const Filesystem::ContentInput file(root_path / kShaderPath);
    if (!file) {
        LUMINUMBRA_CORE_ERROR("hiz_pyramid: missing {}", kShaderPath);
        return false;
    }
    std::stringstream source;
    source << file.rdbuf();
    m_program = create_compute_program(source.str().c_str());
    if (m_program == 0) {
        LUMINUMBRA_CORE_ERROR("hiz_pyramid: compute compile failed; pass disabled for this frame");
        return false;
    }
    PassGl::label_gl_object(GL_PROGRAM, m_program, "shader.hiz_pyramid");
    m_uniforms.src_level = glGetUniformLocation(m_program, "u_src_level");
    m_uniforms.src_size = glGetUniformLocation(m_program, "u_src_size");
    m_uniforms.dst_size = glGetUniformLocation(m_program, "u_dst_size");
    m_uniforms.copy = glGetUniformLocation(m_program, "u_copy");
    return true;
}

bool HizPyramidPass::ensure_pyramid(std::uint32_t width, std::uint32_t height) {
    if (m_pyramid != 0 && m_width == width && m_height == height) {
        return true;
    }
    if (m_pyramid != 0) {
        glDeleteTextures(1, &m_pyramid);
        m_pyramid = 0;
        m_level_count = 0;
    }
    const std::uint32_t levels = Hiz::LevelCount(width, height);
    GLuint texture = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &texture);
    if (texture == 0) {
        return false;
    }
    glTextureStorage2D(texture,
                       static_cast<GLsizei>(levels),
                       GL_R32F,
                       static_cast<GLsizei>(width),
                       static_cast<GLsizei>(height));
    // A new texture has zero immutable levels until storage succeeds. Query
    // this object directly so unrelated GL errors cannot affect the decision.
    GLint allocated_levels = 0;
    glGetTextureParameteriv(texture, GL_TEXTURE_IMMUTABLE_LEVELS, &allocated_levels);
    if (allocated_levels != static_cast<GLint>(levels)) {
        glDeleteTextures(1, &texture);
        return false;
    }
    // Only texelFetch and image access read the pyramid; no filtering applies.
    glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    PassGl::label_gl_object(GL_TEXTURE, texture, "hiz_pyramid.texture");
    m_pyramid = texture;
    m_width = width;
    m_height = height;
    m_level_count = levels;
    return true;
}

bool HizPyramidPass::prewarm(const std::filesystem::path& root_path) {
    if (!m_enabled) {
        return false;
    }
    return ensure_program(root_path);
}

HizPyramidPass::Status HizPyramidPass::execute(const Input& input,
                                               const std::filesystem::path& root_path,
                                               const GpuPassTimer* timer) {
    LUMIN_PROFILE_ZONE_N("GL HizPyramidPass.execute");
    if (!m_enabled) {
        return Status::Disabled;
    }
    if (input.depth_texture == 0 || input.width == 0 || input.height == 0) {
        return Status::Failed;
    }
    if (!ensure_program(root_path) || !ensure_pyramid(input.width, input.height)) {
        return Status::Failed;
    }

    const PassGl::ScopedDebugGroup group("hiz_pyramid");
    if (timer != nullptr) {
        timer->begin();
    }
    AttributedGl::UseProgram(glUseProgram, m_program);
    for (std::uint32_t level = 0; level < m_level_count; ++level) {
        const Hiz::Extent destination = Hiz::LevelExtent(m_width, m_height, level);
        const bool copy = level == 0;
        const Hiz::Extent source =
            copy ? Hiz::Extent{m_width, m_height} : Hiz::LevelExtent(m_width, m_height, level - 1);
        // Sampler: the scene depth for level 0, otherwise the previous pyramid level.
        // DSA binding keeps this pass off the active texture unit selector.
        glBindTextureUnit(0, copy ? input.depth_texture : m_pyramid);
        glBindImageTexture(
            0, m_pyramid, static_cast<GLint>(level), GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
        glUniform1i(m_uniforms.src_level, copy ? 0 : static_cast<GLint>(level - 1));
        glUniform2i(m_uniforms.src_size,
                    static_cast<GLint>(source.width),
                    static_cast<GLint>(source.height));
        glUniform2i(m_uniforms.dst_size,
                    static_cast<GLint>(destination.width),
                    static_cast<GLint>(destination.height));
        glUniform1i(m_uniforms.copy, copy ? 1 : 0);
        AttributedGl::Submit(glDispatchCompute,
                             (destination.width + kWorkgroupSize - 1) / kWorkgroupSize,
                             (destination.height + kWorkgroupSize - 1) / kWorkgroupSize,
                             GLuint{1});
        // The next level fetches what this one stored through an image.
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    }
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
    glBindTextureUnit(0, 0);
    AttributedGl::UseProgram(glUseProgram, 0);
    if (timer != nullptr) {
        timer->end();
    }
    return Status::Built;
}

void HizPyramidPass::destroy() {
    if (m_program) {
        AttributedGl::DeleteProgram(glDeleteProgram, m_program);
        m_program = {};
    }
    if (m_pyramid != 0) {
        glDeleteTextures(1, &m_pyramid);
        m_pyramid = 0;
    }
    m_width = 0;
    m_height = 0;
    m_level_count = 0;
    m_uniforms = {};
}

} // namespace Luminumbra::Rendering
