#include "../StaticPreview.h"

#include "../../GBuffer.h"
#include "../../RenderContext.h"
#include "../../passes/DebugViewPass.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "ReadPixels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <glad/glad.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <stdexcept>
#include <vector>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// glad, included above, defines APIENTRY, and windows.h defines it again without a guard.
// Both spell the same calling convention.
#ifdef APIENTRY
#undef APIENTRY
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Luminumbra::Rendering::Rhi {
namespace {
std::atomic<bool>& ActiveFlag() {
    static std::atomic<bool> flag{false};
    return flag;
}
std::string GlText(GLenum name) {
    const auto* value = glGetString(name);
    if (!value)
        throw std::runtime_error("Missing graphics adapter identity");
    return reinterpret_cast<const char*>(value);
}

void ConfigureOutput() {
    glDisable(GL_FRAMEBUFFER_SRGB);
    glDisable(GL_BLEND);
    glDisable(GL_DITHER);
}

GLuint GeometryTarget(const GBuffer& gbuffer) {
    if (!gbuffer.owner || !gbuffer.fbo_id ||
        Gl::Resources::name(*gbuffer.owner, gbuffer.target) != gbuffer.fbo_id)
        throw std::runtime_error("Static preview geometry target is unavailable");
    return gbuffer.fbo_id;
}
} // namespace

// Acquire ownership in a fully constructed member before any fallible setup.
// A refused second host never owns the flag and cannot release the first one.
struct StaticPreview::State {
    GLFWwindow* window = nullptr;
    bool initialized = false;
    GLuint quad = 0, quad_buffer = 0;
    std::string vendor, renderer, version;

    State() {
        bool expected = false;
        if (!ActiveFlag().compare_exchange_strong(expected, true))
            throw std::runtime_error(
                "Static inspection currently supports one owning view/context");
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    ~State() {
        if (window) {
            glfwMakeContextCurrent(window);
            if (quad)
                glDeleteVertexArrays(1, &quad);
            if (quad_buffer)
                glDeleteBuffers(1, &quad_buffer);
            glfwDestroyWindow(window);
        }
        if (initialized)
            glfwTerminate();
        ActiveFlag() = false;
    }

    void initialize(bool software, std::string_view renderer_pin) {
        if (!glfwInit())
            throw std::runtime_error("Static preview could not initialize GLFW");
        initialized = true;
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_DOUBLEBUFFER, GLFW_FALSE);
        glfwWindowHint(GLFW_SRGB_CAPABLE, GLFW_FALSE);
        window = glfwCreateWindow(64, 64, "Luminumbra static inspection", nullptr, nullptr);
        if (!window)
            throw std::runtime_error("Static preview requires an OpenGL 4.5 core context");
        glfwMakeContextCurrent(window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)))
            throw std::runtime_error("Static preview could not load OpenGL functions");
        vendor = GlText(GL_VENDOR);
        renderer = GlText(GL_RENDERER);
        version = GlText(GL_VERSION);
        if (software && renderer.find("llvmpipe") == std::string::npos)
            throw std::runtime_error(
                "Software qualification requires the actual llvmpipe renderer");

        if (!renderer_pin.empty() && renderer != renderer_pin)
            throw std::runtime_error(
                "Static preview renderer does not match the requested adapter");
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        ConfigureOutput();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        constexpr auto vertices =
            std::to_array<float>({-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1});
        glGenVertexArrays(1, &quad);
        glBindVertexArray(quad);
        Gl::label_gl_object(GL_VERTEX_ARRAY, quad, "static_renderer.quad");
        glGenBuffers(1, &quad_buffer);
        glBindBuffer(GL_ARRAY_BUFFER, quad_buffer);
        Gl::label_gl_object(GL_BUFFER, quad_buffer, "static_renderer.quad_buffer");
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(vertices.size() * sizeof(float)),
                     vertices.data(),
                     GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              4 * sizeof(float),
                              reinterpret_cast<void*>(2 * sizeof(float)));
    }
};

StaticPreview::StaticPreview(bool require_software, std::string_view renderer_pin)
    : m_state(std::make_unique<State>()) {
    m_state->initialize(require_software, renderer_pin);
}

StaticPreview::~StaticPreview() = default;

std::string StaticPreview::module_path() {
#ifdef _WIN32
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ActiveFlag),
                            &module))
        throw std::runtime_error("Cannot locate renderer module");
    std::wstring path(32768, L'\0');
    const DWORD capacity = static_cast<DWORD>(path.size());
    const DWORD length = GetModuleFileNameW(module, path.data(), capacity);
    if (!length || length >= capacity)
        throw std::runtime_error("Cannot locate renderer module path");
    path.resize(length);
    const auto utf8 = std::filesystem::path(path).u8string();
    return {utf8.begin(), utf8.end()};
