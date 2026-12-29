#pragma once

#include "luminumbra_common/core/GraphicsCapabilitySettings.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

// What the settings screen must tell the player about one row, by its data-key.
struct GraphicsRow {
    // Nothing can be chosen here on this machine, so the control is disabled.
    bool locked = false;
    // Choices shown but not selectable.
    std::vector<std::string> unavailable_options{};
    std::string reason{};
};
using GraphicsRows = std::map<std::string, GraphicsRow, std::less<>>;

// Low-latency presentation has no setting behind it yet; its row only explains that.
inline constexpr std::string_view kLatencyRow = "latency";

template<typename Enum, std::size_t Count>
struct GraphicsChoices {
    std::array<std::string_view, Count> names; // Index equals the enum value.

    [[nodiscard]] bool parse(std::string_view text, Enum& value) const {
        const auto found = std::find(names.begin(), names.end(), text);
        if (found == names.end())
            return false;
        value = static_cast<Enum>(std::distance(names.begin(), found));
        return true;
    }
    [[nodiscard]] std::string name(Enum value) const {
        return std::string(names.at(static_cast<std::size_t>(value)));
    }
};

inline constexpr GraphicsChoices<luminumbra::core::GraphicsBackend, 2> kBackendChoices{
    {"gl", "vulkan"}};
inline constexpr GraphicsChoices<luminumbra::core::GraphicsUpscaler, 3> kUpscalerChoices{
    {"off", "fsr", "dlss"}};
inline constexpr GraphicsChoices<luminumbra::core::RayTracingTier, 3> kRayTracingChoices{
    {"off", "reduced", "full"}};
inline constexpr GraphicsChoices<luminumbra::core::LightingPreset, 3> kLightingChoices{
    {"low", "high", "ultra-rt"}};
inline constexpr GraphicsChoices<luminumbra::core::LookStyle, 3> kLookChoices{
    {"natural", "film", "painterly"}};
inline constexpr GraphicsChoices<bool, 2> kSwitchChoices{{"off", "on"}};

// The row's range. A longer distance stretches the same shadow map over more ground, so
// a larger hand-edited value is honoured but not offered.
inline constexpr double kMinShadowDistanceRow = 50.0;
inline constexpr double kMaxShadowDistanceRow = 250.0;

// The rows a player can edit in GraphicsFeatures. Mesh shaders have no row: no renderer
// path draws with them, so there is nothing to turn on or off.
[[nodiscard]] inline std::map<std::string, std::string>
GraphicsFeatureValues(const luminumbra::core::GraphicsFeatures& features) {
    return {{"backend", kBackendChoices.name(features.backend)},
            {"upscaler", kUpscalerChoices.name(features.upscaler)},
            {"ray_tracing", kRayTracingChoices.name(features.ray_tracing)},
            {"hdr", kSwitchChoices.name(features.hdr)},
            {"temporal_aa", kSwitchChoices.name(features.temporal_aa)},
            {"shadow_distance",
             std::to_string(std::lround(std::clamp(
                 features.shadow_distance_m, kMinShadowDistanceRow, kMaxShadowDistanceRow)))},
            {"lighting", kLightingChoices.name(features.lighting)},
            {"look", kLookChoices.name(features.look)}};
}

[[nodiscard]] inline bool IsGraphicsFeature(std::string_view key) {
    return key == "backend" || key == "upscaler" || key == "ray_tracing" || key == "hdr" ||
           key == "temporal_aa" || key == "shadow_distance" || key == "lighting" || key == "look";
}

