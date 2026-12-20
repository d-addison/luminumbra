#pragma once

#include "luminumbra_common/authoring/GlassOptics.h"

#include <nlohmann/json.hpp>
#include <set>
#include <string_view>
#include <vector>

namespace Luminumbra::KitGlassImport {
using Json = nlohmann::json;
using Authoring::LMeshGlass;
constexpr auto kTransmission = "KHR_materials_transmission";
constexpr auto kVolume = "KHR_materials_volume";
constexpr auto kIor = "KHR_materials_ior";
constexpr auto kEmissiveStrength = "KHR_materials_emissive_strength";

struct Material {
    LMeshGlass optics;
    int uv = -1;
};

inline bool GlassName(std::string_view name) {
    if (name == "glass")
        return true;
    if (!name.starts_with("glass_") || name.ends_with('_') || name.find("__") != name.npos)
        return false;
    return name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == name.npos;
}

inline bool Fields(const Json& object, std::initializer_list<std::string_view> allowed) {
    if (!object.is_object())
        return false;
    for (const auto& [key, value] : object.items())
        if (std::ranges::find(allowed, key) == allowed.end())
            return false;
    return true;
}

inline bool
Scalar(const Json& object, const char* key, float& result, double low = 0, double high = 1) {
    if (!object.contains(key))
        return true;
    const auto& value = object.at(key);
    if (!value.is_number() || value < low || value > high)
        return false;
    result = value.get<float>();
    return true;
}

inline bool
Map(const Json& object, const char* key, Material& material, size_t slot, size_t count) {
    if (!object.contains(key))
        return true;
    const auto& info = object.at(key);
    if (!info.contains("index") || !info.at("index").is_number_unsigned() ||
        info.at("index") >= count || info.at("index") >= UINT32_MAX || info.contains("extensions"))
        return false;
    if (info.contains("texCoord") &&
        (!info.at("texCoord").is_number_unsigned() || info.at("texCoord") > 7))
        return false;
    const int uv = info.value("texCoord", 0);
    if (material.uv >= 0 && material.uv != uv)
        return false;
    material.uv = uv;
    material.optics.maps[slot] = info.at("index").get<std::uint32_t>() + 1;
    return true;
}

inline bool Decode(const Json& source,
                   size_t textures,
                   Material& material,
                   bool allow_emissive_strength = false) {
    const auto& ext = source.at("extensions");
    if (!ext.is_object())
        return false;
    for (const auto& [key, value] : ext.items()) {
        if (key == kTransmission || key == kIor || key == kVolume)
            continue;
        if (allow_emissive_strength && key == kEmissiveStrength)
            continue;
        return false;
    }
    if (!ext.contains(kTransmission) || !source.contains("name") ||
        !source.at("name").is_string() ||
        !GlassName(source.at("name").get_ref<const std::string&>()) ||
        !source.contains("alphaMode") || source.at("alphaMode") != "BLEND" ||
        (source.contains("doubleSided") && source.at("doubleSided") != false) ||
        !source.contains("pbrMetallicRoughness"))
        return false;
    if (source.contains("extras")) {
        const auto& extras = source.at("extras");
        if (!extras.is_object() || (extras.contains("luminumbra_material_class") &&
                                    extras.at("luminumbra_material_class") != "glass"))
            return false;
    }
    const auto& pbr = source.at("pbrMetallicRoughness");
    const auto& transmission = ext.at(kTransmission);
    const auto empty = Json::object();
    const auto& ior = ext.contains(kIor) ? ext.at(kIor) : empty;
    const auto& volume = ext.contains(kVolume) ? ext.at(kVolume) : empty;
    auto& optics = material.optics;
    if (!pbr.contains("metallicFactor") || pbr.at("metallicFactor") != 0 ||
        !Fields(transmission, {"transmissionFactor", "transmissionTexture"}) ||
        !Fields(ior, {"ior"}) ||
        !Fields(
            volume,
            {"thicknessFactor", "attenuationDistance", "attenuationColor", "thicknessTexture"}) ||
        !Scalar(transmission, "transmissionFactor", optics.transmission) ||
        !Scalar(ior, "ior", optics.ior, 1, 2.5) ||
        !Scalar(volume, "thicknessFactor", optics.thickness, 0, 2) ||
        !Scalar(volume, "attenuationDistance", optics.attenuation_distance, .001, 1000) ||
        !Scalar(pbr, "roughnessFactor", optics.roughness))
        return false;
    if (volume.contains("attenuationColor")) {
        const auto& rgb = volume.at("attenuationColor");
        if (!rgb.is_array() || rgb.size() != 3)
            return false;
        for (size_t i = 0; i < rgb.size(); ++i) {
            if (!rgb.at(i).is_number() || rgb.at(i) < 0 || rgb.at(i) > 1)
                return false;
            optics.attenuation_color[i] = rgb.at(i).get<float>();
        }
    }
    return optics.valid() && Map(pbr, "baseColorTexture", material, 0, textures) &&
           Map(pbr, "metallicRoughnessTexture", material, 1, textures) &&
           Map(source, "emissiveTexture", material, 2, textures) &&
           Map(volume, "thicknessTexture", material, 3, textures) &&
           Map(transmission, "transmissionTexture", material, 4, textures);
}

// Inspect the original JSON once. cgltf coerces some non-numeric values to
// floats and loses the distinction between omitted and authored defaults.
inline bool Read(std::string_view json,
                 size_t textures,
                 std::vector<Material>& materials,
                 bool allow_kit_finishes = false) {
    if (json.find("extensions") == json.npos && json.find("\\u") == json.npos)
        return true;
    const auto doc = Json::parse(json, nullptr, false);
    if (doc.is_discarded() ||
        (!materials.empty() && (!doc.contains("materials") || !doc.at("materials").is_array() ||
                                doc.at("materials").size() != materials.size())))
        return false;
    std::set<std::string> used;
    for (size_t i = 0; i < materials.size(); ++i) {
        const auto& source = doc.at("materials").at(i);
        if (!source.contains("extensions"))
            continue;
        const auto& ext = source.at("extensions");
        if (!ext.is_object())
            return false;
        const bool namedGlass = source.contains("name") && source.at("name").is_string() &&
                                GlassName(source.at("name").get_ref<const std::string&>());
        if (allow_kit_finishes) {
            // Kit finishes (glossy_dielectric, subsurface, etc.) validate their own
            // IOR/volume/emissive extensions via KitFinish. Here decode refractive glass
            // candidates (and still reject transmission on non-glass materials).
            if (!ext.contains(kTransmission) &&
                !(namedGlass && (ext.contains(kVolume) || ext.contains(kIor))))
                continue;
        } else if (!ext.contains(kTransmission) && !ext.contains(kVolume) && !ext.contains(kIor) &&
                   (!namedGlass || ext.empty())) {
            continue;
        }
        if (!Decode(source, textures, materials[i], allow_kit_finishes))
            return false;
        for (const auto& [key, value] : ext.items())
            used.insert(key);
    }
    if (allow_kit_finishes)
        return true;
    for (const auto field : {"extensionsRequired", "extensionsUsed"}) {
        if (!doc.contains(field))
            continue;
        if (!doc.at(field).is_array())
            return false;
        for (const auto& key : doc.at(field)) {
            if (key == "KHR_texture_transform")
                continue;
            if ((!used.empty() || key == kIor || key == kVolume || key == kTransmission) &&
                (!key.is_string() || !used.contains(key.get_ref<const std::string&>())))
                return false;
        }
    }
    return true;
}
} // namespace Luminumbra::KitGlassImport
