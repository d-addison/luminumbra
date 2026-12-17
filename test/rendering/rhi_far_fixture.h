#pragma once

#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "rendering/Shader.h"
#include "rhi_migration_capture.h"

#include <array>
#include <utility>

namespace Luminumbra::TestSupport::Far {
struct Sources {
    std::filesystem::path directory = CreateUniqueTempDirectory("rhi_far_");

    Rendering::Shader compile(const char* vertex, const char* fragment) const {
        const auto vs = directory / "far.vert", fs = directory / "far.frag";
        std::ofstream(vs) << vertex;
        std::ofstream(fs) << fragment;
        return Rendering::Shader(vs.string().c_str(), fs.string().c_str());
    }
    ~Sources() {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
};

inline GLuint binding(GLenum name) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    return static_cast<GLuint>(value);
}

inline void store(MigrationCapture& capture,
                  const std::string& label,
                  GLuint buffer,
                  std::size_t offset,
                  std::size_t size,
                  unsigned stride) {
    ASSERT_NE(buffer, 0u);
    ASSERT_GT(size, 0u);
    ASSERT_EQ(size % stride, 0u);
    std::vector<std::byte> data(size);
    glGetNamedBufferSubData(
        buffer, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size), data.data());
    capture.plane(label,
                  static_cast<unsigned>(size / stride),
                  1,
                  "stride" + std::to_string(stride),
                  size,
                  data);
}

constexpr unsigned width = 32, height = 16;
struct Pixels {
    std::array<std::uint32_t, width * height> color{}, material{};
    std::array<float, width * height> depth{};
    bool operator==(const Pixels&) const = default;

    void read(MigrationCapture& capture, const std::string& label) {
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, color.data());
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        glReadPixels(0, 0, width, height, GL_RED_INTEGER, GL_UNSIGNED_INT, material.data());
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        capture.plane(
            label + "_color", width, height, "RGBA8", width * 4, std::as_bytes(std::span(color)));
        capture.plane(label + "_material",
                      width,
                      height,
                      "R32UI",
                      width * 4,
                      std::as_bytes(std::span(material)));
        capture.plane(
            label + "_depth", width, height, "D32F", width * 4, std::as_bytes(std::span(depth)));
    }
};

struct Target {
    GLuint fbo = 0;
    std::array<GLuint, 3> images{};
    Target() {
        glCreateFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glCreateTextures(GL_TEXTURE_2D, 3, images.data());
        constexpr GLenum formats[]{GL_RGBA8, GL_R32UI, GL_DEPTH_COMPONENT32F};
        constexpr GLenum slots[]{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_DEPTH_ATTACHMENT};
        for (unsigned i = 0; i < 3; ++i) {
            glTextureStorage2D(images[i], 1, formats[i], width, height);
            glNamedFramebufferTexture(fbo, slots[i], images[i], 0);
        }
        glDrawBuffers(2, slots);
        EXPECT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, width, height);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        clear();
    }
    void clear() const {
        constexpr float zero[4]{};
        constexpr GLuint empty[4]{};
        glClearBufferfv(GL_COLOR, 0, zero);
        glClearBufferuiv(GL_COLOR, 1, empty);
        glClearBufferfv(GL_DEPTH, 0, zero);
    }
    ~Target() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(3, images.data());
    }
};

void legacy(MigrationCapture& capture, unsigned& draws);
} // namespace Luminumbra::TestSupport::Far
