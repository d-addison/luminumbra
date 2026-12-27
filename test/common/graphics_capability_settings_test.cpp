#include "../support/UniqueTempPath.h"
#include "luminumbra_client/core/HardwareInfo.h"
#include "luminumbra_client/ui/GraphicsSettingsState.h"
#include "luminumbra_common/core/GraphicsCapabilitySettings.h"
#include "luminumbra_common/core/SystemConfig.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace luminumbra::core {
namespace {

constexpr std::uint64_t kGiB = 1024ULL * 1024 * 1024;

AdapterCapabilities FullAdapter() {
    return {.fingerprint = "adapter|driver",
            .vram_budget_bytes = 8 * kGiB,
            .quality_ceiling = GraphicsPreset::Ultra,
            .gl = true,
            .vulkan = true,
            .compute = true,
            .ray_tracing = true,
            .dlss = true,
            .fsr = true,
            .mesh_shaders = true,
            .hdr = true,
            .temporal_aa = true,
            .adjustable_shadow_distance = true};
}

GraphicsSettings UltraRequest() {
    GraphicsSettings settings;
    settings.preset_revision = kGraphicsPresetRevision;
    settings.features = {.backend = GraphicsBackend::Vulkan,
                         .upscaler = GraphicsUpscaler::Dlss,
                         .ray_tracing = RayTracingTier::Full,
                         .hdr = true,
                         .mesh_shaders = true,
                         .temporal_aa = true,
                         .shadow_distance_m = 150.0,
                         .lighting = LightingPreset::UltraRt,
                         .look = LookStyle::Painterly};
    return settings;
}

bool HasReason(const GraphicsCapabilityState& state,
               GraphicsSetting setting,
               UnavailableCode code) {
    return std::any_of(
        state.unavailable.begin(), state.unavailable.end(), [&](const UnavailableReason& reason) {
            return reason.setting == setting && reason.code == code && !reason.message.empty();
        });
}

TEST(GraphicsCapabilitySettings, ResolvesHighestSupportedPresetAndRayTracingTier) {
    struct Profile {
        std::uint64_t bytes;
        GraphicsPreset quality;
        RayTracingTier ray_tracing;
        int resolution;
        double radius;
    };
    constexpr std::array profiles{
        Profile{3 * kGiB - 1, GraphicsPreset::Low, RayTracingTier::Off, 1024, 1500.0},
        Profile{3 * kGiB, GraphicsPreset::Medium, RayTracingTier::Off, 1536, 2250.0},
        Profile{6 * kGiB, GraphicsPreset::High, RayTracingTier::Reduced, 2048, 3000.0},
        Profile{8 * kGiB, GraphicsPreset::Ultra, RayTracingTier::Full, 2048, 3000.0}};
    const auto request = UltraRequest();
    for (const auto& profile : profiles) {
        SCOPED_TRACE(profile.bytes);
        auto adapter = FullAdapter();
        adapter.vram_budget_bytes = profile.bytes;
        const auto state = ResolveGraphicsCapabilities(request, adapter);
        EXPECT_EQ(state.requested.graphics.base_preset, GraphicsPreset::Ultra);
        EXPECT_EQ(state.requested.features, request.features);
        if (!state.effective) {
            ADD_FAILURE() << state.error;
            return;
        }
        const auto& effective = *state.effective;
        EXPECT_EQ(effective.graphics.base_preset, profile.quality);
        EXPECT_EQ(effective.graphics.values.shadow_resolution, profile.resolution);
        EXPECT_DOUBLE_EQ(effective.graphics.values.far_terrain_radius_m, profile.radius);
        EXPECT_DOUBLE_EQ(effective.graphics.values.far_outer_clip_m, profile.radius + 50.0);
        EXPECT_EQ(effective.features.ray_tracing, profile.ray_tracing);
        EXPECT_TRUE(state.fallback_notice.empty());
        if (profile.quality == GraphicsPreset::Ultra) {
            EXPECT_EQ(effective.features, request.features);
            EXPECT_TRUE(state.unavailable.empty());
        } else {
            EXPECT_TRUE(
                HasReason(state, GraphicsSetting::Quality, UnavailableCode::InsufficientVram));
            EXPECT_TRUE(
                HasReason(state, GraphicsSetting::RayTracing, UnavailableCode::InsufficientVram));
        }
    }
}

TEST(GraphicsCapabilitySettings, LowerPresetPreservesAValidCustomFadeRange) {
    auto settings = UltraRequest();
    settings.overrides.emplace("grass_fade_start_m", 60.0);
    auto adapter = FullAdapter();
    adapter.vram_budget_bytes = 2 * kGiB;
    const auto state = ResolveGraphicsCapabilities(settings, adapter);
    if (!state.effective) {
        ADD_FAILURE() << state.error;
        return;
    }
    const auto& values = state.effective->graphics.values;
    EXPECT_DOUBLE_EQ(values.grass_fade_start_m, 60.0);
    EXPECT_DOUBLE_EQ(values.grass_fade_end_m, 135.0);
    EXPECT_DOUBLE_EQ(values.render_scale, 0.67);
    EXPECT_TRUE(HasReason(state, GraphicsSetting::RenderScale, UnavailableCode::InsufficientVram));
    EXPECT_TRUE(
        HasReason(state, GraphicsSetting::ShadowResolution, UnavailableCode::InsufficientVram));
    EXPECT_TRUE(HasReason(state, GraphicsSetting::ViewDistance, UnavailableCode::InsufficientVram));
}

TEST(GraphicsCapabilitySettings, UnsupportedPathsAndOverridesEachHaveAnExplanation) {
    auto settings = UltraRequest();
    settings.overrides = {{"shadow_resolution", 2048.0},
                          {"far_terrain_radius_m", 3000.0},
                          {"texture_pool_mib", 8192.0}};
    AdapterCapabilities adapter;
    adapter.gl = true;
    adapter.compute = true;
    adapter.vram_budget_bytes = 3 * kGiB;
    const auto state = ResolveGraphicsCapabilities(settings, adapter);
    if (!state.effective) {
        ADD_FAILURE() << state.error;
        return;
    }
    const auto& features = state.effective->features;
    EXPECT_EQ(features.backend, GraphicsBackend::Gl);
    EXPECT_FALSE(features.hdr);
    EXPECT_FALSE(features.mesh_shaders);
    EXPECT_FALSE(features.temporal_aa);
    EXPECT_EQ(features.upscaler, GraphicsUpscaler::Off);
    EXPECT_EQ(features.ray_tracing, RayTracingTier::Off);
    EXPECT_DOUBLE_EQ(features.shadow_distance_m, 250.0);
    const auto& values = state.effective->graphics.values;
    EXPECT_EQ(values.shadow_resolution, 1536);
    EXPECT_EQ(values.texture_pool_mib, 2048);
    EXPECT_DOUBLE_EQ(values.far_terrain_radius_m, 2250.0);
    EXPECT_DOUBLE_EQ(values.far_outer_clip_m, 2300.0);
    using Setting = GraphicsSetting;
    using Code = UnavailableCode;
    EXPECT_TRUE(HasReason(state, Setting::Backend, Code::BackendUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::SwapchainFormat, Code::HdrUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::MeshShaders, Code::MeshShadersUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::TemporalAA, Code::TemporalAAUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::Upscaler, Code::DlssUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::RayTracing, Code::RayTracingUnsupported));
    EXPECT_TRUE(HasReason(state, Setting::ShadowDistance, Code::FixedShadowDistance));
    for (const auto setting : {Setting::Quality,
                               Setting::ShadowResolution,
                               Setting::ViewDistance,
                               Setting::TexturePool}) {
        EXPECT_TRUE(HasReason(state, setting, Code::InsufficientVram));
    }
    EXPECT_EQ(state.unavailable, ResolveGraphicsCapabilities(settings, adapter).unavailable);
}

TEST(GraphicsCapabilitySettings, ComputeAndBackendAvailabilityOverrideFeatureBits) {
    auto adapter = FullAdapter();
    adapter.dlss = false;
    const auto settings = UltraRequest();
    const auto alternative = ResolveGraphicsCapabilities(settings, adapter);
    if (!alternative.effective) {
        ADD_FAILURE() << alternative.error;
        return;
    }
    EXPECT_EQ(alternative.effective->features.upscaler, GraphicsUpscaler::Fsr);
    EXPECT_TRUE(
        HasReason(alternative, GraphicsSetting::Upscaler, UnavailableCode::DlssUnsupported));
    adapter.compute = false;
    const auto limited = ResolveGraphicsCapabilities(settings, adapter);
    if (!limited.effective) {
        ADD_FAILURE() << limited.error;
        return;
    }
    EXPECT_EQ(limited.effective->features.upscaler, GraphicsUpscaler::Off);
    EXPECT_EQ(limited.effective->features.ray_tracing, RayTracingTier::Off);
    EXPECT_TRUE(HasReason(limited, GraphicsSetting::Upscaler, UnavailableCode::ComputeRequired));
    EXPECT_TRUE(HasReason(limited, GraphicsSetting::RayTracing, UnavailableCode::ComputeRequired));
    const auto unavailable = ResolveGraphicsCapabilities(settings, {});
    EXPECT_FALSE(unavailable.effective.has_value());
    EXPECT_FALSE(unavailable.target.has_value());
    EXPECT_TRUE(HasReason(unavailable, GraphicsSetting::Backend, UnavailableCode::NoBackend));
}

TEST(GraphicsCapabilitySettings, RestartChangesStayPendingWhileOtherEditsTakeEffect) {
    const auto adapter = FullAdapter();
    GraphicsSettings initial;
    initial.preset_revision = kGraphicsPresetRevision;
    const auto startup = ResolveGraphicsCapabilities(initial, adapter);
    if (!startup.effective) {
        ADD_FAILURE() << startup.error;
        return;
    }
    auto settings = UltraRequest();
    settings.features.temporal_aa = false;
    settings.overrides = {{"render_scale", 0.7},
                          {"far_terrain_radius_m", 1000.0},
                          {"shadow_resolution", 1024.0},
                          {"texture_pool_mib", 512.0}};
    const GraphicsPresentation presentation{
        .pacing = {.vsync = false, .frame_cap = 60}, .fov = 60.0f, .hud_scale = 1.25f};
    const auto edit =
        ResolveGraphicsCapabilities(settings, adapter, {}, presentation, &*startup.effective);
    if (!edit.target || !edit.effective) {
        ADD_FAILURE() << edit.error;
        return;
    }
    using Setting = GraphicsSetting;
    for (const auto setting : {Setting::RenderScale,
                               Setting::ShadowDistance,
                               Setting::ViewDistance,
                               Setting::FieldOfView,
                               Setting::HudScale,
                               Setting::Lighting,
                               Setting::Look,
                               Setting::Vsync,
                               Setting::FrameCap}) {
        EXPECT_EQ(edit.changes.at(setting), ApplyMode::Live);
    }
    for (const auto setting : {Setting::TemporalAA,
                               Setting::RayTracing,
                               Setting::Upscaler,
                               Setting::MeshShaders,
                               Setting::ShadowResolution,
                               Setting::TexturePool}) {
        EXPECT_EQ(edit.changes.at(setting), ApplyMode::PipelineRebuild);
    }
    EXPECT_EQ(edit.changes.at(Setting::Backend), ApplyMode::RestartRequired);
    EXPECT_EQ(edit.changes.at(Setting::SwapchainFormat), ApplyMode::RestartRequired);
    const std::vector pending{Setting::Backend, Setting::SwapchainFormat};
    EXPECT_EQ(edit.pending_restart, pending);
    EXPECT_EQ(edit.target->features, settings.features);
    EXPECT_EQ(edit.effective->features.backend, GraphicsBackend::Gl);
    EXPECT_FALSE(edit.effective->features.hdr);
    EXPECT_DOUBLE_EQ(edit.effective->graphics.values.render_scale, 0.7);
    EXPECT_FALSE(edit.effective->graphics.values.taau);
    EXPECT_DOUBLE_EQ(edit.effective->graphics.values.shadow_splits_m.back(), 150.0);
    EXPECT_FALSE(edit.changes.contains(Setting::PresetEffects));
    EXPECT_EQ(edit.effective->features.ray_tracing, RayTracingTier::Full);
    const auto restarted = ResolveGraphicsCapabilities(settings, adapter, {}, presentation);
    if (!restarted.effective) {
        ADD_FAILURE() << restarted.error;
        return;
    }
    EXPECT_EQ(restarted.effective->features, settings.features);
    EXPECT_TRUE(restarted.pending_restart.empty());
    const auto unchanged =
        ResolveGraphicsCapabilities(settings, adapter, {}, presentation, &*restarted.effective);
    EXPECT_TRUE(unchanged.changes.empty());
}

TEST(GraphicsCapabilitySettings, LostDisplaySupportRequiresRestartBeforePublishing) {
    auto adapter = FullAdapter();
    const auto settings = UltraRequest();
    const auto startup = ResolveGraphicsCapabilities(settings, adapter);
    if (!startup.effective) {
        ADD_FAILURE() << startup.error;
        return;
    }
    adapter.vulkan = false;
    adapter.hdr = false;
    const auto change = ResolveGraphicsCapabilities(settings, adapter, {}, {}, &*startup.effective);
    EXPECT_FALSE(change.error.empty());
    EXPECT_FALSE(change.effective.has_value());
    const std::vector pending{GraphicsSetting::Backend, GraphicsSetting::SwapchainFormat};
    EXPECT_EQ(change.pending_restart, pending);
    if (!change.target) {
        ADD_FAILURE() << "A supported configuration must remain available at restart";
        return;
    }
    EXPECT_EQ(change.target->features.backend, GraphicsBackend::Gl);
    EXPECT_FALSE(change.target->features.hdr);
}

TEST(GraphicsCapabilitySettings, MalformedPreferencesPreserveLastValidOverlay) {
    auto config = SystemConfig::Defaults();
    config.user().graphics = UltraRequest();
    config.OverlayUserFromJsonString(R"({
        "settings_schema_version": 2,
        "user": {"graphics": {"base_preset": "low", "preset_revision": 1, "overrides": {},
                             "features": {"backend": "invalid"}}}
    })");
    EXPECT_EQ(config.settings_load_report().state, SettingsLoadState::Recovery);
    EXPECT_EQ(config.user().graphics.base_preset, GraphicsPreset::Ultra);
    EXPECT_EQ(config.user().graphics.features, UltraRequest().features);
}

