#include "../performance/shieldrt_gl_harness.h"
#include "ShaderFixture.gen.h"

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using namespace Rhi;
using namespace Rhi::Layouts::program_shader_block;

using Pixel = std::array<GLuint, 4>;
constexpr Pixel kDefaults{54, 70, 47, 11};
constexpr Pixel kEdited{72, 78, 54, 0};

class BlockTarget {
public:
    BlockTarget() {
        glCreateVertexArrays(1, &m_vao);
        glBindVertexArray(m_vao);
        glCreateTextures(GL_TEXTURE_2D, 1, &m_texture);
        glTextureStorage2D(m_texture, 1, GL_RGBA32UI, 1, 1);
        glCreateFramebuffers(1, &m_fbo);
        glNamedFramebufferTexture(m_fbo, GL_COLOR_ATTACHMENT0, m_texture, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        glViewport(0, 0, 1, 1);
    }
    ~BlockTarget() {
        glDeleteFramebuffers(1, &m_fbo);
        glDeleteTextures(1, &m_texture);
        glDeleteVertexArrays(1, &m_vao);
    }
    BlockTarget(const BlockTarget&) = delete;
    BlockTarget& operator=(const BlockTarget&) = delete;

    Pixel draw() const {
        Pixel pixel{};
        glClearNamedFramebufferuiv(m_fbo, GL_COLOR, 0, pixel.data());
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(0, 0, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixel.data());
        return pixel;
    }

private:
    GLuint m_vao = 0;
    GLuint m_texture = 0;
    GLuint m_fbo = 0;
};

struct Range {
    GLint buffer = 0;
    GLint64 start = 0;
    GLint64 size = 0;
    bool operator==(const Range&) const = default;

    std::vector<std::uint8_t> read() const {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        glGetNamedBufferSubData(static_cast<GLuint>(buffer),
                                static_cast<GLintptr>(start),
                                static_cast<GLsizeiptr>(size),
                                bytes.data());
        return bytes;
    }
};

Range bound(bool uniform) {
    Range result;
    glGetIntegeri_v(
        uniform ? GL_UNIFORM_BUFFER_BINDING : GL_SHADER_STORAGE_BUFFER_BINDING, 2, &result.buffer);
    glGetInteger64i_v(
        uniform ? GL_UNIFORM_BUFFER_START : GL_SHADER_STORAGE_BUFFER_START, 2, &result.start);
    glGetInteger64i_v(
        uniform ? GL_UNIFORM_BUFFER_SIZE : GL_SHADER_STORAGE_BUFFER_SIZE, 2, &result.size);
    return result;
}

// Keep the fence pending even when the software driver already completed readback.
class PendingFences {
public:
    PendingFences()
        : m_poll(std::exchange(glad_glClientWaitSync, pending)) {}
    ~PendingFences() {
        glad_glClientWaitSync = m_poll;
    }
    PendingFences(const PendingFences&) = delete;
    PendingFences& operator=(const PendingFences&) = delete;

private:
    static GLenum APIENTRY pending(GLsync, GLbitfield, GLuint64 timeout) {
        EXPECT_EQ(timeout, 0u);
        return GL_TIMEOUT_EXPIRED;
    }
    PFNGLCLIENTWAITSYNCPROC m_poll;
};

void RejectMalformedLayouts(const Program& program) {
    auto broken = expected_layout();
    if (!broken.abi.has_value())
        FAIL() << "Missing generated block layout";
    auto& members = broken.abi->resources.at(0).members;
    members.at(0).matrix_stride = 12;
    const auto column = ValidateReflectedLayout(program.reflected(), broken);
    EXPECT_FALSE(column.ok);
    EXPECT_NE(column.diagnostic.find("basis matrix_stride"), std::string::npos);
    members.at(0).matrix_stride = 16;
    members.at(2).offset = 49; // A single byte after enabled.
    const auto boolean = ValidateReflectedLayout(program.reflected(), broken);
    EXPECT_FALSE(boolean.ok);
    EXPECT_NE(boolean.diagnostic.find("gain offset"), std::string::npos);
}

void RejectPackedWrites(const ShaderBlock<Params>& params) {
    auto edited = params;
    constexpr auto packed = std::to_array<float>({1, 2, 3, 4, 5, 6, 7, 8, 9});
    const std::uint8_t one_byte = 0;
    EXPECT_FALSE(edited.write(&Params::basis, std::as_bytes(std::span(packed))));
    EXPECT_FALSE(edited.write(&Params::enabled, std::as_bytes(std::span(&one_byte, 1))));
    EXPECT_EQ(std::memcmp(&edited.values, &params.values, sizeof(Params)), 0);
}

void CheckDefaultRanges(const GpuFrameArena& arena, const Range& primary, const Range& storage) {
    EXPECT_GT(primary.start, 0);
    EXPECT_EQ(
        static_cast<std::size_t>(primary.start) % arena.alignment(GpuFrameArena::Use::Uniform), 0u);
    EXPECT_EQ(
        static_cast<std::size_t>(storage.start) % arena.alignment(GpuFrameArena::Use::Storage), 0u);
    ASSERT_EQ(primary.size, 96);
    ASSERT_EQ(storage.size, 32);
    EXPECT_EQ(primary.read(), ShaderBlock<Params>::resource().default_bytes);
    EXPECT_EQ(storage.read(), ShaderBlock<Samples>::resource().default_bytes);
}

TEST(ShaderAbi, BlockDefaultsAndRetirement) {
    const luminumbra_shieldrt::HiddenGlContext context("shader_block");
    ASSERT_TRUE(context.ready()) << context.error();
    std::cout << luminumbra_shieldrt::GlString(GL_RENDERER) << " "
              << luminumbra_shieldrt::GlString(GL_VERSION) << '\n';
    const BlockTarget target;
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    const std::string vertex = R"(#version 450 core
void main() {
    vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    gl_Position = vec4(p * 4.0 - 1.0, 0, 1);
})";
    std::ifstream input(LUMINUMBRA_SOURCE_ROOT "/test/fixtures/shaders/shader_block.frag");
    ASSERT_TRUE(input);
    const std::string fragment{std::istreambuf_iterator<char>(input), {}};
    std::string error;
    auto program = Program::graphics({vertex, fragment, {}, "shader_block", "shader_block"}, error);
    ASSERT_TRUE(program) << error;
    const auto validation = ValidateReflectedLayout(program.reflected(), expected_layout());
    ASSERT_TRUE(validation.ok) << validation.diagnostic;

