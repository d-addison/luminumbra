#pragma once

#include "GraphicsPresets.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::core {

// Report only paths usable for presentation by this build, driver and display.
// Feature flags describe the usable implementation, including any backend restrictions.
struct AdapterCapabilities {
    std::string fingerprint;
    std::optional<std::uint64_t> vram_budget_bytes;
    GraphicsPreset quality_ceiling = GraphicsPreset::Ultra;
    bool gl = false;
    bool vulkan = false;
    bool compute = false;
    bool ray_tracing = false;
    bool dlss = false;
    bool fsr = false;
    bool mesh_shaders = false;
    bool hdr = false;
    bool temporal_aa = false;
    bool adjustable_shadow_distance = false;
};

enum class GraphicsSetting {
    Backend,
    SwapchainFormat,
    Quality,
    Upscaler,
    RayTracing,
    MeshShaders,
    TemporalAA,
    ShadowResolution,
    ShadowDistance,
    Lighting,
    Look,
    ViewDistance,
    RenderScale,
    TexturePool,
    Vsync,
    FrameCap,
    FieldOfView,
    HudScale,
    GrassEnabled,
    GrassDensity,
    GrassFadeStart,
    GrassFadeEnd,
    TerrainRefinement,
    SharedTreeImpostors,
    TextureOverlay,
    MipDebug,
    VolumetricQuality,
    BloomQuality,
    UiBlur,
    SpecularAAVariance,
    SpecularAAThreshold,
    PresetEffects
};

enum class UnavailableCode {
    NoBackend,
    BackendUnsupported,
    AdapterLimit,
    InsufficientVram,
    ComputeRequired,
    RayTracingUnsupported,
    DlssUnsupported,
    FsrUnsupported,
    MeshShadersUnsupported,
    HdrUnsupported,
    TemporalAAUnsupported,
    FixedShadowDistance
};

struct UnavailableReason {
    GraphicsSetting setting;
    UnavailableCode code;
    std::string_view message;
    bool operator==(const UnavailableReason&) const = default;
};

struct GraphicsPresentation {
    FramePacing pacing{.vsync = true, .frame_cap = 0};
    float fov = 45.0f;
    float hud_scale = 1.0f;
};

struct GraphicsConfiguration {
    ResolvedGraphics graphics;
    GraphicsFeatures features;
    float fov = 45.0f;
    float hud_scale = 1.0f;
};

enum class ApplyMode {
    Live,
    PipelineRebuild,
    RestartRequired
};

struct GraphicsCapabilityState {
    GraphicsConfiguration requested;
    // The supported configuration after restart, and the subset applicable this session.
    // Both are absent on invalid input or when no presentation backend is usable.
    // Only target is present if the running display mode has lost support.
    std::optional<GraphicsConfiguration> target;
    std::optional<GraphicsConfiguration> effective;
    std::map<GraphicsSetting, ApplyMode> changes;
    std::vector<GraphicsSetting> pending_restart;
    std::vector<UnavailableReason> unavailable;
    std::string fallback_notice;
    std::string error;
};

[[nodiscard]] bool ValidGraphicsFeatures(const GraphicsFeatures& features);

// Supply the last successfully applied configuration for edits. At startup omit it.
// Publish effective and record the detected fingerprint only after renderer success.
[[nodiscard]] GraphicsCapabilityState
ResolveGraphicsCapabilities(const GraphicsSettings& settings,
                            const AdapterCapabilities& adapter,
                            const GraphicsOverrides& session = {},
                            GraphicsPresentation presentation = {},
                            const GraphicsConfiguration* active = nullptr);

} // namespace luminumbra::core