#else
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void*>(&ActiveFlag), &info) || !info.dli_fname)
        throw std::runtime_error("Cannot locate renderer module path");
    return std::filesystem::canonical(info.dli_fname).string();
#endif
}

void StaticPreview::make_current() const noexcept {
    glfwMakeContextCurrent(m_state->window);
}

Kit::TextureSupport StaticPreview::kit_texture_support() const {
    return Gl::KitTextureSupport();
}

void StaticPreview::check_initialization() const {
    if (glGetError() != GL_NO_ERROR)
        throw std::runtime_error("Static preview graphics initialization failed");
}

void StaticPreview::begin_frame(RenderContext& context, const GBuffer& gbuffer) const {
    const auto geometry = GeometryTarget(gbuffer);
    ConfigureOutput();
    // RenderView bounds both dimensions to 4096 before this GLsizei conversion.
    glViewport(0,
               0,
               static_cast<GLsizei>(context.screen_width),
               static_cast<GLsizei>(context.screen_height));
    glBindFramebuffer(GL_FRAMEBUFFER, geometry);
    glClearColor(0, 0, 0, 0);
    glClearDepth(0);
    glDepthMask(GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    context.screen_quad_vao = m_state->quad;
    context.gbuffer_position = adopt_texture(gbuffer.position_texture);
    context.gbuffer_normal = adopt_texture(gbuffer.normal_texture);
    context.gbuffer_albedo = adopt_texture(gbuffer.albedo_texture);
    context.gbuffer_material = adopt_texture(gbuffer.material_texture);
    context.gbuffer_depth = adopt_texture(gbuffer.depth_texture);
    context.authored_surface = adopt_texture(gbuffer.authored_texture);
}

void StaticPreview::read_specular(StaticInspection& inspection, Extent extent) const {
    const auto& controls = DebugViewPass::controls();
    if (!controls.contribution_texture || controls.contribution_view != controls.view)
        throw std::runtime_error("Missing specular contribution");
    auto& specular = inspection.specular_rgba;
    specular.resize(static_cast<std::size_t>(extent.width) * extent.height * 4);
    const Gl::ScopedPack pack;
    if (!Gl::read_texture_rgba32f(controls.contribution_texture, specular))
        throw std::runtime_error("Specular contribution readback failed");
}

void StaticPreview::read_frame(const GBuffer& gbuffer,
                               TargetHandle display,
                               StaticFrame& frame,
                               StaticInspection* inspection) const {
    const auto geometry = GeometryTarget(gbuffer);
    const auto& resources = *gbuffer.owner;
    const auto color_target = Gl::Resources::name(resources, display);
    if (!color_target)
        throw std::runtime_error("Static preview display target is unavailable");
    const auto width = frame.camera.width;
    const auto height = frame.camera.height;
    const auto gl_width = static_cast<GLsizei>(width);
    const auto gl_height = static_cast<GLsizei>(height);
    const auto pixels = static_cast<std::size_t>(width) * height;
    frame.rgba8.resize(pixels * 4);
    frame.depth32f.resize(pixels);
    const Gl::ScopedPack pack;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, color_target);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(0, 0, gl_width, gl_height, GL_RGBA, GL_UNSIGNED_BYTE, frame.rgba8.data());
    if (inspection) {
        // The lighting attachment is floating point. Conversion to RGBA8 alone
        // could silently turn NaN into a valid-looking channel.
        std::vector<float> color(pixels * 4);
        const auto lighting = Gl::Resources::name(resources, resources.lit_scene().target);
        if (!Gl::read_attachment(lighting,
                                 0,
                                 width,
                                 height,
                                 Gl::AttachmentFormat::RGBA32F,
                                 color.data(),
                                 color.size() * sizeof(float)))
            throw std::runtime_error("Lighting float readback failed");
        for (const auto* channels : {&color, &inspection->specular_rgba})
            if (!std::ranges::all_of(*channels, [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("non-finite lighting pixel");
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, geometry);
    if (inspection) {
        inspection->albedo_roughness.resize(pixels * 4);
        if (!Gl::read_attachment(geometry,
                                 2,
                                 width,
                                 height,
                                 Gl::AttachmentFormat::RGBA8,
                                 inspection->albedo_roughness.data(),
                                 inspection->albedo_roughness.size()))
            throw std::runtime_error("Albedo/roughness readback failed");
    }
    glReadPixels(0, 0, gl_width, gl_height, GL_DEPTH_COMPONENT, GL_FLOAT, frame.depth32f.data());
    if (glGetError() != GL_NO_ERROR)
        throw std::runtime_error("Static frame readback failed");
    frame.vendor = m_state->vendor;
    frame.renderer = m_state->renderer;
    frame.version = m_state->version;
}
} // namespace Luminumbra::Rendering::Rhi