    ASSERT_NO_FATAL_FAILURE(RejectMalformedLayouts(program));

    const ShaderBlock<Params> params(program);
    const ShaderBlock<Samples> samples(program);
    auto edited = params;
    auto data = samples;
    RejectPackedWrites(params);
    edited.values.basis[1].value[0] = 10;
    edited.values.weights[1].value = 7;
    edited.values.gain = 19;
    const std::uint32_t disabled = 0;
    ASSERT_TRUE(edited.write(&Params::enabled, std::as_bytes(std::span(&disabled, 1))));
    data.values.values[2] = 5;

    GpuFrameArena arena;
    ASSERT_TRUE(
        arena.initialize({.region_bytes = 4096, .frame_regions = 1, .overflow_regions = 1}));
    ASSERT_TRUE(arena.begin_frame());
    EXPECT_FALSE(ShaderBlockBinding(arena, params)); // Not current.
    EXPECT_EQ(arena.diagnostics().allocations, 0u);
    program.use();
    ASSERT_TRUE(arena.allocate(1, GpuFrameArena::Use::Vertex));
    Range primary, storage;
    {
        const ShaderBlockBinding uniform(arena, params);
        const ShaderBlockBinding ssbo(arena, samples);
        ASSERT_TRUE(uniform && ssbo);
        primary = bound(true);
        storage = bound(false);
        ASSERT_NO_FATAL_FAILURE(CheckDefaultRanges(arena, primary, storage));
        EXPECT_EQ(target.draw(), kDefaults);
        {
            const ShaderBlockBinding nested(arena, edited);
            const ShaderBlockBinding nested_data(arena, data);
            ASSERT_TRUE(nested && nested_data);
            EXPECT_EQ(target.draw(), kEdited);
        }
        EXPECT_EQ(bound(true), primary);
        EXPECT_EQ(bound(false), storage);
        EXPECT_EQ(target.draw(), kDefaults);
    }
    EXPECT_EQ(bound(true).buffer, 0);
    EXPECT_EQ(bound(false).buffer, 0);
    GLint generic = -1;
    glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &generic);
    EXPECT_EQ(generic, 0);
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
    EXPECT_EQ(generic, 0);
    ASSERT_TRUE(arena.end_frame());
    {
        const PendingFences busy;
        ASSERT_TRUE(arena.begin_frame());
        {
            const ShaderBlockBinding uniform(arena, edited);
            const ShaderBlockBinding ssbo(arena, data);
            ASSERT_TRUE(uniform && ssbo);
            EXPECT_NE(bound(true).buffer, primary.buffer);
            EXPECT_NE(bound(false).buffer, storage.buffer);
            EXPECT_EQ(arena.diagnostics().fallbacks, 2u);
            EXPECT_EQ(target.draw(), kEdited);
            EXPECT_EQ(primary.read(), params.resource().default_bytes);
        }
        ASSERT_TRUE(arena.end_frame());
        ASSERT_TRUE(arena.begin_frame());
        EXPECT_FALSE(ShaderBlockBinding(arena, params));
        EXPECT_FALSE(ShaderBlockBinding(arena, samples));
        EXPECT_EQ(arena.diagnostics().refusals, 2u);
        EXPECT_EQ(arena.diagnostics().fence_polls, 2u);
        EXPECT_EQ(arena.diagnostics().fence_waits, 0u);
        EXPECT_EQ(bound(true).buffer, 0);
        EXPECT_EQ(bound(false).buffer, 0);
        ASSERT_TRUE(arena.end_frame());
    }
    glFinish();
    ASSERT_TRUE(arena.begin_frame());
    ASSERT_TRUE(arena.allocate(1, GpuFrameArena::Use::Vertex));
    edited.values.enabled = 1;
    {
        const ShaderBlockBinding uniform(arena, edited);
        const ShaderBlockBinding ssbo(arena, data);
        ASSERT_TRUE(uniform && ssbo);
        EXPECT_EQ(bound(true), primary);
        EXPECT_EQ(bound(false), storage);
        EXPECT_EQ(target.draw(), (Pixel{72, 78, 54, 19}));
    }
    // A deleted current program remains alive in GL until unbound. The registry
    // must reject its stale handle before allocating another range.
    program.reset();
    EXPECT_FALSE(ShaderBlockBinding(arena, params));
    EXPECT_EQ(arena.diagnostics().allocations, 3u);
    glUseProgram(0);
    ASSERT_TRUE(arena.end_frame());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
