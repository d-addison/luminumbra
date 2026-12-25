#pragma once

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

enum class LookPreset {
    PhotorealDefault,
    AtmosphericFilm,
    StylisedPainterly
};

using LookRgb = std::array<double, 3>;

// Linear RGB multipliers. The ramp interpolates between its two ends by luminance.
// Unit multipliers and zero bias preserve the underlying PBR response.
struct LookParameters {
    double tone_curve = 1.0;
    double contrast = 1.0;
    double exposure_bias_ev = 0.0;
    LookRgb shadow_tint{1.0, 1.0, 1.0};
    LookRgb color_ramp_low{1.0, 1.0, 1.0};
    LookRgb color_ramp_high{1.0, 1.0, 1.0};
    LookRgb ambient_tint{1.0, 1.0, 1.0};
    double ambient_intensity = 1.0;
    double quantization = 0.0;
    double banding = 0.0;

    // Complete resolved values for captures and baseline comparisons.
    [[nodiscard]] nlohmann::json ToJson() const;

    bool operator==(const LookParameters&) const = default;
};

// An absent field inherits the previous layer. An explicit zero replaces it.
struct LookOverrides {
    std::optional<double> tone_curve;
    std::optional<double> contrast;
    std::optional<double> exposure_bias_ev;
    std::optional<LookRgb> shadow_tint;
    std::optional<LookRgb> color_ramp_low;
    std::optional<LookRgb> color_ramp_high;
    std::optional<LookRgb> ambient_tint;
    std::optional<double> ambient_intensity;
    std::optional<double> quantization;
    std::optional<double> banding;

    bool operator==(const LookOverrides&) const = default;
};

class LookModel {
public:
    static constexpr int look_model_version = 1;

    LookModel() = default;
    explicit LookModel(LookPreset preset);

    // Both entry points validate every layer before publishing a model. Parse also
    // rejects duplicate JSON keys before they can overwrite an earlier value.
    [[nodiscard]] static std::optional<LookModel> Parse(std::string_view bytes, std::string& error);
    [[nodiscard]] static std::optional<LookModel> FromJson(const nlohmann::json& document,
                                                           std::string& error);
    [[nodiscard]] nlohmann::json ToJson() const;

    [[nodiscard]] LookPreset preset() const noexcept {
        return m_preset;
    }

    // Apply the preset, global overrides, biome and scene in that order.
    [[nodiscard]] LookParameters Resolve(std::string_view biome = {},
                                         std::string_view scene = {}) const;

    bool operator==(const LookModel&) const = default;

private:
    using Layers = std::map<std::string, LookOverrides, std::less<>>;
    LookPreset m_preset = LookPreset::PhotorealDefault;
    LookOverrides m_global;
    Layers m_biomes;
    Layers m_scenes;
};

} // namespace Luminumbra::Rendering
