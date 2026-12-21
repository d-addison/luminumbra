#pragma once

#include "../app/WorldContentKit.h"
#include "Landmarks.h"
#include <luminumbra/rendering/StaticScene.h>
#include <nlohmann/json.hpp>
#include <numbers>
#include <stdexcept>

namespace Luminumbra::Rendering {

// One sidecar for the whole chain. Mask identities refer to the immutable
// compiled emissive textures, never to paths resolved during a frame.
struct AtlasEmission {
    std::array<double, 3> color{};
    double intensity{}, response{}, amplitude{}, hz{}, radius{};
    std::string sound_id, hum;
    std::vector<std::shared_ptr<const StaticMaterial>> levels;

    double pulse(double seconds) const {
        return 1 + amplitude * std::sin(2 * std::numbers::pi * hz * seconds);
    }

    StaticMaterial material(std::size_t lod, double seconds) const {
        auto result = *levels.at(lod);
        // The versioned profile owns the absolute intensity, including when
        // the source material already carries a glTF strength.
        result.emissive = color;
        result.emissive_strength = 1;
        result.glow_intensity = intensity;
        result.glow_pulse = pulse(seconds);
        result.glow_response = response;
        result.landmark_radius = radius;
        result.landmark_hum = hum;
        return result;
    }

    Landmark landmark(std::uint64_t id, glm::vec3 position, double seconds) const {
        return {id,
                {position,
                 static_cast<float>(radius),
                 {static_cast<float>(color[0]),
                  static_cast<float>(color[1]),
                  static_cast<float>(color[2])},
                 static_cast<float>(intensity * pulse(seconds))},
                hum};
    }
};

inline AtlasEmission
AdmitEmission(const Client::App::WorldContentKit& kit,
              const nlohmann::json& row,
              const nlohmann::json& bank,
              std::span<const std::shared_ptr<const StaticMaterial>> levels) try {
    const auto require = [](bool ok, const char* why) {
        if (!ok)
            throw std::invalid_argument(why);
    };
    require(row.at("schema") == "luminumbra.emission.v1" && row.at("kit_id") == kit.kitId &&
                row.at("material_version").is_number_integer() &&
                row.at("material_version") == kit.materialVersion,
            "emission identity");
    const auto part = kit.parts.find(row.at("part").get<std::string>());
    if (part == kit.parts.end())
        throw std::invalid_argument("missing emission part");
    const auto& prop = part->second.prop;
    if (!prop.has_value())
        throw std::invalid_argument("non-luminous material");
    require(prop->materialId == "glass" && row.at("material") == "LuminCrystal" &&
                std::ranges::none_of(prop->materialSlots,
                                     [](const auto& slot) { return slot.second == "soil"; }),
            "non-luminous material");
    const auto& masks = row.at("masks");
    require(!levels.empty() && levels.size() == part->second.lodGlbs.size() && masks.is_array() &&
                masks.size() == levels.size(),
            "emission mask count");
    AtlasEmission result;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        require(levels[i] != nullptr, "missing emission material");
        const auto& mask =
            levels[i]->textures[static_cast<std::size_t>(StaticTextureRole::Emissive)].texture;
        require(mask && mask->encoding == StaticEncoding::Srgb && !mask->identity.empty() &&
                    masks.at(i) == mask->identity && !mask->mips.empty() &&
                    !mask->mips.front().rgba8.empty(),
                "missing emission mask");
        result.levels.push_back(levels[i]);
    }
    const auto scalar = [&](const nlohmann::json& value, double limit, const char* message) {
        require(value.is_number(), message);
        const double v = value.get<double>();
        require(v >= 0 && v <= limit, message);
        return v;
    };
    const auto& rgb = row.at("linear_rgb");
    require(rgb.is_array() && rgb.size() == 3, "emission RGB");
    for (std::size_t i = 0; i < 3; ++i)
        result.color[i] = scalar(rgb.at(i), 1, "emission RGB");
    result.intensity = scalar(row.at("intensity"), 8, "emission intensity");
    result.response = scalar(row.at("aether_response"), 1, "aether response");
    result.radius = scalar(row.at("radius_m"), kLandmarkRadius, "landmark radius");
    result.amplitude = scalar(row.at("pulse_amplitude"), .1, "pulse amplitude");
    result.hz = scalar(row.at("pulse_hz"), .5, "pulse frequency");
    if (row.contains("hum")) {
        const auto& hum = row.at("hum");
        require(hum.at("acoustic_version").is_number_integer() &&
                    hum.at("acoustic_version") == kit.acousticVersion,
                "hum version");
        result.sound_id = hum.at("sound_id").get<std::string>();
        result.hum = hum.at("event").get<std::string>();
        require(!result.sound_id.empty() && !result.hum.empty() && result.radius > 0 &&
                    !result.hum.starts_with("footstep_") && bank.at("bank_id") == "sfx_main" &&
                    bank.at("events").contains(result.hum),
                "hum binding");
        const auto& e = bank.at("events").at(result.hum);
        require(
            e.value("is_3d", false) && !e.value("is_2d", false) && e.at("files").is_array() &&
                !e.at("files").empty() &&
                std::ranges::all_of(
                    e.at("files"), [](const auto& file) { return file.is_string() && file != ""; }),
            "spatial hum");
    }
    return result;
} catch (const nlohmann::json::exception& e) {
    throw std::invalid_argument(e.what());
}
} // namespace Luminumbra::Rendering
