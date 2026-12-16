#include "ui/gl3/RmlUi_Renderer_GL3.h"

#include <gtest/gtest.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/SystemInterface.h>
#include <RmlUi/Core/Vertex.h>

#include "app/MenuScreens.h"
#include "rendering/rhi/AsyncReadbackRing.h"
#include "rendering/rhi/ImGuiBackend.h"
#include "rendering/rhi/gl/FrameBuffers.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <imgui.h>
#include <memory>
#include <string>
#include <thread>

namespace {
class QuietSystem final : public Rml::SystemInterface {
public:
    bool LogMessage(Rml::Log::Type, const Rml::String&) override {
        return true;
    }
};

class GlFailureInjection {
public:
    bool fail_framebuffers = false;
    bool fail_storage = false;
    bool pending_storage_error = false;
    unsigned framebuffer_failures = 0;
    unsigned storage_failures = 0;
    unsigned stale_errors = 0;
    unsigned error_queries = 0;
    unsigned draws = 0;
    unsigned clears = 0;
    unsigned stencil_clears = 0;
    unsigned default_framebuffer_binds = 0;
    GLuint last_texture = 0;
    // Each test uses fewer than 32 draws or names of each object type.
    std::array<GLint, 32> draw_framebuffers{};
    std::array<GLuint, 32> framebuffers{};
    std::array<GLuint, 32> textures{};
    std::array<GLuint, 32> renderbuffers{};

    GlFailureInjection() {
        active() = this;
        glDisable(GL_DEBUG_OUTPUT);
        glad_glGenFramebuffers = GenFramebuffers;
        glad_glTexImage2D = TexImage2D;
        glad_glGetError = GetError;
        glad_glDrawElements = DrawElements;
        glad_glClear = Clear;
        glad_glGenTextures = GenTextures;
        glad_glGenRenderbuffers = GenRenderbuffers;
        glad_glBindFramebuffer = BindFramebuffer;
    }
    ~GlFailureInjection() {
        glad_glGenFramebuffers = gen_framebuffers;
        glad_glTexImage2D = tex_image;
        glad_glGetError = get_error;
        glad_glDrawElements = draw_elements;
        glad_glClear = clear;
        glad_glGenTextures = gen_textures;
        glad_glGenRenderbuffers = gen_renderbuffers;
        glad_glBindFramebuffer = bind_framebuffer;
        active() = nullptr;
        if (debug_enabled) {
            glEnable(GL_DEBUG_OUTPUT);
        }
    }
    GlFailureInjection(const GlFailureInjection&) = delete;
    GlFailureInjection& operator=(const GlFailureInjection&) = delete;

    void ResetCounters() {
        draws = 0;
        clears = 0;
        stencil_clears = 0;
        default_framebuffer_binds = 0;
    }

private:
    PFNGLGENFRAMEBUFFERSPROC gen_framebuffers = glad_glGenFramebuffers;
    PFNGLTEXIMAGE2DPROC tex_image = glad_glTexImage2D;
    PFNGLGETERRORPROC get_error = glad_glGetError;
    PFNGLDRAWELEMENTSPROC draw_elements = glad_glDrawElements;
    PFNGLCLEARPROC clear = glad_glClear;
    PFNGLGENTEXTURESPROC gen_textures = glad_glGenTextures;
    PFNGLGENRENDERBUFFERSPROC gen_renderbuffers = glad_glGenRenderbuffers;
    PFNGLBINDFRAMEBUFFERPROC bind_framebuffer = glad_glBindFramebuffer;
    GLboolean debug_enabled = glIsEnabled(GL_DEBUG_OUTPUT);
    std::size_t framebuffer_count = 0;
    std::size_t texture_count = 0;
    std::size_t renderbuffer_count = 0;