TEST(GraphicsCapabilitySettings, UnknownLightingAndLookNamesAreRefused) {
    for (const char* features : {R"({"lighting": "medium"})", R"({"look": "sepia"})"}) {
        auto config = SystemConfig::Defaults();
        config.user().graphics = UltraRequest();
        config.OverlayUserFromJsonString(
            std::string(R"({"settings_schema_version": 2, "user": {"graphics": {)"
                        R"("base_preset": "low", "preset_revision": 1, "overrides": {}, )"
                        R"("features": )") +
            features + "}}}");
        EXPECT_EQ(config.settings_load_report().state, SettingsLoadState::Recovery) << features;
        EXPECT_EQ(config.user().graphics.features, UltraRequest().features) << features;
    }
}

TEST(GraphicsCapabilitySettings, OverlayRetainsIntentAcrossDriverFallbackAndRecovery) {
    const Luminumbra::TestSupport::ScopedTempFile file("capabilities_", ".json");
    auto config = SystemConfig::Defaults();
    auto& user = config.user();
    user.graphics = UltraRequest();
    user.graphics.overrides = {{"render_scale", 0.8}, {"shadow_resolution", 2048.0}};
    user.graphics.last_verified_fingerprint = FullAdapter().fingerprint;
    user.vsync = false;
    user.frame_cap = 120;
    user.fov = 65.0f;
    user.ui_scale = 1.5f;
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    const auto loaded =
        SystemConfig::LoadLayered(file.Path().parent_path() / "defaults.json", file.Path());
    ASSERT_EQ(loaded.settings_load_report().state, SettingsLoadState::Loaded);
    const auto& saved = loaded.user();
    EXPECT_EQ(saved.graphics.features, user.graphics.features);
    EXPECT_EQ(saved.graphics.overrides, user.graphics.overrides);
    EXPECT_EQ(saved.graphics.last_verified_fingerprint, user.graphics.last_verified_fingerprint);
    EXPECT_EQ(saved.frame_cap, 120);
    EXPECT_FALSE(saved.vsync);
    EXPECT_FLOAT_EQ(saved.fov, user.fov);
    EXPECT_FLOAT_EQ(saved.ui_scale, user.ui_scale);

    auto adapter = FullAdapter();
    adapter.fingerprint = "adapter|other driver";
    EXPECT_TRUE(ResolveGraphicsCapabilities(saved.graphics, adapter).fallback_notice.empty());
    adapter.quality_ceiling = GraphicsPreset::Medium;
    adapter.ray_tracing = false;
    const auto fallback =
        ResolveGraphicsCapabilities(saved.graphics, adapter, {{"render_scale", 1.0}});
    if (!fallback.effective) {
        ADD_FAILURE() << fallback.error;
        return;
    }
    EXPECT_FALSE(fallback.fallback_notice.empty());
    EXPECT_TRUE(HasReason(fallback, GraphicsSetting::Quality, UnavailableCode::AdapterLimit));
    EXPECT_EQ(fallback.requested.graphics.base_preset, GraphicsPreset::Ultra);
    EXPECT_DOUBLE_EQ(fallback.requested.graphics.values.render_scale, 0.8);
    EXPECT_EQ(fallback.effective->graphics.base_preset, GraphicsPreset::Medium);
    EXPECT_DOUBLE_EQ(fallback.effective->graphics.values.render_scale, 1.0);
    EXPECT_EQ(fallback.effective->features.ray_tracing, RayTracingTier::Off);
    const auto recovered = ResolveGraphicsCapabilities(saved.graphics, FullAdapter());
    if (!recovered.effective) {
        ADD_FAILURE() << recovered.error;
        return;
    }
    EXPECT_EQ(recovered.effective->features, user.graphics.features);
    EXPECT_EQ(recovered.effective->graphics.base_preset, GraphicsPreset::Ultra);
    EXPECT_TRUE(recovered.fallback_notice.empty());
}