// Leaves the features unchanged for an unknown key or value.
[[nodiscard]] inline bool SetGraphicsFeature(luminumbra::core::GraphicsFeatures& features,
                                             std::string_view key,
                                             std::string_view value) {
    if (key == "backend")
        return kBackendChoices.parse(value, features.backend);
    if (key == "upscaler")
        return kUpscalerChoices.parse(value, features.upscaler);
    if (key == "ray_tracing")
        return kRayTracingChoices.parse(value, features.ray_tracing);
    if (key == "hdr")
        return kSwitchChoices.parse(value, features.hdr);
    if (key == "temporal_aa")
        return kSwitchChoices.parse(value, features.temporal_aa);
    if (key == "lighting")
        return kLightingChoices.parse(value, features.lighting);
    if (key == "look")
        return kLookChoices.parse(value, features.look);
    if (key == "shadow_distance") {
        double metres = 0.0;
        const auto* end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, metres);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !(metres >= kMinShadowDistanceRow) ||
            !(metres <= kMaxShadowDistanceRow))
            return false;
        features.shadow_distance_m = metres;
        return true;
    }
    return false;
}

[[nodiscard]] inline std::string_view GraphicsRowKey(luminumbra::core::GraphicsSetting setting) {
    using enum luminumbra::core::GraphicsSetting;
    switch (setting) {
        case Backend:
            return "backend";
        case SwapchainFormat:
            return "hdr";
        case Quality:
            return "preset";
        case Upscaler:
            return "upscaler";
        case RayTracing:
            return "ray_tracing";
        case TemporalAA:
            return "temporal_aa";
        case ShadowResolution:
            return "shadow_resolution";
        case ShadowDistance:
            return "shadow_distance";
        case Lighting:
            return "lighting";
        case Look:
            return "look";
        case ViewDistance:
            return "far_terrain_radius_m";
        case RenderScale:
            return "render_scale";
        case TexturePool:
            return "texture_pool_mib";
        default:
            return {};
    }
}

// Rows the adapter restricts, whether or not the player asked for them, plus the
// substitutions the resolver made for this player's request.
[[nodiscard]] inline GraphicsRows
BuildGraphicsRows(const luminumbra::core::AdapterCapabilities& adapter,
                  const std::vector<luminumbra::core::UnavailableReason>& unavailable) {
    GraphicsRows rows;
    const auto limit = [&](std::string_view key,
                           std::vector<std::string> options,
                           std::size_t option_count,
                           std::string_view reason) {
        if (options.empty())
            return;
        auto& row = rows[std::string(key)];
        row.locked = options.size() + 1 >= option_count;
        row.unavailable_options = std::move(options);
        row.reason = reason;
    };
    std::vector<std::string> missing;
    if (!adapter.gl)
        missing.emplace_back("gl");
    if (!adapter.vulkan)
        missing.emplace_back("vulkan");
    limit("backend",
          std::exchange(missing, {}),
          2,
          adapter.gl ? "Vulkan is unavailable." : "OpenGL is unavailable.");
    if (!adapter.fsr || !adapter.compute)
        missing.emplace_back("fsr");
    if (!adapter.dlss || !adapter.compute)
        missing.emplace_back("dlss");
    limit("upscaler",
          missing,
          3,
          missing.size() == 2 ? "No upscaler is available with this renderer."
          : adapter.fsr       ? "DLSS is unavailable."
                              : "FSR is unavailable.");
    missing.clear();
    if (!adapter.ray_tracing || !adapter.compute)
        missing = {"reduced", "full"};
    limit("ray_tracing",
          std::exchange(missing, {}),
          3,
          "Ray tracing is unavailable with this renderer.");
    if (!adapter.hdr)
        missing.emplace_back("on");
    limit("hdr", std::exchange(missing, {}), 2, "HDR output is unavailable with this renderer.");
    if (!adapter.temporal_aa)
        missing.emplace_back("on");
    limit("temporal_aa",
          std::exchange(missing, {}),
          2,
          "Temporal anti-aliasing is turned off for this run.");
    if (!adapter.adjustable_shadow_distance)
        rows["shadow_distance"] = {.locked = true,
                                   .reason = "Shadow distance is fixed with this renderer."};
    rows[std::string(kLatencyRow)] = {
        .locked = true, .reason = "Latency reduction is unavailable with this renderer."};

    for (const auto& entry : unavailable) {
        const auto key = GraphicsRowKey(entry.setting);
        if (!key.empty())
            rows[std::string(key)].reason = entry.message;
    }
    return rows;
}

} // namespace Luminumbra::Client
