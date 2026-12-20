#pragma once

#include "luminumbra_client/rendering/passes/PostPass.h"

#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace Luminumbra::Test {
// File-backed programs for GL tests that do not link the client shader library.
namespace ProbeShaders {
inline std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    std::stringstream stream;
    stream << file.rdbuf();
    return stream.str();
}

inline std::string GetShaderInfoLog(GLuint shader) {
    GLint log_length = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
    if (log_length <= 1) {
        return {};
    }
    std::string log(static_cast<std::size_t>(log_length), '\0');
    glGetShaderInfoLog(shader, log_length, nullptr, log.data());
    return log;
}

inline std::string GetProgramInfoLog(GLuint program) {
    GLint log_length = 0;
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &log_length);
    if (log_length <= 1) {
        return {};
    }
    std::string log(static_cast<std::size_t>(log_length), '\0');
    glGetProgramInfoLog(program, log_length, nullptr, log.data());
    return log;
}

inline GLuint CompileShader(const std::filesystem::path& path, GLenum type) {
    const std::string source = ReadTextFile(path);
    if (source.empty()) {
        ADD_FAILURE() << "Shader source is missing or empty: " << path.string();
        return 0;
    }

    const char* source_ptr = source.c_str();
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source_ptr, nullptr);
    glCompileShader(shader);

    GLint success = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (success != GL_TRUE) {
        ADD_FAILURE() << "Shader failed to compile: " << path.string() << "\n"
                      << GetShaderInfoLog(shader);
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

inline GLuint LinkProgram(const std::filesystem::path& vert, const std::filesystem::path& frag) {
    GLuint vertex = CompileShader(vert, GL_VERTEX_SHADER);
    GLuint fragment = CompileShader(frag, GL_FRAGMENT_SHADER);
    if (vertex == 0 || fragment == 0) {
        if (vertex != 0)
            glDeleteShader(vertex);
        if (fragment != 0)
            glDeleteShader(fragment);
        return 0;
    }

    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    GLint success = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    if (success != GL_TRUE) {
        ADD_FAILURE() << frag.string() << " failed to link\n" << GetProgramInfoLog(program);
        glDeleteProgram(program);
        return 0;
    }

    return program;
}
} // namespace ProbeShaders

// Reuse the program and float target across a sequence of draws in one GL context.
// A one-texel input can also supply a uniform colour to a full-frame capture.
class DisplayProbe {
public:
    using Grade = Rendering::PostPass::Grade;
    enum class Surface {
        Geometry,
        Sky
    };

