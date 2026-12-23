#include "DebugViewPass.h"
#include "core/Profiler.h"

namespace Luminumbra::Rendering {

bool DebugViewPass::select_pixel(Controls& control,
                                 double window_x,
                                 double window_y,
                                 const Viewport& viewport) {
    if (!control.enabled || !control.inspector_open || !control.armed || !std::isfinite(window_x) ||
        !std::isfinite(window_y) || !std::isfinite(viewport.window_width) ||
        !std::isfinite(viewport.window_height) || !std::isfinite(viewport.left) ||
        !std::isfinite(viewport.top) || !std::isfinite(viewport.width) ||
        !std::isfinite(viewport.height) || viewport.window_width <= 0 ||
        viewport.window_height <= 0 || viewport.framebuffer.width == 0 ||
        viewport.framebuffer.height == 0 || viewport.width <= 0 || viewport.height <= 0 ||
        viewport.left < 0 || viewport.top < 0 ||
        viewport.width > viewport.framebuffer.width - viewport.left ||
        viewport.height > viewport.framebuffer.height - viewport.top || control.extent.width == 0 ||
        control.extent.height == 0 || control.extent.width > 16384 ||
        control.extent.height > 16384) {
        return false;
    }
    const double image_x =
        window_x * viewport.framebuffer.width / viewport.window_width - viewport.left;
    const double image_y =
        window_y * viewport.framebuffer.height / viewport.window_height - viewport.top;
    if (!std::isfinite(image_x) || !std::isfinite(image_y) || image_x < 0 || image_y < 0 ||
        image_x >= viewport.width || image_y >= viewport.height) {
        return false;
    }
    control.x = static_cast<int>(std::floor(image_x / viewport.width * control.extent.width));
    control.y = static_cast<int>(std::floor(image_y / viewport.height * control.extent.height));
    request_inspection(control);
    return true;
}

void DebugViewPass::invalidate_selection(Controls& control) {
    control.x = -1;
    control.y = -1;
    control.frozen = false;
    control.refresh = false;
    control.inspect_requested = false;
    control.frame_invalidated = true;
    control.zoom_texture = {};
    control.image_texture = {};
    control.probe_json.clear();
    control.result.clear();
    control.status = "Resize invalidated selection and frozen frame; refresh to capture";
}

std::string DebugViewPass::pixel_json(const DiagnosticExtent& extent,
                                      int x,
                                      int y,
                                      const InspectorPixel& pixel) {
    std::uint32_t material = 0;
    if (x < 0 || y < 0 || !decode_material(pixel.albedo[3], material)) {
        return {};
    }
    return BuildDiagnosticProbe(
        extent,
        static_cast<std::uint32_t>(x),
        static_cast<std::uint32_t>(y),
        {.id = pixel.id,
         .albedo = {pixel.albedo[0], pixel.albedo[1], pixel.albedo[2]},
         .normal = {pixel.normal_depth[0], pixel.normal_depth[1], pixel.normal_depth[2]},
         .depth = pixel.normal_depth[3],
         .material = material});
}

std::string_view DebugViewPass::contribution_legend(int mode) {
    if (DiagnosticContributions::surface_mode(mode)) {
        return DiagnosticContributions::legend(mode);
    }
    switch (mode) {
        case ShadowCascade:
            return "Production cascade: 0=red, 1=green, 2=blue, 3=yellow; UV modulates tint; "
                   "white=outside every cascade, orange=outside selected cascade; "
                   "magenta hatch=bypassed/unavailable";
        case ShadowFootprint:
            return "Production shadow footprint: RG=shadow UV; B=log2(texels/pixel)/16+0.5, "
                   "clamped [0,1]; 5x5 PCF taps at +/-2 shadow texels; "
                   "white=outside every cascade, orange=outside selected cascade";
        case Overdraw:
            return "Overdraw: additive opaque deferred fragment count after material discard; "
                   "depth test OFF, no depth writes; 0=black, 1..15=blue-to-yellow bands, "
                   ">=16=cyan saturation; authored/impostor/forward/sky unavailable";
        case Wireframe:
            return "Wireframe over shaded: depth-tested (reversed-Z GEQUAL), no depth writes; "
                   "opaque G-buffer draws only; authored/impostor producers unavailable";
        case DirectSun:
            return "Deferred direct sun: linear BRDF, shadow, cloud and transmission; RGB x/(1+x)";
        case DirectMoon:
            return "Deferred direct moon: wrapped diffuse + specular, shadow and lunar tint; RGB "
                   "x/(1+x)";
        case Ambient:
            return "Deferred sky ambient: diffuse + environment specular, AO and sky visibility; "
                   "RGB x/(1+x)";
        case ShadowFactor:
            return "Deferred key shadow factor: sun by day, softened moon at night; white=lit";
        case Ao:
            return "Deferred applied AO: SSAO, multiplied by material AO only for authored "
                   "surfaces; white=unoccluded";
        case Emissive:
            return "Deferred emissive: crystal + field + marker + authored emission; RGB x/(1+x)";
        case Specular:
            return "Deferred specular: sun + tinted moon + points + environment; RGB x/(1+x)";
        case Roughness:
            return "Deferred effective roughness: clamped and snow-adjusted; black=0, white=1";
        case Metallic:
            return "Deferred metallic: black=dielectric, white=metal";
        case NormalView:
            return "Deferred decoded view normal: RGB = XYZ * 0.5 + 0.5";
        case NormalWorld:
            return "Deferred transformed world normal: RGB = XYZ * 0.5 + 0.5";
        case SkyVisibility:
            return "Deferred screen-space sky visibility: white=open; 1 when disabled";
        case MaterialAo:
            return "Deferred material AO: decoded signed far-surface tag; white=unoccluded";
        case Lighting:
            return "Pre-albedo sun + moon + point diffuse irradiance / PI, before BRDF and lunar "
                   "tint; RGB x/(1+x)";
        case Fog:
            return "Fog / atmosphere contribution: unsupported (producer not instrumented)";
        case ForwardPlane:
            return "Forward contributor plane: unsupported (producer not instrumented)";
        case SkyPlane:
            return "Sky contributor plane: unsupported (producer not instrumented)";
        case ShadowPlane:
            return "Shadow contributor plane: unsupported (producer not instrumented)";
        default:
            return "Unsupported contribution mode";
    }
}

std::string DebugViewPass::join(std::string_view table, const DiagnosticId& id) {
    return Rhi::DebugView::join(table, id);
}

void DebugViewPass::set_mode(int mode) {
    m_mode = mode;
    m_view.release_if_disabled();
}

void DebugViewPass::invalidate() {
    m_view.invalidate();
}

Shader* DebugViewPass::surface_variant(Shader* base, bool ladder) {
    return Rhi::DebugView::surface_variant(base, ladder);
}

void DebugViewPass::unsupported_surface() {
    Rhi::DebugView::unsupported_surface();
}

bool DebugViewPass::replaying() {
    return Rhi::DebugView::replaying();
}

void DebugViewPass::replay_depth_policy() {
    Rhi::DebugView::replay_depth_policy();
}

std::shared_ptr<DebugViewPass::Frame> DebugViewPass::begin_frame(const RenderContext& ctx) {
    return m_view.begin_frame(ctx);
}

void DebugViewPass::end_frame(std::shared_ptr<Frame>& frame, const RenderContext& ctx) {
    Rhi::DebugView::end_frame(frame, ctx);
}

void DebugViewPass::init_shader(const std::filesystem::path& root_path) {
    m_view.init_shader(root_path);
}

void DebugViewPass::init_buffers() {
    m_view.init_buffers();
}

void DebugViewPass::destroy_buffers() {
    m_view.destroy_buffers();
}

void DebugViewPass::reset_shader() {
    m_view.reset_shader();
}

void DebugViewPass::execute(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL DebugViewPass.execute");
    if (const int view = mode(); view != None) {
        m_view.execute(ctx, view);
    }
}

} // namespace Luminumbra::Rendering
