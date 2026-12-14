#pragma once
#include "ui/core/Parameter.h"
#include <nlohmann/json.hpp>

namespace Luminumbra::Client::Debug {
// Adapter for the loader's resolved generation_params. Keep JSON pointer paths
// (including indices in splines) so a future preset registry can refine this
// metadata without changing either the renderer or the loader.
inline std::vector<UI::Parameter> PresetParameters(const nlohmann::json& values) {
    std::vector<UI::Parameter> result;
    const auto flat = values.flatten();
    for (const auto& [key, value] : flat.items()) {
        if (value.is_null())
            continue;
        const auto label = key.substr(1);
        if (value.is_boolean())
            result.emplace_back(key, label, value.get<bool>());
        else if (value.is_string())
            result.emplace_back(key, label, value.get<std::string>());
        else if (value.is_number_integer()) {
            int low = -1000000, high = 1000000;
            if (key.ends_with("/octaves")) {
                low = 1;
                high = 10;
            }
            if (key.ends_with("/iterations")) {
                low = 0;
                high = 128;
            }
            if (key.ends_with("/surface_sampling_revision")) {
                low = 1;
                high = 2;
            }
            const int base = value.get<int>();
            result.emplace_back(key, label, base, std::min(low, base), std::max(high, base), 1);
        } else {
            const double base = value.get<double>();
            const bool frequency = key.ends_with("frequency");
            result.emplace_back(key,
                                label,
                                base,
                                std::min(frequency ? 0.0 : -1000000.0, base),
                                std::max(frequency ? 1.0 : 1000000.0, base),
                                frequency ? 0.0001 : 0.01);
        }
    }
    return result;
}
inline void
WritePresetParameter(nlohmann::json& values, const std::string& path, const UI::Value& next) {
    std::visit([&](const auto& v) { values.at(nlohmann::json::json_pointer(path)) = v; }, next);
}
} // namespace Luminumbra::Client::Debug