TEST(GraphicsCapabilitySettings, ClientPublishesOnlyVerifiedSettingsAndShowsFallback) {
    using namespace Luminumbra::Client;
    HardwareInfo info;
    info.inputs.vendor = "Example";
    info.inputs.renderer = "Model";
    info.inputs.version = "Driver";
    info.inputs.dedicatedVideoMemoryBytes = 2 * kGiB;
    info.recommendation = ClassifyGraphicsPreset(info.inputs);
    const auto adapter = ClientGraphicsCapabilities(info, true);
    EXPECT_EQ(adapter.fingerprint, "EXAMPLE|MODEL|DRIVER");
    auto settings = UltraRequest();
    settings.last_verified_fingerprint = "previous";
    GraphicsSettingsState ui(settings, {});
    ResolvedGraphics result;
    std::string error;
    constexpr FramePacing pacing{.vsync = true, .frame_cap = 0};
    ASSERT_TRUE(ui.ResolveForApply(adapter, 45.0f, 1.0f, result, error, pacing));
    EXPECT_EQ(ui.Settings().last_verified_fingerprint, "previous");
    EXPECT_EQ(result.base_preset, GraphicsPreset::Low);
    EXPECT_TRUE(ui.ConfirmCapabilities());
    EXPECT_EQ(ui.Settings().last_verified_fingerprint, adapter.fingerprint);
    EXPECT_EQ(ui.Settings().features, settings.features);
    EXPECT_EQ(ui.Settings().base_preset, GraphicsPreset::Ultra);
    const auto display = ui.Display();
    EXPECT_EQ(display.effective.base_preset, GraphicsPreset::Low);
    EXPECT_NE(display.status.find("hardware or driver changed"), std::string::npos);
    EXPECT_NE(display.status.find("Vulkan"), std::string::npos);
    EXPECT_NE(display.preset_label.find("Ultra"), std::string::npos);
    EXPECT_NE(display.preset_label.find("Low"), std::string::npos);

    ui.Restore(settings);
    ASSERT_TRUE(ui.ResolveForApply(FullAdapter(), 45.0f, 1.0f, result, error, pacing));
    ui.Applied(false, 1.0);
    EXPECT_EQ(ui.Display().effective.base_preset, GraphicsPreset::Low);
    EXPECT_EQ(ui.Settings().last_verified_fingerprint, adapter.fingerprint);
    EXPECT_FALSE(ui.SavePending());
}

} // namespace
} // namespace luminumbra::core
