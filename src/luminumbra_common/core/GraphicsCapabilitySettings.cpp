#include "GraphicsCapabilitySettings.h"
#include "GraphicsPresetClassifier.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

namespace luminumbra::core {
namespace {

using Setting = GraphicsSetting;
using Code = UnavailableCode;

bool SupportsBackend(const AdapterCapabilities& adapter, GraphicsBackend backend) {
    return backend == GraphicsBackend::Gl ? adapter.gl : adapter.vulkan;
}

void ProjectFeatures(GraphicsConfiguration& configuration) {
    auto& values = configuration.graphics.values;
    values.taau = configuration.features.temporal_aa;
    auto& splits = values.shadow_splits_m;
    const double distance = configuration.features.shadow_distance_m;
    if (splits.back() != distance) {
        // Preserve cascade proportions and the near plane for adjustable implementations.
        const double origin = splits.front();
        const double scale = (distance - origin) / (splits.back() - origin);
        for (auto& split : splits)
            split = origin + (split - origin) * scale;
        splits.back() = distance;
    }
}

void ResolveFeatures(GraphicsCapabilityState& state,
                     GraphicsFeatures& features,
                     const AdapterCapabilities& adapter,
                     GraphicsPreset memory_tier) {
    auto& reasons = state.unavailable;
    if (!SupportsBackend(adapter, features.backend)) {
        features.backend = adapter.gl ? GraphicsBackend::Gl : GraphicsBackend::Vulkan;
        reasons.push_back({Setting::Backend,
                           Code::BackendUnsupported,
                           adapter.gl ? "Vulkan presentation unavailable. Using OpenGL."
                                      : "OpenGL presentation unavailable. Using Vulkan."});
    }
    if (features.hdr && !adapter.hdr) {
        features.hdr = false;
        reasons.push_back(
            {Setting::SwapchainFormat, Code::HdrUnsupported, "HDR output unavailable. Using SDR."});
    }
    if (features.mesh_shaders && !adapter.mesh_shaders) {
        features.mesh_shaders = false;
        reasons.push_back(
            {Setting::MeshShaders, Code::MeshShadersUnsupported, "Mesh shaders unavailable."});
    }
    if (features.temporal_aa && !adapter.temporal_aa) {
        features.temporal_aa = false;
        reasons.push_back({Setting::TemporalAA,
                           Code::TemporalAAUnsupported,
                           "Temporal anti-aliasing unavailable."});
    }
    if (!adapter.adjustable_shadow_distance &&
        features.shadow_distance_m != GraphicsFeatures{}.shadow_distance_m) {
        features.shadow_distance_m = GraphicsFeatures{}.shadow_distance_m;
        reasons.push_back({Setting::ShadowDistance,
                           Code::FixedShadowDistance,
                           "Shadow distance is fixed at 250 m."});
    }
    if (features.upscaler != GraphicsUpscaler::Off && !adapter.compute) {
        features.upscaler = GraphicsUpscaler::Off;
        reasons.push_back(
            {Setting::Upscaler, Code::ComputeRequired, "Upscaling requires compute support."});
    } else if (features.upscaler == GraphicsUpscaler::Dlss && !adapter.dlss) {
        features.upscaler = adapter.fsr ? GraphicsUpscaler::Fsr : GraphicsUpscaler::Off;
        reasons.push_back({Setting::Upscaler,
                           Code::DlssUnsupported,
                           adapter.fsr ? "DLSS unavailable. Using FSR." : "DLSS unavailable."});
    } else if (features.upscaler == GraphicsUpscaler::Fsr && !adapter.fsr) {
        features.upscaler = GraphicsUpscaler::Off;
        reasons.push_back({Setting::Upscaler, Code::FsrUnsupported, "FSR unavailable."});
    }
    if (features.ray_tracing == RayTracingTier::Off)
        return;
    if (!adapter.ray_tracing || !adapter.compute) {
        features.ray_tracing = RayTracingTier::Off;
        reasons.push_back(
            {Setting::RayTracing,
             adapter.ray_tracing ? Code::ComputeRequired : Code::RayTracingUnsupported,
             adapter.ray_tracing ? "Ray tracing requires compute support."
                                 : "Ray tracing unavailable."});
        return;
    }
    const auto limit = memory_tier == GraphicsPreset::Ultra  ? RayTracingTier::Full
                       : memory_tier == GraphicsPreset::High ? RayTracingTier::Reduced
                                                             : RayTracingTier::Off;
    if (features.ray_tracing > limit) {
        features.ray_tracing = limit;
        reasons.push_back({Setting::RayTracing,
                           Code::InsufficientVram,
                           limit == RayTracingTier::Off ? "Insufficient VRAM for ray tracing."
                                                        : "VRAM limits ray tracing to Reduced."});
    }
}

bool ResolveQuality(GraphicsCapabilityState& state,
                    ResolvedGraphics& result,
                    const GraphicsSettings& settings,
                    const AdapterCapabilities& adapter,
                    GraphicsPreset memory_tier,
                    const GraphicsOverrides& session) {
    const auto ceiling = std::min(adapter.quality_ceiling, memory_tier);
    const bool memory_limited =
        memory_tier <= adapter.quality_ceiling && memory_tier != GraphicsPreset::Ultra;
    const auto code = memory_limited ? Code::InsufficientVram : Code::AdapterLimit;
    auto supported = settings;
    // Revision two stores Ultra visuals under every label, including Low.
    const bool legacy_fallback = supported.preset_revision == 2 && ceiling < GraphicsPreset::Ultra;
    if (supported.base_preset > ceiling || legacy_fallback) {
        state.unavailable.push_back({Setting::Quality,
                                     code,
                                     memory_limited ? "VRAM limits the quality preset."
                                                    : "Adapter limits the quality preset."});
        supported.base_preset = std::min(supported.base_preset, ceiling);
        if (legacy_fallback)
            supported.preset_revision = 1;
        // A valid custom fade start can exceed the lower preset's default end.
        // Keep the validated pair together when carrying this override across tiers.
        if (supported.overrides.contains("grass_fade_start_m"))
            supported.overrides.try_emplace("grass_fade_end_m",
                                            state.requested.graphics.values.grass_fade_end_m);
    }
    const auto pacing = state.requested.graphics.frame_pacing;
    if (!ResolveGraphics(supported, session, result, state.error, pacing))
        return false;

    // Explicit overrides can exceed the adapter ceiling even with a Low base preset.
    GraphicsSettings maximum;
    maximum.base_preset = ceiling;
    maximum.preset_revision = kGraphicsPresetRevision;
    ResolvedGraphics limits;
    if (!ResolveGraphics(maximum, {}, limits, state.error))
        return false;
    auto& values = result.values;
    const auto& requested = state.requested.graphics.values;
    if (values.render_scale < requested.render_scale && !session.contains("render_scale"))
        state.unavailable.push_back(
            {Setting::RenderScale, code, "Render scale reduced by the supported preset."});
    if (values.shadow_resolution > limits.values.shadow_resolution ||
        (!session.contains("shadow_resolution") &&
         requested.shadow_resolution > limits.values.shadow_resolution)) {
        values.shadow_resolution = limits.values.shadow_resolution;
        state.unavailable.push_back(
            {Setting::ShadowResolution, code, "Shadow resolution limited by the adapter."});
    }
    if (values.far_terrain_radius_m > limits.values.far_terrain_radius_m ||
        (!session.contains("far_terrain_radius_m") &&
         requested.far_terrain_radius_m > limits.values.far_terrain_radius_m)) {
        values.far_terrain_radius_m = limits.values.far_terrain_radius_m;
        values.far_outer_clip_m = limits.values.far_outer_clip_m;
        state.unavailable.push_back(
            {Setting::ViewDistance, code, "View distance limited by the adapter."});
    }
    if (adapter.vram_budget_bytes && values.texture_pool_mib > 0) {
        const auto budget = *adapter.vram_budget_bytes / (1024 * 1024);
        if (static_cast<std::uint64_t>(values.texture_pool_mib) > budget) {
            values.texture_pool_mib = budget < 64 ? 0 : static_cast<int>(std::bit_floor(budget));
            state.unavailable.push_back({Setting::TexturePool,
                                         Code::InsufficientVram,
                                         "Texture pool exceeds the available VRAM budget."});
        }
    }
    return true;
}

void PlanChanges(GraphicsCapabilityState& state,
                 const GraphicsConfiguration& active,
                 GraphicsConfiguration& effective) {
    const auto change = [&](Setting setting, ApplyMode mode) {
        state.changes.emplace(setting, mode);
        if (mode == ApplyMode::RestartRequired)
            state.pending_restart.push_back(setting);
    };
    const auto& previous = active.features;
    auto& next = effective.features;
    if (previous.backend != next.backend) {
        change(Setting::Backend, ApplyMode::RestartRequired);
        next.backend = previous.backend;
    }
    if (previous.hdr != next.hdr) {
        change(Setting::SwapchainFormat, ApplyMode::RestartRequired);
        next.hdr = previous.hdr;
    }
    if (previous.upscaler != next.upscaler)
        change(Setting::Upscaler, ApplyMode::PipelineRebuild);
    if (previous.ray_tracing != next.ray_tracing)
        change(Setting::RayTracing, ApplyMode::PipelineRebuild);
    if (previous.temporal_aa != next.temporal_aa)
        change(Setting::TemporalAA, ApplyMode::PipelineRebuild);
    if (previous.mesh_shaders != next.mesh_shaders)
        change(Setting::MeshShaders, ApplyMode::PipelineRebuild);
    if (previous.shadow_distance_m != next.shadow_distance_m)
        change(Setting::ShadowDistance, ApplyMode::Live);
    if (previous.lighting != next.lighting)
        change(Setting::Lighting, ApplyMode::Live);
    if (previous.look != next.look)
        change(Setting::Look, ApplyMode::Live);
    if (active.fov != effective.fov)
        change(Setting::FieldOfView, ApplyMode::Live);
    if (active.hud_scale != effective.hud_scale)
        change(Setting::HudScale, ApplyMode::Live);

    const auto& before = active.graphics;
    const auto& after = effective.graphics;
    if (before.frame_pacing.vsync != after.frame_pacing.vsync)
        change(Setting::Vsync, ApplyMode::Live);
    if (before.frame_pacing.frame_cap != after.frame_pacing.frame_cap)
        change(Setting::FrameCap, ApplyMode::Live);
    if (before.base_preset != after.base_preset || before.preset_revision != after.preset_revision)
        change(Setting::Quality, ApplyMode::PipelineRebuild);

    // Remove individually classified rows before comparing the remaining preset effects.
    auto values = before.values;
    const auto& target = after.values;
    const auto row = [&](Setting setting, auto member, ApplyMode mode) {
        if (values.*member != target.*member) {
            change(setting, mode);
            values.*member = target.*member;
        }
    };
    constexpr auto live = ApplyMode::Live;
    constexpr auto rebuild = ApplyMode::PipelineRebuild;
    row(Setting::RenderScale, &GraphicsValues::render_scale, live);
    row(Setting::ViewDistance, &GraphicsValues::far_terrain_radius_m, live);
    values.far_outer_clip_m = target.far_outer_clip_m;
    row(Setting::ShadowResolution, &GraphicsValues::shadow_resolution, rebuild);
    row(Setting::TexturePool, &GraphicsValues::texture_pool_mib, rebuild);
    row(Setting::GrassEnabled, &GraphicsValues::grass_enabled, live);
    row(Setting::GrassDensity, &GraphicsValues::grass_density, live);
    row(Setting::GrassFadeStart, &GraphicsValues::grass_fade_start_m, live);
    row(Setting::GrassFadeEnd, &GraphicsValues::grass_fade_end_m, live);
    row(Setting::TerrainRefinement, &GraphicsValues::terrain_near_refinement, rebuild);
    row(Setting::SharedTreeImpostors, &GraphicsValues::shared_tree_impostors, rebuild);
    row(Setting::TextureOverlay, &GraphicsValues::texture_overlay, live);
    row(Setting::MipDebug, &GraphicsValues::mip_debug, rebuild);
    row(Setting::VolumetricQuality, &GraphicsValues::volumetric_quality, rebuild);
    row(Setting::BloomQuality, &GraphicsValues::bloom_quality, rebuild);
    row(Setting::UiBlur, &GraphicsValues::ui_blur, live);
    row(Setting::SpecularAAVariance, &GraphicsValues::specular_aa_variance, rebuild);
    row(Setting::SpecularAAThreshold, &GraphicsValues::specular_aa_threshold, rebuild);
    values.taau = target.taau;
    values.shadow_splits_m = target.shadow_splits_m;
    if (values != target)
        change(Setting::PresetEffects, ApplyMode::PipelineRebuild);
}

} // namespace

bool ValidGraphicsFeatures(const GraphicsFeatures& features) {
    return features.backend <= GraphicsBackend::Vulkan && features.backend >= GraphicsBackend::Gl &&
           features.upscaler >= GraphicsUpscaler::Off &&
           features.upscaler <= GraphicsUpscaler::Dlss &&
           features.ray_tracing >= RayTracingTier::Off &&
           features.ray_tracing <= RayTracingTier::Full &&
           features.lighting >= LightingPreset::Low &&
           features.lighting <= LightingPreset::UltraRt && features.look >= LookStyle::Natural &&
           features.look <= LookStyle::Painterly && std::isfinite(features.shadow_distance_m) &&
           features.shadow_distance_m >= 1.0 && features.shadow_distance_m <= 3000.0;
}

GraphicsCapabilityState ResolveGraphicsCapabilities(const GraphicsSettings& settings,
                                                    const AdapterCapabilities& adapter,
                                                    const GraphicsOverrides& session,
                                                    GraphicsPresentation presentation,
                                                    const GraphicsConfiguration* active) {
    GraphicsCapabilityState state;
    auto& requested = state.requested;
    requested.features = settings.features;
    requested.fov = presentation.fov;
    requested.hud_scale = presentation.hud_scale;
    if (!ValidGraphicsFeatures(settings.features) ||
        GraphicsPresetName(adapter.quality_ceiling).empty()) {
        state.error = "Invalid graphics features or adapter tier";
        return state;
    }
    if (!ResolveGraphics(settings, {}, requested.graphics, state.error, presentation.pacing))
        return state;
    ProjectFeatures(requested);
    if (!adapter.gl && !adapter.vulkan) {
        state.error = "No supported presentation backend";
        state.unavailable.push_back(
            {Setting::Backend, Code::NoBackend, "No supported presentation backend."});
        return state;
    }
    // As in preset detection, unknown memory supplies no additional quality ceiling.
    const auto memory_tier = adapter.vram_budget_bytes
                                 ? GraphicsVramCeiling(*adapter.vram_budget_bytes)
                                 : GraphicsPreset::Ultra;
    auto target = requested;
    if (!ResolveQuality(state, target.graphics, settings, adapter, memory_tier, session))
        return state;
    ResolveFeatures(state, target.features, adapter, memory_tier);
    ProjectFeatures(target);
    if (!settings.last_verified_fingerprint.empty() && !adapter.fingerprint.empty() &&
        settings.last_verified_fingerprint != adapter.fingerprint && !state.unavailable.empty()) {
        state.fallback_notice = "Graphics hardware or driver changed. Using supported settings. "
                                "Your preferences are unchanged.";
    }
    state.target = target;
    if (active != nullptr) {
        PlanChanges(state, *active, target);
        if (!SupportsBackend(adapter, target.features.backend) ||
            (target.features.hdr && !adapter.hdr)) {
            state.error = "Active display mode no longer supported. Restart required.";
            return state;
        }
    }
    state.effective = std::move(target);
    return state;
}

} // namespace luminumbra::core
