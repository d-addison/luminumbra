#include "LookModel.h"

#include "luminumbra_common/core/JsonCompare.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;

constexpr auto kSchema = "luminumbra.look_model.v1";

struct PresetDefinition {
    const char* name;
    LookPreset preset;
    LookParameters parameters;
};

constexpr auto kPresets = std::to_array<PresetDefinition>({
    {"PhotorealDefault", LookPreset::PhotorealDefault, {}},
    {"AtmosphericFilm",
     LookPreset::AtmosphericFilm,
     {.tone_curve = 0.85,
      .contrast = 1.12,
      .exposure_bias_ev = -0.25,
      .shadow_tint = {0.90, 0.96, 1.08},
      .color_ramp_high = {1.05, 1.0, 0.92},
      .ambient_tint = {0.95, 1.0, 1.04}}},
    {"StylisedPainterly",
     LookPreset::StylisedPainterly,
     {.tone_curve = 1.15,
      .contrast = 1.25,
      .color_ramp_low = {0.78, 0.85, 1.1},
      .color_ramp_high = {1.15, 1.02, 0.84},
      .ambient_intensity = 1.15,
      .quantization = 0.65,
      .banding = 0.4}},
});

const PresetDefinition& Definition(LookPreset preset) {
    const auto it = std::ranges::find(kPresets, preset, &PresetDefinition::preset);
    if (it == kPresets.end())
        throw std::invalid_argument("/preset: unknown look preset");
    return *it;
}

// Share the field bindings across validation, serialization and resolution.
template<typename T>
struct LookField {
    const char* name;
    std::optional<T> LookOverrides::*patch;
    T LookParameters::*target;
    double minimum;
    double maximum;
    bool stylization = false;
};

constexpr auto kScalars = std::to_array<LookField<double>>({
    {"tone_curve", &LookOverrides::tone_curve, &LookParameters::tone_curve, 0.5, 2.0},
    {"contrast", &LookOverrides::contrast, &LookParameters::contrast, 0.0, 2.0},
    {"exposure_bias_ev",
     &LookOverrides::exposure_bias_ev,
     &LookParameters::exposure_bias_ev,
     -8.0,
     8.0},
    {"ambient_intensity",
     &LookOverrides::ambient_intensity,
     &LookParameters::ambient_intensity,
     0.0,
     4.0},
    {"quantization", &LookOverrides::quantization, &LookParameters::quantization, 0.0, 1.0, true},
    {"banding", &LookOverrides::banding, &LookParameters::banding, 0.0, 1.0, true},
});

constexpr auto kColors = std::to_array<LookField<LookRgb>>({
    {"shadow_tint", &LookOverrides::shadow_tint, &LookParameters::shadow_tint, 0.0, 2.0},
    {"color_ramp_low", &LookOverrides::color_ramp_low, &LookParameters::color_ramp_low, 0.0, 2.0},
    {"color_ramp_high",
     &LookOverrides::color_ramp_high,
     &LookParameters::color_ramp_high,
     0.0,
     2.0},
    {"ambient_tint", &LookOverrides::ambient_tint, &LookParameters::ambient_tint, 0.0, 2.0},
});

template<typename Visitor>
void VisitOverrides(const LookOverrides& layer, Visitor visit) {
    for (const auto& field : kScalars) {
        if (const auto& value = layer.*field.patch)
            visit(field, *value);
    }
    for (const auto& field : kColors) {
        if (const auto& value = layer.*field.patch)
            visit(field, *value);
    }
}

Json Encode(const LookOverrides& layer) {
    Json result = Json::object();
    VisitOverrides(
        layer, [&](const auto& field, const auto& value) { result.emplace(field.name, value); });
    return result;
}

[[noreturn]] void Reject(const std::string& path, const std::string& reason) {
    throw std::invalid_argument(path + ": " + reason);
}

bool ValidId(std::string_view id, bool biome) {
    if (id.empty() || id.size() > 64)
        return false;
    const auto lower = [](char c) {
        return c >= 'a' && c <= 'z';
    };
    if (lower(id.front())) {
        return std::ranges::all_of(
            id, [&](char c) { return lower(c) || (c >= '0' && c <= '9') || c == '_'; });
    }
    // Biome tables also use numeric IDs. Require their canonical decimal spelling.
    if (!biome || (id.size() > 1 && id.front() == '0'))
        return false;
    unsigned number = 0;
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), number);
    return parsed.ec == std::errc{} && parsed.ptr == id.data() + id.size() && number <= 254;
}

double ReadNumber(const Json& value, const std::string& path, double minimum, double maximum) {
    if (!value.is_number())
        Reject(path, "expected a number");
    const double number = value.get<double>();
    if (!std::isfinite(number))
        Reject(path, "expected a finite number");
    if (number < minimum || number > maximum)
        Reject(path,
               "out of range [" + std::to_string(minimum) + ", " + std::to_string(maximum) + "]");
    return number;
}

LookOverrides ReadLayer(const Json& layer, const std::string& path, LookPreset preset) {
    if (!layer.is_object() || layer.empty())
        Reject(path, "expected a non-empty override object");

    LookOverrides result;
    for (const auto& [key, value] : layer.items()) {
        const auto field_path = path + "/" + key;
        const auto scalar = std::ranges::find(kScalars, key, &LookField<double>::name);
        if (scalar != kScalars.end()) {
            const double number = ReadNumber(value, field_path, scalar->minimum, scalar->maximum);
            if (scalar->stylization && preset == LookPreset::PhotorealDefault && number != 0.0)
                Reject(field_path, "PhotorealDefault requires zero");
            result.*scalar->patch = number;
            continue;
        }
        const auto color = std::ranges::find(kColors, key, &LookField<LookRgb>::name);
        if (color == kColors.end())
            Reject(field_path, "unknown look parameter");

        LookRgb rgb{};
        if (!value.is_array() || value.size() != rgb.size())
            Reject(field_path, "expected three RGB channels");
        for (std::size_t i = 0; i < rgb.size(); ++i) {
            rgb.at(i) = ReadNumber(
                value.at(i), field_path + "/" + std::to_string(i), color->minimum, color->maximum);
        }
        result.*color->patch = rgb;
    }
    return result;
}

} // namespace

