#include "../GBufferTargets.h"
#include "../RenderContext.h"
#include "../RenderResourceRegistry.h"
#include "../Shader.h"
#include "../kit/KitTexture.h"
#include "../passes/DebugViewPass.h"
#include "../passes/GlassOitPass.h"
#include "../passes/LightingPass.h"
#include "../passes/PostPass.h"
#include "../passes/StaticDrawPass.h"
#include "../rhi/DrawResources.h"
#include "../rhi/ReadPixels.h"
#include "../rhi/StaticPreview.h"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <glm/gtc/type_ptr.hpp>
#include <limits>
#include <luminumbra/rendering/StaticRenderer.h>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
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
    Rhi::StaticPreview host;
    const std::thread::id owner = std::this_thread::get_id();
    RenderResourceRegistry resources;
    GBuffer gbuffer;
    std::unique_ptr<LightingPass> lighting;
    PostPass post;
    Rhi::TargetHandle display;
    std::unique_ptr<StaticDrawPass> geometry;
    GlassOitPass glass;
    std::filesystem::path resource_root;
    std::uint32_t width = 0, height = 0;
    std::uint64_t sequence = 0;
    Impl(const std::string& root, bool software)
        : host(software)
        , resource_root(Utf8Path(root)) {
        try {
            lighting = std::make_unique<LightingPass>();
            lighting->init_shader(resource_root);
            lighting->init_environment_brdf(resources);
            post.init(resource_root, resources);
            if (!lighting->shader() || !lighting->shader()->IsValid())
                throw std::runtime_error("Production lighting shader failed to compile/link");
            geometry = std::make_unique<StaticDrawPass>(resource_root);
            host.check_initialization();
        } catch (...) {
            Cleanup();
            throw;
        }
    }
    void Cleanup() noexcept {
        host.make_current();
        glass.destroy();
        geometry.reset();
        post.destroy(resources);
        lighting.reset();
        resources.destroy_all_owned();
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
        if (!resources.valid(gbuffer.target) || !resources.valid(resources.lit_scene().target) ||
            !resources.valid(display))
            throw std::runtime_error("Static preview framebuffer allocation failed");
        width = w;
        height = h;
    }
};
StaticRenderer::StaticRenderer(const std::string& root, bool software)
    : m_impl(std::make_unique<Impl>(root, software)) {}
StaticRenderer::~StaticRenderer() = default;
std::string StaticRenderer::ModulePath() {
    return Rhi::StaticPreview::module_path();
}
void StaticRenderer::LoadKitTextures(StaticMaterial& material,
                                     const std::string& mesh,
                                     std::size_t material_index,
                                     bool force_uncompressed) {
    if (std::this_thread::get_id() != m_impl->owner)
        throw std::runtime_error("Static renderer must be used on its owning thread");
    m_impl->host.make_current();
    Kit::LoadTextures(material,
                      Utf8Path(mesh),
                      material_index,
                      force_uncompressed ? Kit::TextureSupport{}
                                         : m_impl->host.kit_texture_support());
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
    impl.host.make_current();
    impl.Resize(view.description().width, view.description().height);
    RenderContext context;
    context.render_view = &view;
    context.static_studio = true;
    context.screen_width = impl.width;
    context.screen_height = impl.height;
    context.registry = &impl.resources;
    impl.host.begin_frame(context, impl.gbuffer);
    const auto stats = impl.geometry->Render(view, scene, impl.gbuffer);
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
        impl.host.read_specular(*inspection, {impl.width, impl.height});
    } else {
        impl.lighting->execute(context);
    }
    if (stats.glass) {
        const Rhi::Extent extent{impl.width, impl.height};
        if (!Rhi::current_device().graphics().copy_depth(
                {impl.resources,
                 context.gbuffer_fbo,
                 context.fullscreen.scene.target,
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
    context.presentation = impl.display;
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
    impl.host.read_frame(impl.gbuffer, impl.display, frame, inspection);
    frame.coverage8.resize(pixels);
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
