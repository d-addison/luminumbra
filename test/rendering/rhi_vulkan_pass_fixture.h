#pragma once

#include "../performance/shieldrt_gl_harness.h"
#include "compute_readback.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "rendering/Shader.h"
#include "rendering/ShaderSource.h"
#include "rendering/rhi/GraphicsDevice.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

// One OpenGL context beside one Vulkan device, for tests that run a production pass
// on both from the same inputs.
namespace VulkanTest {
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using Rhi::Gl::Resources;

inline constexpr int width = 16;
inline constexpr int height = 8;
inline constexpr std::size_t bytes = width * height * 4;
using Pixels = std::array<unsigned char, bytes>;
inline constexpr std::array<float, 20> corners{-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                               -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};

// Different in every corner, so a flipped or shifted image cannot pass.
inline Pixels pattern(unsigned seed) {
    Pixels result{};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            auto* texel = &result[static_cast<std::size_t>(y * width + x) * 4];
            texel[0] = static_cast<unsigned char>(40 + x * 9 + seed);
            texel[1] = static_cast<unsigned char>(30 + y * 22);
            texel[2] = static_cast<unsigned char>(90 + ((x * 5 + y * 11 + seed) % 60));
            texel[3] = 255;
        }
    return result;
}

inline Pixels solid(unsigned char red) {
    Pixels result{};
    for (std::size_t i = 0; i < bytes; i += 4)
        result[i] = red;
    return result;
}

inline void expect_near(const Pixels& vulkan, const Pixels& gl, int tolerance, const char* what) {
    int worst = 0;
    std::size_t where = 0;
    for (std::size_t i = 0; i < bytes; ++i)
        if (const int difference = std::abs(int(vulkan[i]) - int(gl[i])); difference > worst) {
            worst = difference;
            where = i;
        }
    testing::Test::RecordProperty(std::string(what) + "_worst_level", worst);
    EXPECT_LE(worst, tolerance) << what << " at x " << where / 4 % width << " y "
                                << where / 4 / width << " channel " << where % 4;
}

// A result with no variation from row to row would hide a vertical flip.
inline void expect_vertical_detail(const Pixels& pixels, const char* what) {
    int most = 0;
    const std::size_t last = bytes - width * 4;
    for (std::size_t i = 0; i < width * 4; ++i)
        most = std::max(most, std::abs(int(pixels[i]) - int(pixels[last + i])));
    EXPECT_GT(most, 8) << what << " must differ between its first and last row";
}

// One OpenGL context and one Vulkan device holding the same images.
class RhiVulkanPass : public testing::Test {
protected:
    void SetUp() override {
        gl = std::make_unique<luminumbra_shieldrt::HiddenGlContext>("vulkan parity");
        ASSERT_TRUE(gl->ready()) << gl->error();
        RecordProperty("gl_renderer", luminumbra_shieldrt::GlString(GL_RENDERER));
        auto made = VulkanTest::validated();
        ASSERT_TRUE(made.device) << joined(made.snapshot);
        RecordProperty("vulkan_adapter", made.snapshot.adapter.name);
        vulkan = std::move(made.device);
        draws = std::make_unique<Vk::FullscreenDevice>(*vulkan);

        glDisable(GL_DITHER);
        glCreateVertexArrays(1, &vertex_array);
        glCreateBuffers(1, &vertex_buffer);
        glNamedBufferStorage(vertex_buffer, sizeof(corners), corners.data(), 0);
        glVertexArrayVertexBuffer(vertex_array, 0, vertex_buffer, 0, 5 * sizeof(float));
        for (GLuint attribute : {0u, 1u}) {
            glEnableVertexArrayAttrib(vertex_array, attribute);
            glVertexArrayAttribBinding(vertex_array, attribute, 0);
            glVertexArrayAttribFormat(vertex_array,
                                      attribute,
                                      attribute ? 2 : 3,
                                      GL_FLOAT,
                                      GL_FALSE,
                                      attribute * 3 * sizeof(float));
        }
        quad = Resources::import_geometry(registry, "quad", vertex_array);
        ASSERT_TRUE(draws->bind_quad(quad, corners));
    }

    void TearDown() override {
        draws.reset();
        drawn.Release();
        VulkanTest::expect_clean(vulkan, bad_shaders);
        registry.reset();
        if (!gl || !gl->ready())
            return;
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteBuffers(1, &vertex_buffer);
        glDeleteVertexArrays(1, &vertex_array);
    }