Json LookParameters::ToJson() const {
    Json result = Json::object();
    for (const auto& field : kScalars)
        result.emplace(field.name, this->*field.target);
    for (const auto& field : kColors)
        result.emplace(field.name, this->*field.target);
    return result;
}

LookModel::LookModel(LookPreset preset)
    : m_preset(Definition(preset).preset) {}

std::optional<LookModel> LookModel::Parse(std::string_view bytes, std::string& error) {
    namespace Limits = Persistence::SavedInputLimits;
    if (bytes.size() > Limits::kPresetBytes || !Limits::JsonDepthAllowed(bytes) ||
        bytes.find('\0') != std::string_view::npos) {
        error = "/: invalid JSON size, nesting depth or embedded zero byte";
        return std::nullopt;
    }

    // The JSON parser can reject a numeric token before ReadNumber gets a value.
    // Retain the active field path for those failures and for duplicate keys.
    struct ObjectKeys {
        std::set<std::string> seen;
        std::string current;
    };
    std::vector<ObjectKeys> objects;
    const auto field_path = [&] {
        std::string path;
        for (const auto& object : objects)
            path += "/" + object.current;
        return path.empty() ? std::string("/") : path;
    };
    const auto check_keys = [&](int, Json::parse_event_t event, const Json& value) {
        using Event = Json::parse_event_t;
        if (event == Event::object_start) {
            objects.emplace_back();
        } else if (event == Event::object_end) {
            objects.pop_back();
        } else if (event == Event::key) {
            auto& object = objects.back();
            object.current = value.get_ref<const std::string&>();
            if (!object.seen.insert(object.current).second)
                Reject(field_path(), "duplicate JSON key");
        }
        return true;
    };
    try {
        return FromJson(Json::parse(bytes, check_keys), error);
    } catch (const Json::exception& ex) {
        error = field_path() + ": invalid JSON: " + ex.what();
    } catch (const std::invalid_argument& ex) {
        error = ex.what();
    }
    return std::nullopt;
}

std::optional<LookModel> LookModel::FromJson(const Json& document, std::string& error) {
    error.clear();
    try {
        if (!document.is_object())
            Reject("/", "expected a look model object");
        if (!document.contains("schema") || !Core::JsonEquals(document.at("schema"), kSchema))
            Reject("/schema", "expected luminumbra.look_model.v1");
        const auto version = document.find("look_model_version");
        if (version == document.end() || !version->is_number() ||
            version->get<double>() != look_model_version)
            Reject("/look_model_version", "expected version 1");

        LookModel model;
        if (const auto preset = document.find("preset"); preset != document.end()) {
            const auto def = std::ranges::find_if(
                kPresets, [&](const auto& entry) { return Core::JsonEquals(*preset, entry.name); });
            if (def == kPresets.end())
                Reject("/preset", "unknown look preset");
            model.m_preset = def->preset;
        }

        for (const auto& [key, value] : document.items()) {
            if (key == "schema" || key == "look_model_version" || key == "preset")
                continue;
            const auto path = "/" + key;
            if (key == "overrides") {
                model.m_global = ReadLayer(value, path, model.m_preset);
                continue;
            }
            const bool biome = key == "biome_overrides";
            if (!biome && key != "scene_overrides")
                Reject(path, "unknown field");
            if (!value.is_object())
                Reject(path, "expected an object keyed by ID");
            auto& layers = biome ? model.m_biomes : model.m_scenes;
            for (const auto& [id, layer] : value.items()) {
                const auto layer_path = path + "/" + id;
                if (!ValidId(id, biome))
                    Reject(layer_path, "invalid override ID");
                layers.emplace(id, ReadLayer(layer, layer_path, model.m_preset));
            }
        }
        return model;
    } catch (const std::invalid_argument& ex) {
        error = ex.what();
        return std::nullopt;
    }
}

Json LookModel::ToJson() const {
    Json result = {{"schema", kSchema},
                   {"look_model_version", look_model_version},
                   {"preset", Definition(m_preset).name}};
    if (auto global = Encode(m_global); !global.empty())
        result.emplace("overrides", std::move(global));
    const auto write = [&](const char* key, const Layers& layers) {
        if (layers.empty())
            return;
        Json group = Json::object();
        for (const auto& [id, layer] : layers)
            group.emplace(id, Encode(layer));
        result.emplace(key, std::move(group));
    };
    write("biome_overrides", m_biomes);
    write("scene_overrides", m_scenes);
    return result;
}

LookParameters LookModel::Resolve(std::string_view biome, std::string_view scene) const {
    auto result = Definition(m_preset).parameters;
    const auto apply = [&](const LookOverrides& layer) {
        VisitOverrides(layer,
                       [&](const auto& field, const auto& value) { result.*field.target = value; });
    };
    apply(m_global);
    if (const auto it = m_biomes.find(biome); it != m_biomes.end())
        apply(it->second);
    if (const auto it = m_scenes.find(scene); it != m_scenes.end())
        apply(it->second);
    return result;
}

} // namespace Luminumbra::Rendering
