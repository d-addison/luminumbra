#pragma once

// Finish-class defaults and validation for the prefab material `wear` object.
// The object is optional: a material without it never wears. A present object
// names a finish class (default matte_dielectric) and may override any knob.
// ResolveWear returns the complete object, so every consumer reads every key.
// Knob meanings are documented in docs/prop-kit-contract.md.

#include "PrefabValidation.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <set>
#include <string>
#include <string_view>

namespace Luminumbra::Authoring {

struct WearDefaults {
    std::string_view finish_class;
    bool enabled;
    double edge_gain;
    double edge_threshold;
    double grime_gain;
    double grime_threshold;
    std::array<double, 3> layer_albedo;
    double layer_roughness;
    double layer_metallic;
    std::array<double, 3> grime_color;
    double grime_roughness;
    double layer_contrast;
    double layer_height_influence;
    double cavity_ao;
    double macro_amplitude;
    double macro_scale;
};

// Defaults per finish class in tools/blender/kit_finish.json.
constexpr auto kWearDefaults = std::to_array<WearDefaults>({
    {"matte_dielectric",
     true,
     0.35,
     0.4,
     0.5,
     0.3,
     {0.78, 0.75, 0.68},
     0.8,
     0.0,
     {0.45, 0.4, 0.34},
     0.1,
     2.5,
     0.5,
     0.5,
     0.06,
     0.35},
    {"painted_worn_metal",
     true,
     1.0,
     0.35,
     0.7,
     0.3,
     {0.62, 0.6, 0.57},
     0.35,
     1.0,
     {0.35, 0.3, 0.26},
     0.15,
     3.0,
     0.6,
     0.6,
     0.08,
     0.35},
    {"glass",
     false,
     0.0,
     0.4,
     0.0,
     0.3,
     {1, 1, 1},
     0.1,
     0.0,
     {1, 1, 1},
     0.0,
     1.0,
     0.0,
     0.0,
     0.0,
     1.0},
});

inline const WearDefaults& WearDefaultsFor(std::string_view finish_class) {
    for (const auto& defaults : kWearDefaults)
        if (defaults.finish_class == finish_class)
            return defaults;
    Detail::Require(false, "Unknown wear finish class");
    return kWearDefaults.front();
}

// Validates an authored `wear` object and returns the fully resolved object.
inline nlohmann::json ResolveWear(const nlohmann::json& wear) {
    using Json = nlohmann::json;
    Detail::Require(wear.is_object(), "Material wear must be an object");
    static const std::set<std::string> allowed{"finish_class",
                                               "enabled",
                                               "edge_gain",
                                               "edge_threshold",
                                               "grime_gain",
                                               "grime_threshold",
                                               "layer_albedo",
                                               "layer_roughness",
                                               "layer_metallic",
                                               "grime_color",
                                               "grime_roughness",
                                               "layer_contrast",
                                               "layer_height_influence",
                                               "cavity_ao",
                                               "macro_amplitude",
                                               "macro_scale"};
    for (const auto& [key, value] : wear.items())
        Detail::Require(allowed.contains(key), "Unsupported material wear field");

    std::string finish_class = "matte_dielectric";
    if (wear.contains("finish_class")) {
        Detail::Require(wear.at("finish_class").is_string(), "Wear finish class must be a string");
        finish_class = wear.at("finish_class").get<std::string>();
    }
    const WearDefaults& d = WearDefaultsFor(finish_class);

    const auto number = [&](const char* key, double fallback, double low, double high) {
        if (!wear.contains(key))
            return fallback;
        const auto& value = wear.at(key);
        Detail::Require(value.is_number(), "Wear value must be numeric");
        const double result = value.get<double>();
        Detail::Require(std::isfinite(result) && result >= low && result <= high,
                        "Wear value is outside the supported range");
        return result;
    };
    const auto color = [&](const char* key, const std::array<double, 3>& fallback) {
        if (!wear.contains(key))
            return Json(fallback);
        const auto& value = wear.at(key);
        Detail::Require(value.is_array() && value.size() == 3, "Wear color needs three values");
        Json result = Json::array();
        for (const auto& item : value) {
            Detail::Require(item.is_number(), "Wear color must be numeric");
            const double channel = item.get<double>();
            Detail::Require(std::isfinite(channel) && channel >= 0 && channel <= 1,
                            "Wear color is outside [0, 1]");
            result.push_back(channel);
        }
        return result;
    };
    bool enabled = d.enabled;
    if (wear.contains("enabled")) {
        Detail::Require(wear.at("enabled").is_boolean(), "Wear enabled flag must be boolean");
        enabled = wear.at("enabled").get<bool>();
    }

    Json resolved = Json::object();
    resolved["finish_class"] = finish_class;
    resolved["enabled"] = enabled;
    resolved["edge_gain"] = number("edge_gain", d.edge_gain, 0, 1);
    resolved["edge_threshold"] = number("edge_threshold", d.edge_threshold, 0, 0.99);
    resolved["grime_gain"] = number("grime_gain", d.grime_gain, 0, 1);
    resolved["grime_threshold"] = number("grime_threshold", d.grime_threshold, 0, 0.99);
    resolved["layer_albedo"] = color("layer_albedo", d.layer_albedo);
    resolved["layer_roughness"] = number("layer_roughness", d.layer_roughness, 0, 1);
    resolved["layer_metallic"] = number("layer_metallic", d.layer_metallic, 0, 1);
    resolved["grime_color"] = color("grime_color", d.grime_color);
    resolved["grime_roughness"] = number("grime_roughness", d.grime_roughness, 0, 1);
    resolved["layer_contrast"] = number("layer_contrast", d.layer_contrast, 1, 16);
    resolved["layer_height_influence"] =
        number("layer_height_influence", d.layer_height_influence, 0, 1);
    resolved["cavity_ao"] = number("cavity_ao", d.cavity_ao, 0, 1);
    resolved["macro_amplitude"] = number("macro_amplitude", d.macro_amplitude, 0, 0.5);
    resolved["macro_scale"] = number("macro_scale", d.macro_scale, 0.01, 64);
    return resolved;
}

} // namespace Luminumbra::Authoring
