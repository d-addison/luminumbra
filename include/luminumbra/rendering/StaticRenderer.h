#pragma once

#include <array>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

// Lighting inputs of one inspection frame. Defaults equal the fixed studio light
// that every frame used before rigs existed, so callers that pass no rig see no change.
struct StaticLightRig {
    std::array<float, 3> sun_direction{.35f, -.55f, -.75f}; // Direction of travel, normalized.
    std::array<float, 3> sun_color{1.0f, 1.0f, 1.0f};
    float sun_intensity = 1.0f;
    std::array<float, 3> sky_ambient{.22f, .22f, .22f};
    std::array<float, 3> moon_direction{0.0f, 0.0f, 0.0f}; // Direction of travel, normalized.
    std::array<float, 3> moon_radiance{.40f, .52f, .92f};
    float moon_illumination = 0.0f;
    float exposure = 1.0f;
};

// Per-pixel material values the production geometry pass wrote, before lighting.
// Rows follow StaticFrame (row zero is the bottom image row). Only covered pixels
// carry meaning; uncovered pixels are zero.
struct StaticMaterialPlanes {
    std::vector<float> albedo_rgb;   // Three linear floats per pixel (8-bit G-buffer storage).
    std::vector<float> roughness;    // One value per pixel.
    std::vector<float> metallic;     // One value per pixel.
    std::vector<float> emissive_rgb; // Three floats per pixel from the authored surface target.
};

struct StaticRenderOptions {
    StaticLightRig rig;
    bool read_material_planes = false;
};

struct StaticFrame {
    std::uint64_t sequence = 0, scene_revision = 0;
    RenderViewDescription camera;
    std::array<float, 16> actual_view{}, actual_projection{};
    // Row zero is the bottom image row. Color is the production inspection
    // grade, power-2.2 encoded, straight alpha (covered 1, clear background 0).
    std::vector<std::uint8_t> rgba8;
    std::vector<float> depth32f;         // Finite reversed-Z [0,1], clear 0; same submission.
    std::vector<std::uint8_t> coverage8; // Exactly depth > 0, OPAQUE/MASK only.
    std::size_t draw_count = 0, index_count = 0;
    std::size_t uploaded_meshes = 0, uploaded_textures = 0, updated_instances = 0;
    double synchronous_render_readback_ms = 0;
    std::string vendor, renderer, version;
    StaticMaterialPlanes material; // Empty unless StaticRenderOptions asked for it.
};

// Optional per-capture input and output. The light direction is ray travel.
// Read back the pre-grade specular contribution and base color on demand.
struct StaticInspection {
    std::array<float, 3> light_direction{}, light_color{}, sky_ambient{};
    std::vector<float> specular_rgba;
    std::vector<std::uint8_t> albedo_roughness;
    bool studio_reflections = false; // Analytic environment for turntable review frames.
};

// Initial installed inspection module: one hidden context on its owning thread,
// no game process/services and no temporal history. Uses the production static
// geometry and LightingPass. Render() performs a bounded synchronous readback;
// it is a capture API, not the eventual nonblocking Blender viewport transport.
// Construct, Render and destroy on the same thread. This first host profile
// requires exclusive process-wide GLFW ownership: no other GLFW user/window may
// coexist with it, because the module initializes and terminates GLFW itself.
class StaticRenderer {
public:
    explicit StaticRenderer(const std::string& resource_root,
                            bool require_software_renderer = false);
    ~StaticRenderer();
    static std::string ModulePath(); // Actual loaded renderer module, for executable-byte receipts.
    StaticRenderer(const StaticRenderer&) = delete;
    StaticRenderer& operator=(const StaticRenderer&) = delete;
    // Resolve a compiled kit material against this context's sampling formats.
    // CPU fallback uses RGBA8 for standard maps and linear RGBA16F for HDR.
    void LoadKitTextures(StaticMaterial& material,
                         const std::string& mesh,
                         std::size_t material_index,
                         bool force_uncompressed = false);
    StaticFrame Render(const RenderView& view,
                       const std::shared_ptr<const StaticDrawSnapshot>& scene);
    // Same capture with an explicit light rig and optional material-plane readback.
    // A non-null inspection overrides the rig's sun direction/colour and sky ambient
    // and reads back its specular contribution and base color.
    StaticFrame Render(const RenderView& view,
                       const std::shared_ptr<const StaticDrawSnapshot>& scene,
                       const StaticRenderOptions& options,
                       StaticInspection* inspection = nullptr);
    // Default rig with the inspection's light overrides.
    StaticFrame Render(const RenderView& view,
                       const std::shared_ptr<const StaticDrawSnapshot>& scene,
                       StaticInspection* inspection);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Luminumbra::Rendering