    static GlFailureInjection*& active() {
        static GlFailureInjection* injection = nullptr;
        return injection;
    }
    static void Record(std::array<GLuint, 32>& names, std::size_t& count, GLuint name) {
        EXPECT_LT(count, names.size());
        if (count < names.size()) {
            names[count++] = name;
        }
    }
    static void APIENTRY GenFramebuffers(GLsizei count, GLuint* names) {
        auto& injection = *active();
        if (injection.fail_framebuffers) {
            for (GLsizei index = 0; index < count; ++index) {
                names[index] = 0;
            }
            ++injection.framebuffer_failures;
            return;
        }
        injection.gen_framebuffers(count, names);
        for (GLsizei index = 0; index < count; ++index) {
            Record(injection.framebuffers, injection.framebuffer_count, names[index]);
        }
    }
    static void APIENTRY TexImage2D(GLenum target,
                                    GLint level,
                                    GLint format,
                                    GLsizei width,
                                    GLsizei height,
                                    GLint border,
                                    GLenum pixel_format,
                                    GLenum pixel_type,
                                    const void* data) {
        auto& injection = *active();
        if (injection.fail_storage) {
            injection.pending_storage_error = true;
            ++injection.storage_failures;
            return;
        }
        injection.tex_image(
            target, level, format, width, height, border, pixel_format, pixel_type, data);
    }
    static GLenum APIENTRY GetError() {
        auto& injection = *active();
        ++injection.error_queries;
        if (injection.pending_storage_error) {
            injection.pending_storage_error = false;
            return GL_OUT_OF_MEMORY;
        }
        if (injection.stale_errors > 0) {
            --injection.stale_errors;
            return GL_INVALID_OPERATION;
        }
        return injection.get_error();
    }
    static void APIENTRY DrawElements(GLenum mode,
                                      GLsizei count,
                                      GLenum type,
                                      const void* indices) {
        auto& injection = *active();
        EXPECT_LT(injection.draws, injection.draw_framebuffers.size());
        if (injection.draws < injection.draw_framebuffers.size()) {
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &injection.draw_framebuffers[injection.draws]);
        }
        ++injection.draws;
        injection.draw_elements(mode, count, type, indices);
    }
    static void APIENTRY Clear(GLbitfield bits) {
        auto& injection = *active();
        ++injection.clears;
        if ((bits & GL_STENCIL_BUFFER_BIT) != 0) {
            ++injection.stencil_clears;
        }
        injection.clear(bits);
    }
    static void APIENTRY GenTextures(GLsizei count, GLuint* names) {
        auto& injection = *active();
        injection.gen_textures(count, names);
        for (GLsizei index = 0; index < count; ++index) {
            injection.last_texture = names[index];
            Record(injection.textures, injection.texture_count, names[index]);
        }
    }
    static void APIENTRY GenRenderbuffers(GLsizei count, GLuint* names) {
        auto& injection = *active();
        injection.gen_renderbuffers(count, names);
        for (GLsizei index = 0; index < count; ++index) {
            Record(injection.renderbuffers, injection.renderbuffer_count, names[index]);
        }
    }
    static void APIENTRY BindFramebuffer(GLenum target, GLuint name) {
        auto& injection = *active();
        if (target == GL_FRAMEBUFFER && name == 0) {
            ++injection.default_framebuffer_binds;
        }
        injection.bind_framebuffer(target, name);
    }
};

struct DrawState {
    std::array<GLint, 11> values{};
    std::array<GLboolean, 4> color_mask{};
    bool operator==(const DrawState&) const = default;
};

DrawState ReadDrawState() {
    DrawState result;
    constexpr std::array<GLenum, 11> queries{GL_STENCIL_FUNC,
                                             GL_STENCIL_REF,
                                             GL_STENCIL_VALUE_MASK,
                                             GL_STENCIL_WRITEMASK,
                                             GL_STENCIL_FAIL,
                                             GL_STENCIL_PASS_DEPTH_FAIL,
                                             GL_STENCIL_PASS_DEPTH_PASS,
                                             GL_STENCIL_CLEAR_VALUE,
                                             GL_CURRENT_PROGRAM,
                                             GL_TEXTURE_BINDING_2D,
                                             GL_VERTEX_ARRAY_BINDING};
    for (std::size_t index = 0; index < queries.size(); ++index) {
        glGetIntegerv(queries[index], &result.values[index]);
    }
    glGetBooleanv(GL_COLOR_WRITEMASK, result.color_mask.data());
    return result;
}

