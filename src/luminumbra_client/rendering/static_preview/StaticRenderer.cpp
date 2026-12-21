#include "../GBufferTargets.h"
#include "../RenderContext.h"
#include "../RenderResourceRegistry.h"
#include "../Shader.h"
#include "../passes/DebugViewPass.h"
#include "../passes/GlassOitPass.h"
#include "../passes/LightingPass.h"
#include "../passes/PassGlHelpers.h"
#include "../passes/PostPass.h"
#include "../passes/StaticDrawPass.h"
#include "../rhi/ReadPixels.h"
#include "../rhi/gl/KitTexture.h"
#include "../rhi/gl/Resources.h"
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/StaticRenderer.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <span>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Luminumbra::Rendering {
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
std::filesystem::path Utf8Path(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
std::vector<float> ReadFloatPlane(const RenderResourceRegistry& resources,
                                  Rhi::TextureHandle texture,
                                  std::uint32_t width,
                                  std::uint32_t height) {
    std::vector<float> rgba(static_cast<size_t>(width) * height * 4);
    const bool read = Rhi::read_pixels(Rhi::TextureSlice{resources, texture},
                                       Rhi::PixelRegion{0, 0, {width, height}},
                                       Rhi::PixelFormat::RGBA32F,
                                       std::as_writable_bytes(std::span<float>(rgba)));
    if (!read)
        throw std::runtime_error("Static material plane readback failed");
    return rgba;
}
StaticMaterialPlanes ReadMaterialPlanes(const RenderResourceRegistry& resources,
                                        const GBuffer& gbuffer,
                                        std::uint32_t width,
                                        std::uint32_t height) {
    // G-buffer image order: position, normal, albedo, material, motion, depth, authored.
    const auto albedo = ReadFloatPlane(resources, gbuffer.images[2], width, height);
    const auto material = ReadFloatPlane(resources, gbuffer.images[3], width, height);
    const auto authored = ReadFloatPlane(resources, gbuffer.images[6], width, height);
    const size_t pixels = static_cast<size_t>(width) * height;
    StaticMaterialPlanes planes;
    planes.albedo_rgb.resize(pixels * 3);
    planes.emissive_rgb.resize(pixels * 3);
    planes.roughness.resize(pixels);
    planes.metallic.resize(pixels);
    for (size_t i = 0; i < pixels; ++i) {
        for (size_t c = 0; c < 3; ++c) {
            planes.albedo_rgb[i * 3 + c] = albedo[i * 4 + c];
            planes.emissive_rgb[i * 3 + c] = authored[i * 4 + c];
        }
        planes.roughness[i] = albedo[i * 4 + 3];
        planes.metallic[i] = material[i * 4];
    }
    return planes;
}
} // namespace
struct StaticRenderer::Impl {
    GLFWwindow* window = nullptr;
    bool initialized = false;
    const std::thread::id owner = std::this_thread::get_id();
    RenderResourceRegistry resources;
    GBuffer gbuffer;
    std::unique_ptr<LightingPass> lighting;
    PostPass post;
    Rhi::TargetHandle display;
    std::unique_ptr<StaticDrawPass> geometry;
    GlassOitPass glass;
    std::filesystem::path resource_root;
    GLuint quad = 0, quad_buffer = 0;
    std::uint32_t width = 0, height = 0;
    std::uint64_t sequence = 0;
    std::string vendor, renderer, version;
    Impl(const std::string& root, bool software)
        : resource_root(Utf8Path(root)) {
        bool expected = false;
        if (!ActiveFlag().compare_exchange_strong(expected, true))
            throw std::runtime_error(
                "Static inspection currently supports one owning view/context");
        try {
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
            glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
            glDisable(GL_FRAMEBUFFER_SRGB);
            glDisable(GL_BLEND);
            glDisable(GL_DITHER);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            const float vertices[]{-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
            glGenVertexArrays(1, &quad);
            glBindVertexArray(quad);
            Luminumbra::Rendering::PassGl::label_gl_object(
                GL_VERTEX_ARRAY, quad, "static_renderer.quad");
            glGenBuffers(1, &quad_buffer);
            glBindBuffer(GL_ARRAY_BUFFER, quad_buffer);
            Luminumbra::Rendering::PassGl::label_gl_object(
                GL_BUFFER, quad_buffer, "static_renderer.quad_buffer");
            glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1,
                                  2,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  4 * sizeof(float),
                                  reinterpret_cast<void*>(2 * sizeof(float)));
            lighting = std::make_unique<LightingPass>();
            lighting->init_shader(resource_root);
            lighting->init_environment_brdf(resources);
            post.init(resource_root, resources);
            if (!lighting->shader() || !lighting->shader()->IsValid())
                throw std::runtime_error("Production lighting shader failed to compile/link");
            geometry = std::make_unique<StaticDrawPass>(resource_root);
            if (glGetError() != GL_NO_ERROR)
                throw std::runtime_error("Static preview graphics initialization failed");
        } catch (...) {
            Cleanup();
            throw;
        }
    }
    void Cleanup() noexcept {
        if (window) {
            glfwMakeContextCurrent(window);
            glass.destroy();
            geometry.reset();
            post.destroy(resources);
            lighting.reset();
            resources.destroy_all_owned();
            if (quad)
                glDeleteVertexArrays(1, &quad);
            if (quad_buffer)
                glDeleteBuffers(1, &quad_buffer);
            glfwDestroyWindow(window);
            window = nullptr;
        }
        if (initialized) {
            glfwTerminate();
            initialized = false;
        }
        ActiveFlag() = false;
    }
    ~Impl() {
        Cleanup();
    }
    void Resize(std::uint32_t w, std::uint32_t h) {
        if (w == width && h == height)
            return;
        glass.destroy_targets();
        DestroyGBufferTargets(gbuffer, resources);
        resources.destroy_owned("studio.display");
        lighting->destroy_lighting_fbo(resources);
        CreateGBufferTargets(gbuffer, resources, w, h, true);
        lighting->init_lighting_fbo(resources, w, h);
        Rhi::create_color(resources,
                          "studio.display",
                          {w, h},
                          Rhi::ColorFormat::RGBA16,
                          Rhi::Sampling::LinearClamp,
                          "studio.display");
        display = Rhi::create_color_target(
            resources, "studio.display", "studio.display", "studio.display");
        if (!gbuffer.fbo_id || !lighting->lighting_fbo().fbo_id || !display)
            throw std::runtime_error("Static preview framebuffer allocation failed");
        width = w;
        height = h;
    }
};
StaticRenderer::StaticRenderer(const std::string& root, bool software)
    : m_impl(std::make_unique<Impl>(root, software)) {}
StaticRenderer::~StaticRenderer() = default;
std::string StaticRenderer::ModulePath() {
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
void StaticRenderer::LoadKitTextures(StaticMaterial& material,
                                     const std::string& mesh,
                                     std::size_t material_index,
                                     bool force_uncompressed) {
    if (std::this_thread::get_id() != m_impl->owner)
        throw std::runtime_error("Static renderer must be used on its owning thread");
    glfwMakeContextCurrent(m_impl->window);
    Kit::LoadTextures(material,
                      Utf8Path(mesh),
                      material_index,
                      force_uncompressed ? Kit::TextureSupport{} : Rhi::Gl::KitTextureSupport());
}

StaticFrame StaticRenderer::Render(const RenderView& view,
                                   const std::shared_ptr<const StaticDrawSnapshot>& scene,
                                   const StaticRenderOptions& options,
                                   StaticInspection* inspection) {
    auto& impl = *m_impl;
    if (std::this_thread::get_id() != impl.owner)
        throw std::runtime_error("Static renderer must be used on its owning thread");
    if (!scene || impl.sequence == std::numeric_limits<std::uint64_t>::max())
        throw std::invalid_argument("Missing scene or exhausted frame sequence");
    const auto started = std::chrono::steady_clock::now();
    glfwMakeContextCurrent(impl.window);
    impl.Resize(view.description().width, view.description().height);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glDisable(GL_BLEND);
    glDisable(GL_DITHER);
    // RenderView bounds both dimensions to 4096 before this GLsizei conversion.
    const auto gl_width = static_cast<GLsizei>(impl.width);
    const auto gl_height = static_cast<GLsizei>(impl.height);
    glViewport(0, 0, gl_width, gl_height);
    glBindFramebuffer(GL_FRAMEBUFFER, impl.gbuffer.fbo_id);
    glClearColor(0, 0, 0, 0);
    glClearDepth(0);
    glDepthMask(GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    const auto stats = impl.geometry->Render(view, scene, impl.gbuffer);
    RenderContext context;
    context.render_view = &view;
    context.static_studio = true;
    context.screen_width = impl.width;
    context.screen_height = impl.height;
    context.registry = &impl.resources;
    context.screen_quad_vao = impl.quad;
    context.gbuffer_position = adopt_texture(impl.gbuffer.position_texture);
    context.gbuffer_normal = adopt_texture(impl.gbuffer.normal_texture);
    context.gbuffer_albedo = adopt_texture(impl.gbuffer.albedo_texture);
    context.gbuffer_material = adopt_texture(impl.gbuffer.material_texture);
    context.gbuffer_depth = adopt_texture(impl.gbuffer.depth_texture);
    context.authored_surface = adopt_texture(impl.gbuffer.authored_texture);
    const auto& rig = options.rig;
    const auto vector = [](const std::array<float, 3>& value) {
        return glm::vec3(value[0], value[1], value[2]);
    };
    const auto finite = [](const std::array<float, 3>& value) {
        return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
    };
    if (!finite(rig.sun_direction) || !finite(rig.sun_color) || !finite(rig.sky_ambient) ||
        !finite(rig.moon_direction) || !finite(rig.moon_radiance) ||
        !std::isfinite(rig.sun_intensity) || !std::isfinite(rig.moon_illumination) ||
        !std::isfinite(rig.exposure) || glm::length(vector(rig.sun_direction)) <= 0.0f)
        throw std::invalid_argument("Static light rig needs finite values and a sun direction");
    context.sun.direction = glm::normalize(vector(rig.sun_direction));
    context.sun.color = vector(rig.sun_color);
    context.sun.intensity = rig.sun_intensity;
    context.sky_ambient_color = vector(rig.sky_ambient);
    context.exposure = rig.exposure;
    context.moon_illumination = rig.moon_illumination;
    context.moon_radiance = vector(rig.moon_radiance);
    if (glm::length(vector(rig.moon_direction)) > 0.0f) {
        context.moon_light_dir = glm::normalize(vector(rig.moon_direction));
        context.moon_direction = context.moon_light_dir;
    }
    if (inspection) {
        context.sun.direction = glm::normalize(glm::make_vec3(inspection->light_direction.data()));
        context.sun.color = glm::make_vec3(inspection->light_color.data());
        context.sky_ambient_color = glm::make_vec3(inspection->sky_ambient.data());
        context.studio_reflections = inspection->studio_reflections;
        auto& controls = DebugViewPass::controls();
        struct Restore {
            DebugViewPass::Controls saved;
            ~Restore() {
                DebugViewPass::controls() = std::move(saved);
            }
        } restore{std::move(controls)};
        controls = {};
        controls.enabled = true;
        controls.view = DebugViewPass::Specular;
        impl.lighting->execute(context);
        if (!controls.contribution_texture || controls.contribution_view != controls.view)
            throw std::runtime_error("Missing specular contribution");
        auto& specular = inspection->specular_rgba;
        specular.resize(static_cast<size_t>(impl.width) * impl.height * 4);
        if (!Rhi::Gl::read_texture_rgba32f(controls.contribution_texture, specular))
            throw std::runtime_error("Specular contribution readback failed");
    } else {
        impl.lighting->execute(context);
    }
    if (stats.glass) {
        const Rhi::Extent extent{impl.width, impl.height};
        if (!Rhi::current_device().graphics().copy_depth(
                {impl.resources,
                 impl.gbuffer.target,
                 impl.resources.lit_scene().target,
                 extent,
                 extent},
                impl.lighting->depth_copied_from_gbuffer()))
            throw std::runtime_error("Static glass depth copy failed");
        impl.lighting->copy_lighting_color_to_opaque_texture(context);
        context.view = glm::make_mat4(view.view().data());
        context.projection = glm::make_mat4(view.projection().data());
        const GlassOitPassInput input{.root_path = impl.resource_root,
                                      .meshes = {.authored = stats.glass}};
        impl.glass.execute_accum(context, input);
        if (!impl.glass.accumulated())
            throw std::runtime_error("Static glass accumulation failed");
        impl.glass.execute_resolve(context, input);
    }
    context.offscreen_active = true;
    context.offscreen_w = impl.width;
    context.offscreen_h = impl.height;
    if (!impl.post.execute(context, impl.display, false, 1))
        throw std::runtime_error("Static preview presentation failed");
    StaticFrame frame;
    frame.sequence = impl.sequence + 1;
    frame.scene_revision = scene->revision;
    frame.camera = view.description();
    frame.actual_view = view.view();
    frame.actual_projection = view.projection();
    const size_t pixels = static_cast<size_t>(impl.width) * impl.height;
    frame.rgba8.resize(pixels * 4);
    frame.depth32f.resize(pixels);
    frame.coverage8.resize(pixels);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, Rhi::Gl::Resources::name(impl.resources, impl.display));
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(0, 0, gl_width, gl_height, GL_RGBA, GL_UNSIGNED_BYTE, frame.rgba8.data());
    if (inspection) {
        // The lighting attachment is floating point. Conversion to RGBA8 alone
        // could silently turn NaN into a valid-looking channel.
        std::vector<float> color(pixels * 4);
        if (!Rhi::Gl::read_attachment(impl.lighting->lighting_fbo().fbo_id,
                                      0,
                                      impl.width,
                                      impl.height,
                                      Rhi::Gl::AttachmentFormat::RGBA32F,
                                      color.data(),
                                      color.size() * sizeof(float)))
            throw std::runtime_error("Lighting float readback failed");
        for (const auto* channels : {&color, &inspection->specular_rgba})
            if (!std::ranges::all_of(*channels, [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("non-finite lighting pixel");
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, impl.gbuffer.fbo_id);
    if (inspection) {
        inspection->albedo_roughness.resize(pixels * 4);
        if (!Rhi::Gl::read_attachment(impl.gbuffer.fbo_id,
                                      2,
                                      impl.width,
                                      impl.height,
                                      Rhi::Gl::AttachmentFormat::RGBA8,
                                      inspection->albedo_roughness.data(),
                                      inspection->albedo_roughness.size()))
            throw std::runtime_error("Albedo/roughness readback failed");
    }
    glReadPixels(0, 0, gl_width, gl_height, GL_DEPTH_COMPONENT, GL_FLOAT, frame.depth32f.data());
    if (glGetError() != GL_NO_ERROR)
        throw std::runtime_error("Static frame readback failed");
    if (options.read_material_planes)
        frame.material = ReadMaterialPlanes(impl.resources, impl.gbuffer, impl.width, impl.height);
    for (size_t i = 0; i < pixels; ++i) {
        const float depth = frame.depth32f[i];
        if (!std::isfinite(depth) || depth < 0 || depth > 1)
            throw std::runtime_error("Invalid captured reversed-depth sample");
        const bool covered = depth > 0;
        frame.coverage8[i] = covered ? 1 : 0;
        if (frame.rgba8[i * 4 + 3] != (covered ? 255 : 0))
            throw std::runtime_error("Color/depth coverage mismatch in the production capture");
    }
    frame.draw_count = stats.draws + stats.glass.draws;
    frame.index_count = stats.indices + stats.glass.indices;
    frame.uploaded_meshes = stats.uploaded_meshes;
    frame.uploaded_textures = stats.uploaded_textures;
    frame.updated_instances = stats.updated_instances;
    frame.vendor = impl.vendor;
    frame.renderer = impl.renderer;
    frame.version = impl.version;
    frame.synchronous_render_readback_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    ++impl.sequence;
    return frame;
}
StaticFrame StaticRenderer::Render(const RenderView& view,
                                   const std::shared_ptr<const StaticDrawSnapshot>& scene) {
    return Render(view, scene, StaticRenderOptions{});
}
StaticFrame StaticRenderer::Render(const RenderView& view,
                                   const std::shared_ptr<const StaticDrawSnapshot>& scene,
                                   StaticInspection* inspection) {
    return Render(view, scene, StaticRenderOptions{}, inspection);
}
} // namespace Luminumbra::Rendering