    // How many shaders the test gives to Vulkan that must not compile.
    std::ptrdiff_t bad_shaders = 0;

    Rhi::TextureHandle image(const char* name,
                             const Pixels& pixels,
                             Vk::Filter filter = Vk::Filter::Linear,
                             Vk::Wrap wrap = Vk::Wrap::Clamp) {
        const GLint gl_filter = filter == Vk::Filter::Linear ? GL_LINEAR : GL_NEAREST;
        const GLint gl_wrap = wrap == Vk::Wrap::Repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        GLuint texture = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &texture);
        names.push_back(texture);
        glTextureStorage2D(texture, 1, GL_RGBA8, width, height);
        glTextureSubImage2D(
            texture, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, gl_filter);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, gl_filter);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_S, gl_wrap);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_T, gl_wrap);
        const auto handle = Resources::import_texture(registry, name, texture);

        Diligent::TextureDesc desc;
        desc.Name = name;
        desc.Type = Diligent::RESOURCE_DIM_TEX_2D;
        desc.Width = width;
        desc.Height = height;
        desc.Format = Diligent::TEX_FORMAT_RGBA8_UNORM;
        desc.BindFlags = Diligent::BIND_SHADER_RESOURCE;
        desc.Usage = Diligent::USAGE_IMMUTABLE;
        Diligent::TextureSubResData level(pixels.data(), width * 4);
        const Diligent::TextureData data(&level, 1);
        Diligent::RefCntAutoPtr<Diligent::ITexture> copy;
        vulkan->device().CreateTexture(desc, &data, &copy);
        EXPECT_TRUE(copy) << name;
        if (copy)
            draws->bind_texture(handle, *copy, filter, wrap);
        return handle;
    }

    Rhi::TargetHandle output(const char* name) {
        glCreateTextures(GL_TEXTURE_2D, 1, &target);
        names.push_back(target);
        glTextureStorage2D(target, 1, GL_RGBA8, width, height);
        glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
        glCreateFramebuffers(1, &framebuffer);
        glNamedFramebufferTexture(framebuffer, GL_COLOR_ATTACHMENT0, target, 0);
        const auto handle = Resources::import_target(registry, name, framebuffer);
        drawn = vulkan->create_target(name, width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
        EXPECT_TRUE(drawn);
        if (drawn) {
            draws->bind_target(handle, *drawn);
            clear(*drawn, 0);
        }
        return handle;
    }

    void clear(Diligent::ITexture& texture, float value) {
        const float color[] = {value, value, value, value};
        auto* view = texture.GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
        auto& context = vulkan->context();
        constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        context.SetRenderTargets(1, &view, nullptr, transition);
        context.ClearRenderTarget(view, color, transition);
        context.SetRenderTargets(0, nullptr, nullptr, transition);
    }

    void add(const Shader& shader) {
        std::string vertex, fragment, error;
        ASSERT_TRUE(LoadShaderSource(shader.VertexPath().c_str(), vertex, error)) << error;
        ASSERT_TRUE(LoadShaderSource(shader.FragmentPath().c_str(), fragment, error)) << error;
        ASSERT_TRUE(draws->add_program(shader.handle(), vertex, fragment, error)) << error;
    }

    Pixels gl_pixels() const {
        Pixels result{};
        ComputeTest::ReadTexture(
            target, 0, GL_RGBA, GL_UNSIGNED_BYTE, result.data(), sizeof(result));
        return result;
    }
    Pixels vulkan_pixels(Diligent::ITexture& texture) {
        Pixels result{};
        const auto pixels = vulkan->read(texture, 4);
        EXPECT_EQ(pixels.size(), bytes);
        if (pixels.size() == bytes)
            std::transform(pixels.begin(), pixels.end(), result.begin(), [](std::byte value) {
                return std::to_integer<unsigned char>(value);
            });
        return result;
    }

    std::unique_ptr<luminumbra_shieldrt::HiddenGlContext> gl;
    std::unique_ptr<Vk::DeviceVk> vulkan;
    std::unique_ptr<Vk::FullscreenDevice> draws;
    RenderResourceRegistry registry;
    Rhi::GeometryHandle quad;
    GLuint vertex_array = 0, vertex_buffer = 0, framebuffer = 0, target = 0;
    std::vector<GLuint> names;
    Diligent::RefCntAutoPtr<Diligent::ITexture> drawn;
};
} // namespace VulkanTest