GLint FramebufferBinding() {
    GLint binding = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &binding);
    return binding;
}

class RmlRendererLayerFailure : public testing::Test {
protected:
    GLFWwindow* window = nullptr;
    bool glfw_initialized = false;
    QuietSystem system;
    Rml::SystemInterface* previous_system = nullptr;
    std::unique_ptr<GlFailureInjection> injection;
    std::unique_ptr<RenderInterface_GL3> renderer;
    Rml::CompiledGeometryHandle geometry = {};
    Rml::CompiledShaderHandle gradient = {};
    Rml::TextureHandle texture = {};
    bool frame_active = false;
    unsigned child_count = 0;

    void SetUp() override {
        previous_system = Rml::GetSystemInterface();
        Rml::SetSystemInterface(&system);
        ASSERT_TRUE(glfwInit());
        glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window = glfwCreateWindow(64, 64, "rml_renderer_layer_failure_test", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        glfwMakeContextCurrent(window);
        ASSERT_TRUE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)));
        injection = std::make_unique<GlFailureInjection>();
        renderer = std::make_unique<RenderInterface_GL3>();
        ASSERT_TRUE(static_cast<bool>(*renderer));
        renderer->SetViewport(64, 64);
        const std::array<Rml::Vertex, 4> vertices{
            {{{0.f, 0.f}, {255, 255, 255, 255}, {0.f, 0.f}},
             {{16.f, 0.f}, {255, 255, 255, 255}, {1.f, 0.f}},
             {{16.f, 16.f}, {255, 255, 255, 255}, {1.f, 1.f}},
             {{0.f, 16.f}, {255, 255, 255, 255}, {0.f, 1.f}}}};
        const std::array indices{0, 1, 2, 0, 2, 3};
        geometry = renderer->CompileGeometry({vertices.data(), vertices.size()},
                                             {indices.data(), indices.size()});
        ASSERT_NE(geometry, Rml::CompiledGeometryHandle{});
        const Rml::ColorStopList stops{{{255, 0, 0, 255}, {0.f, Rml::Unit::NUMBER}},
                                       {{0, 0, 255, 255}, {1.f, Rml::Unit::NUMBER}}};
        Rml::Dictionary parameters;
        parameters["color_stop_list"] = stops;
        parameters["p0"] = Rml::Vector2f(0.f, 0.f);
        parameters["p1"] = Rml::Vector2f(1.f, 0.f);
        parameters["repeating"] = false;
        gradient = renderer->CompileShader("linear-gradient", parameters);
        ASSERT_NE(gradient, Rml::CompiledShaderHandle{});
        texture = GenerateTexture();
        ASSERT_NE(texture, Rml::TextureHandle{});
    }

    void TearDown() override {
        if (frame_active) {
            // At most two child pushes are outstanding in these tests.
            while (child_count > 0) {
                PopLayer();
            }
            EndFrame();
        }
        if (renderer) {
            if (geometry) {
                renderer->ReleaseGeometry(geometry);
            }
            if (gradient) {
                renderer->ReleaseShader(gradient);
            }
            if (texture) {
                renderer->ReleaseTexture(texture);
            }
            renderer.reset();
        }
        if (injection) {
            for (const GLuint name : injection->framebuffers) {
                EXPECT_FALSE(glIsFramebuffer(name));
            }
            for (const GLuint name : injection->textures) {
                EXPECT_FALSE(glIsTexture(name));
            }
            for (const GLuint name : injection->renderbuffers) {
                EXPECT_FALSE(glIsRenderbuffer(name));
            }
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
            injection.reset();
        }
        Rml::SetSystemInterface(previous_system);
        if (window) {
            glfwDestroyWindow(window);
        }
        if (glfw_initialized) {
            glfwTerminate();
        }
    }

    Rml::TextureHandle GenerateTexture() {
        constexpr std::array<Rml::byte, 16> pixels{
            255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
        return renderer->GenerateTexture({pixels.data(), pixels.size()}, {2, 2});
    }
    void BeginFrame() {
        renderer->BeginFrame();
        frame_active = true;
        renderer->SetScissorRegion(Rml::Rectanglei::FromPositionSize({0, 0}, {16, 16}));
    }
    void EndFrame() {
        renderer->EndFrame();
        frame_active = false;
    }
    Rml::LayerHandle PushLayer() {
        ++child_count;
        return renderer->PushLayer();
    }
    void PopLayer() {
        renderer->PopLayer();
        --child_count;
    }
    void DrawContent() {
        const auto draw_state = ReadDrawState();
        renderer->RenderGeometry(geometry, {}, {});
        EXPECT_EQ(ReadDrawState(), draw_state);
        renderer->RenderGeometry(geometry, {}, texture);
        EXPECT_EQ(ReadDrawState(), draw_state);
        renderer->RenderShader(gradient, geometry, {}, {});
        EXPECT_EQ(ReadDrawState(), draw_state);
        renderer->EnableClipMask(true);
        glStencilFunc(GL_NOTEQUAL, 3, 0x7f);
        glStencilOp(GL_INVERT, GL_ZERO, GL_INCR);
        glStencilMask(0x3f);
        glClearStencil(4);
        glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
        const auto state = ReadDrawState();
        for (const auto operation : {Rml::ClipMaskOperation::Set,
                                     Rml::ClipMaskOperation::SetInverse,
                                     Rml::ClipMaskOperation::Intersect}) {
            renderer->RenderToClipMask(operation, geometry, {});
            EXPECT_EQ(ReadDrawState(), state);
        }
    }
    void ExpectResolve() {
        injection->ResetCounters();
        EndFrame();
        EXPECT_EQ(FramebufferBinding(), 0);
        EXPECT_EQ(injection->draws, 1u);
        EXPECT_EQ(injection->draw_framebuffers[0], 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
};

TEST_F(RmlRendererLayerFailure, FailedChildLayerSuppressesLayerContentDraws) {
    BeginFrame();
    const GLint parent = FramebufferBinding();
    ASSERT_NE(parent, 0);
    injection->fail_framebuffers = true;
    const auto child = PushLayer();
    EXPECT_EQ(injection->framebuffer_failures, 1u);
    EXPECT_EQ(FramebufferBinding(), parent);
    injection->fail_framebuffers = false;
    injection->ResetCounters();
    DrawContent();
    EXPECT_EQ(injection->draws, 0u);
    EXPECT_EQ(injection->clears, 0u);
    renderer->CompositeLayers(child, 0, Rml::BlendMode::Blend, {});
    EXPECT_EQ(FramebufferBinding(), parent);
    EXPECT_EQ(renderer->SaveLayerAsTexture(), Rml::TextureHandle{});
    EXPECT_EQ(FramebufferBinding(), parent);
    EXPECT_EQ(injection->draws, 0u);
    // Internal postprocessing of usable ancestors still draws with a failed top layer.
    renderer->CompositeLayers(0, 0, Rml::BlendMode::Blend, {});
    EXPECT_EQ(injection->draws, 1u);
    EXPECT_EQ(injection->draw_framebuffers[0], parent);
    EXPECT_EQ(FramebufferBinding(), parent);
    injection->ResetCounters();
    PopLayer();
    EXPECT_EQ(FramebufferBinding(), parent);
    renderer->RenderGeometry(geometry, {}, {});
    EXPECT_EQ(injection->draws, 1u);
    EXPECT_EQ(injection->draw_framebuffers[0], parent);
    const auto retried_child = PushLayer();
    EXPECT_EQ(retried_child, child);
    const GLint child_binding = FramebufferBinding();
    EXPECT_NE(child_binding, 0);
    EXPECT_NE(child_binding, parent);
    injection->ResetCounters();
    renderer->RenderGeometry(geometry, {}, texture);
    renderer->RenderShader(gradient, geometry, {}, {});
    for (const auto operation : {Rml::ClipMaskOperation::Set,
                                 Rml::ClipMaskOperation::SetInverse,
                                 Rml::ClipMaskOperation::Intersect}) {
        renderer->RenderToClipMask(operation, geometry, {});
    }
    EXPECT_EQ(injection->draws, 5u);
    EXPECT_EQ(injection->stencil_clears, 2u);
    for (unsigned index = 0; index < 5; ++index) {
        EXPECT_EQ(injection->draw_framebuffers[index], child_binding);
    }
    PopLayer();
    EXPECT_EQ(FramebufferBinding(), parent);
    ExpectResolve();
}

TEST_F(RmlRendererLayerFailure, FailedBaseLayerSuppressesDrawsAndLeavesBackbufferBound) {
    injection->fail_framebuffers = true;
    BeginFrame();
    EXPECT_EQ(injection->framebuffer_failures, 1u);
    EXPECT_EQ(FramebufferBinding(), 0);
    injection->ResetCounters();
    DrawContent();
    EndFrame();
    EXPECT_EQ(FramebufferBinding(), 0);
    EXPECT_EQ(injection->draws, 0u);
    EXPECT_EQ(injection->clears, 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    injection->fail_framebuffers = false;
    BeginFrame();
    EXPECT_NE(FramebufferBinding(), 0);
    renderer->RenderGeometry(geometry, {}, {});
    EXPECT_EQ(injection->draws, 1u);
    ExpectResolve();
}

TEST_F(RmlRendererLayerFailure, EndFrameBindsBackbufferWhenPostprocessTargetsFail) {
    BeginFrame();
    ASSERT_NE(FramebufferBinding(), 0);
    injection->fail_framebuffers = true;
    injection->ResetCounters();
    EndFrame();
    EXPECT_EQ(injection->framebuffer_failures, 1u);
    // Allocation cleanup binds zero once; EndFrame must bind it again explicitly.
    EXPECT_EQ(injection->default_framebuffer_binds, 2u);
    EXPECT_EQ(FramebufferBinding(), 0);
    EXPECT_EQ(injection->draws, 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    injection->fail_framebuffers = false;
    BeginFrame();
    ExpectResolve();
}

TEST_F(RmlRendererLayerFailure, TextureStorageFailureReturnsNullHandleAndDeletesTexture) {
    injection->fail_storage = true;
    const auto failed_texture = GenerateTexture();
    EXPECT_EQ(failed_texture, Rml::TextureHandle{});
    EXPECT_EQ(injection->storage_failures, 1u);
    EXPECT_NE(injection->last_texture, 0u);
    EXPECT_FALSE(glIsTexture(injection->last_texture));
    GLint texture_binding = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture_binding);
    EXPECT_EQ(texture_binding, 0);
    if (failed_texture) {
        renderer->ReleaseTexture(failed_texture);
    }
    injection->fail_storage = false;
    const auto valid_texture = GenerateTexture();
    EXPECT_NE(valid_texture, Rml::TextureHandle{});
    const auto valid_texture_name = injection->last_texture;
    EXPECT_TRUE(glIsTexture(valid_texture_name));
    renderer->ReleaseTexture(valid_texture);
    EXPECT_FALSE(glIsTexture(valid_texture_name));
    BeginFrame();
    const GLint layer_binding = FramebufferBinding();
    const auto saved_texture = renderer->SaveLayerAsTexture();
    EXPECT_NE(saved_texture, Rml::TextureHandle{});
    const auto saved_texture_name = injection->last_texture;
    EXPECT_TRUE(glIsTexture(saved_texture_name));
    renderer->ReleaseTexture(saved_texture);
    EXPECT_FALSE(glIsTexture(saved_texture_name));
    injection->fail_storage = true;
    const auto failed_save = renderer->SaveLayerAsTexture();
    EXPECT_EQ(failed_save, Rml::TextureHandle{});
    EXPECT_EQ(injection->storage_failures, 2u);
    EXPECT_EQ(FramebufferBinding(), layer_binding);
    EXPECT_FALSE(glIsTexture(injection->last_texture));
    if (failed_save) {
        renderer->ReleaseTexture(failed_save);
    }
    injection->fail_storage = false;
    ExpectResolve();
}

TEST_F(RmlRendererLayerFailure, TextureStorageDrainsStaleErrorsWithBoundedWork) {
    injection->stale_errors = 2;
    const auto valid_texture = GenerateTexture();
    EXPECT_NE(valid_texture, Rml::TextureHandle{});
    EXPECT_EQ(injection->stale_errors, 0u);
    renderer->ReleaseTexture(valid_texture);
    injection->stale_errors = 32;
    injection->error_queries = 0;
    const auto failed_texture = GenerateTexture();
    EXPECT_EQ(failed_texture, Rml::TextureHandle{});
    EXPECT_EQ(injection->error_queries, 17u);
    EXPECT_FALSE(glIsTexture(injection->last_texture));
    injection->stale_errors = 0;
    if (failed_texture) {
        renderer->ReleaseTexture(failed_texture);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
// Exercise the real callbacks with a fixed output extent. Only publish a completed
// copy. Keep the entire attachment in gtest XML for a cross-build byte comparison.
class RhiUi : public RmlRendererLayerFailure {
protected:
    using Pixel = std::array<unsigned char, 4>;
    std::array<Pixel, 64 * 64> pixels{};
    static constexpr Pixel black{0, 0, 0, 255};
    static constexpr Pixel white{255, 255, 255, 255};

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(RmlRendererLayerFailure::SetUp());
        RecordProperty("renderer", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    void Capture(const char* label) {
        namespace Rhi = Luminumbra::Rendering::Rhi;
        Rhi::AsyncReadbackRing ring;
        ASSERT_TRUE(ring.ensure(sizeof(pixels)));
        ASSERT_TRUE(ring.begin());
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
        glBufferData(GL_PIXEL_PACK_BUFFER, sizeof(pixels), nullptr, GL_STREAM_READ);
        glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        Rhi::Gl::BorrowedBuffer staging(buffer, sizeof(pixels));
        const bool copied = ring.copy_region(staging.handle(), 0, 0, sizeof(pixels));
        glDeleteBuffers(1, &buffer);
        ASSERT_TRUE(copied);
        ring.submit();
        const void* data = nullptr;
        std::size_t bytes = 0;
        for (int poll = 0; poll < 100000 && !ring.consume(&data, &bytes); ++poll)
            std::this_thread::yield();
        ASSERT_NE(data, nullptr);
        ASSERT_EQ(bytes, sizeof(pixels));
        std::memcpy(pixels.data(), data, bytes);
        std::string encoded = "64x64:RGBA8:U8:";
        constexpr char hex[] = "0123456789abcdef";
        for (const auto& pixel : pixels) {
            for (const auto channel : pixel) {
                encoded += hex[channel >> 4];
                encoded += hex[channel & 15];
            }
        }
        RecordProperty(label, encoded);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    Pixel At(int x, int y) const {
        return pixels.at(static_cast<std::size_t>((63 - y) * 64 + x));
    }
};

TEST_F(RmlRendererLayerFailure, RetiredTokensCannotDrawOrChangeTheClip) {
    BeginFrame();
    const auto retired_texture = texture;
    renderer->ReleaseTexture(texture);
    texture = GenerateTexture();
    ASSERT_NE(texture, 0u);
    ASSERT_NE(texture, retired_texture);
    injection->ResetCounters();
    const auto state = ReadDrawState();
    renderer->RenderGeometry(geometry, {}, retired_texture);
    const auto retired_geometry = geometry;
    renderer->ReleaseGeometry(geometry);
    geometry = {};
    renderer->RenderGeometry(retired_geometry, {}, texture);
    renderer->RenderShader(gradient, retired_geometry, {}, {});
    renderer->RenderToClipMask(Rml::ClipMaskOperation::Set, retired_geometry, {});
    EXPECT_EQ(injection->draws, 0u);
    EXPECT_EQ(injection->stencil_clears, 0u);
    EXPECT_EQ(ReadDrawState(), state);
    ExpectResolve();
}

TEST_F(RhiUi, NestedClip) {
    BeginFrame();
    renderer->SetScissorRegion(Rml::Rectanglei::FromPositionSize({9, 5}, {17, 10}));
    renderer->EnableClipMask(true);
    renderer->RenderToClipMask(Rml::ClipMaskOperation::Set, geometry, {4, 4});
    renderer->RenderToClipMask(Rml::ClipMaskOperation::Intersect, geometry, {7, 8});
    renderer->RenderGeometry(geometry, {7, 6}, {});
    renderer->RenderToClipMask(Rml::ClipMaskOperation::SetInverse, geometry, {2, 0});
    renderer->RenderGeometry(geometry, {18, 6}, texture);
    renderer->EnableClipMask(false);
    renderer->EnableScissorRegion(false);
    EndFrame();
    Capture("clipped");
    EXPECT_EQ(At(11, 11), white);
    EXPECT_EQ(At(7, 11), black);
    EXPECT_EQ(At(15, 7), black);
    EXPECT_EQ(At(14, 16), black);
    EXPECT_NE(At(24, 10), black);
    EXPECT_EQ(At(26, 10), black);
}

TEST_F(RhiUi, ResizeOffsetAndTransform) {
    glEnable(GL_DEPTH_TEST);
    glViewport(1, 3, 55, 51);
    const auto draw = [&] {
        renderer->BeginFrame();
        const auto transform = Rml::Matrix4f::Translate(3.f, 2.f, 0.f);
        renderer->SetTransform(&transform);
        renderer->RenderGeometry(geometry, {1, 1}, texture);
        renderer->EndFrame();
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 3, 55, 51}));
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    };
    draw();
    Capture("original");
    EXPECT_GT(At(8, 7)[0], 200);
    EXPECT_EQ(At(3, 7), black);
    glClear(GL_COLOR_BUFFER_BIT);
    renderer->SetViewport(41, 37, 6, 4);
    draw();
    Capture("resized");
    EXPECT_EQ(At(8, 7), black);
    EXPECT_GT(At(14, 30)[0], 200);
    EXPECT_GT(At(14, 38)[2], 200);
}

TEST_F(RhiUi, LayersAndFilters) {
    BeginFrame();
    renderer->SetScissorRegion(Rml::Rectanglei::FromPositionSize({3, 2}, {45, 39}));
    const auto child = PushLayer();
    const auto inner = PushLayer();
    renderer->RenderShader(gradient, geometry, {11, 10}, {});
    Rml::Dictionary parameters;
    parameters["sigma"] = 3.75f;
    parameters["value"] = 0.5f;
    const std::array filters{renderer->CompileFilter("blur", parameters),
                             renderer->CompileFilter("brightness", parameters),
                             renderer->CompileFilter("opacity", parameters)};
    renderer->CompositeLayers(
        inner, child, Rml::BlendMode::Replace, {filters.data(), filters.size()});
    for (const auto filter : filters)
        renderer->ReleaseFilter(filter);
    PopLayer();
    renderer->CompositeLayers(child, 0, Rml::BlendMode::Blend, {});
    PopLayer();
    renderer->EnableScissorRegion(false);
    EndFrame();
    Capture("filtered");
    EXPECT_GT(At(14, 17)[0], At(14, 17)[2]);
    EXPECT_GT(At(23, 17)[2], At(23, 17)[0]);
    EXPECT_NE(At(9, 17), black);
    EXPECT_LT(At(16, 17)[0], 64);
    EXPECT_EQ(At(2, 18), black);
}

TEST_F(RhiUi, SavedLayerAndMask) {
    BeginFrame();
    const auto child = PushLayer();
    renderer->RenderGeometry(geometry, {}, texture);
    const auto saved = renderer->SaveLayerAsTexture();
    ASSERT_NE(saved, 0u);
    PopLayer();
    PushLayer();
    renderer->RenderGeometry(geometry, {8, 0}, {});
    const auto mask = renderer->SaveLayerAsMaskImage();
    ASSERT_NE(mask, 0u);
    PopLayer();
    EXPECT_EQ(PushLayer(), child);
    renderer->RenderGeometry(geometry, {}, saved);
    renderer->CompositeLayers(child, 0, Rml::BlendMode::Blend, {&mask, 1});
    PopLayer();
    renderer->ReleaseFilter(mask);
    renderer->EnableScissorRegion(false);
    renderer->RenderGeometry(geometry, {20, 0}, saved);
    renderer->ReleaseTexture(saved);
    EndFrame();
    Capture("masked");
    EXPECT_EQ(At(4, 4), black);
    EXPECT_GT(At(12, 4)[1], 200);
    EXPECT_GT(At(24, 4)[0], 200);
    EXPECT_GT(At(24, 12)[2], 200);
}

TEST_F(RhiUi, MenuPreview) {
    Luminumbra::Client::App::MenuSceneImage image;
    ASSERT_TRUE(image.ensure_scene_image(64, 64));
    glEnable(GL_SCISSOR_TEST);
    glScissor(4, 32, 25, 12);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(0, 0, 1, 1);
    glEnable(GL_FRAMEBUFFER_SRGB);
    image.copy_scene_image(true);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    image.copy_scene_image(false);
    EXPECT_TRUE(glIsEnabled(GL_SCISSOR_TEST));
    EXPECT_TRUE(glIsEnabled(GL_FRAMEBUFFER_SRGB));
    EXPECT_EQ(FramebufferBinding(), 0);
    Capture("restored");
    EXPECT_EQ(At(10, 25), white);
    EXPECT_EQ(At(10, 35), black);
    ASSERT_TRUE(image.ensure_scene_image(31, 39));
    EXPECT_FALSE(image.ensure_scene_image(0, 0));
}

TEST_F(RhiUi, ImGuiViewport) {
    namespace Rhi = Luminumbra::Rendering::Rhi;
    Rhi::PreviewImage preview(Rhi::PreviewUse::TerrainSlice);
    ASSERT_TRUE(preview.ensure(1, 1));
    const auto retired = preview.texture();
    ASSERT_TRUE(preview.ensure(2, 2));
    EXPECT_FALSE(preview.resources().valid(retired));
    constexpr auto colors =
        std::to_array<unsigned char>({255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255});
    ASSERT_TRUE(preview.upload_rgb(colors));
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {32, 32};
    io.DisplayFramebufferScale = {2, 2};
    ASSERT_TRUE(Luminumbra::Rendering::Rhi::ImGuiBackend::initialize());
    Luminumbra::Rendering::Rhi::ImGuiBackend::new_frame();
    ImGui::NewFrame();
    auto* draw = ImGui::GetBackgroundDrawList();
    draw->PushClipRect({6, 3}, {18, 14});
    draw->AddImage(Rhi::ImGuiBackend::image(preview), {1, 1}, {21, 21});
    draw->PopClipRect();
    draw->AddRectFilled({24, 24}, {30, 30}, IM_COL32_WHITE);
    ImGui::Render();
    glViewport(3, 2, 44, 48);
    Luminumbra::Rendering::Rhi::ImGuiBackend::render(ImGui::GetDrawData());
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    EXPECT_EQ(viewport, (std::array<GLint, 4>{3, 2, 44, 48}));
    Luminumbra::Rendering::Rhi::ImGuiBackend::shutdown();
    ImGui::DestroyContext();
    Capture("viewport");
    EXPECT_EQ(At(10, 10), black);
    EXPECT_GT(At(13, 11)[0], 200);
    EXPECT_GT(At(31, 11)[1], 200);
    EXPECT_EQ(At(15, 29), black);
    EXPECT_EQ(At(52, 52), white);
}
} // namespace