    explicit DisplayProbe(int width = 1, int height = 1)
        : width_(width)
        , height_(height) {
        const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
        program_ = ProbeShaders::LinkProgram(root / "res/shaders/fullscreen_tri.vert",
                                             root / "res/shaders/post.frag");
        if (!program_)
            return;
        glCreateVertexArrays(1, &vao_);
        glCreateTextures(GL_TEXTURE_2D, 1, &input_);
        glTextureStorage2D(input_, 1, GL_RGBA32F, 1, 1);
        glCreateTextures(GL_TEXTURE_2D, 1, &depth_);
        glTextureStorage2D(depth_, 1, GL_R32F, 1, 1);
        glClearTexImage(depth_, 0, GL_RED, GL_FLOAT, nullptr);
        glCreateTextures(GL_TEXTURE_2D, 1, &output_);
        glTextureStorage2D(output_, 1, GL_RGBA32F, width_, height_);
        glCreateFramebuffers(1, &fbo_);
        glNamedFramebufferTexture(fbo_, GL_COLOR_ATTACHMENT0, output_, 0);
        EXPECT_EQ(glCheckNamedFramebufferStatus(fbo_, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        // Keep the inactive volume sampler off both 2D units. Bloom and the LUT
        // stay disabled by the production shader's initializers.
        glProgramUniform1i(program_, glGetUniformLocation(program_, "u_scene"), 0);
        glProgramUniform1i(program_, glGetUniformLocation(program_, "u_lookLut"), 1);
        glProgramUniform1i(program_, glGetUniformLocation(program_, "u_sceneDepth"), 2);
    }
    DisplayProbe(const DisplayProbe&) = delete;
    DisplayProbe& operator=(const DisplayProbe&) = delete;
    ~DisplayProbe() {
        glDeleteFramebuffers(1, &fbo_);
        glDeleteTextures(1, &output_);
        glDeleteTextures(1, &depth_);
        glDeleteTextures(1, &input_);
        glDeleteVertexArrays(1, &vao_);
        glDeleteProgram(program_);
    }

    static void setGrade(GLuint program, const Grade& grade) {
        const auto scalar = [program](const char* name, float value) {
            glProgramUniform1f(program, glGetUniformLocation(program, name), value);
        };
        const auto tint = [program](const char* name, const glm::vec3& value) {
            glProgramUniform3fv(
                program, glGetUniformLocation(program, name), 1, glm::value_ptr(value));
        };
        scalar("u_exposure", grade.exposure);
        scalar("u_saturation", grade.saturation);
        scalar("u_contrast", grade.contrast);
        tint("u_lightWarmth", grade.warmth);
        tint("u_shadowTint", grade.shadow_tint);
        tint("u_highlightTint", grade.highlight_tint);
        scalar("u_splitToneStrength", grade.split_tone_strength);
    }

    GLuint solid(const glm::vec4& hdr) const {
        if (!input_)
            return 0;
        glClearTexImage(input_, 0, GL_RGBA, GL_FLOAT, glm::value_ptr(hdr));
        return input_;
    }

    glm::vec4 pixel(const glm::vec4& hdr,
                    const Grade& grade = {},
                    Surface surface = Surface::Geometry) const {
        glm::vec4 result{};
        present(solid(hdr), std::span(&result, 1), grade, surface);
        return result;
    }

    void present(GLuint scene,
                 std::span<glm::vec4> pixels,
                 const Grade& grade = {},
                 Surface surface = Surface::Geometry) const {
        ASSERT_EQ(pixels.size(), pixelCount());
        draw(scene, GL_RGBA, GL_FLOAT, pixels.data(), grade, surface);
    }

    std::vector<unsigned char> bytes(GLuint scene,
                                     GLenum format,
                                     const Grade& grade = {},
                                     Surface surface = Surface::Geometry) const {
        std::vector<unsigned char> pixels(pixelCount() * (format == GL_RGB ? 3u : 4u));
        draw(scene, format, GL_UNSIGNED_BYTE, pixels.data(), grade, surface);
        return pixels;
    }

private:
    std::size_t pixelCount() const {
        return static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    }

    void draw(GLuint scene,
              GLenum format,
              GLenum type,
              void* pixels,
              const Grade& grade,
              Surface surface) const {
        ASSERT_TRUE(format == GL_RGB || format == GL_RGBA);
        ASSERT_NE(program_, 0u);
        GLint program, vao, draw_fbo, read_fbo, active, texture, depth, viewport[4];
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glBindTexture(GL_TEXTURE_2D, scene);
        glActiveTexture(GL_TEXTURE2);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &depth);
        glBindTexture(GL_TEXTURE_2D, depth_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glViewport(0, 0, width_, height_);
        glBindVertexArray(vao_);
        glUseProgram(program_);
        setGrade(program_, grade);
        glUniform1i(glGetUniformLocation(program_, "u_skyDomeUngraded"), surface == Surface::Sky);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        GLint alignment;
        glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width_, height_, format, type, pixels);
        glPixelStorei(GL_PACK_ALIGNMENT, alignment);

        // The next sample often continues drawing with the caller's scene shader.
        glUseProgram(static_cast<GLuint>(program));
        glBindVertexArray(static_cast<GLuint>(vao));
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fbo));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(depth));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture));
        glActiveTexture(static_cast<GLenum>(active));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    int width_, height_;
    GLuint program_ = 0, vao_ = 0, fbo_ = 0, input_ = 0, output_ = 0, depth_ = 0;
};

} // namespace Luminumbra::Test
