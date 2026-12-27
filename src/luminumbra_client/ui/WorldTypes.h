#pragma once

// The world types a player may choose: exactly the shipped preset files. A type without a
// file is never offered, and a new preset file appears without a change to the screen.
// A preset marked "experimental": true is still offered, but after all the others.

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client::UI {

struct WorldType {
    std::string id; // file name without extension; saved with the world
    std::string label;
    bool experimental = false; // marked in its file: offered at the end, with a visible label
};

[[nodiscard]] inline std::vector<WorldType>
FindWorldTypes(const std::filesystem::path& preset_folder) {
    constexpr auto known = std::to_array<std::pair<const char*, const char*>>({
        {"default", "Hills"},
        {"archipelago", "Lake"},
        {"mountains", "Mountains"},
        {"temperate_forest", "Forest"},
        {"flat_lands", "Plains"},
        {"amplified", "Towering peaks"},
        {"caverns", "Caverns"},
        {"cave_dense", "Dense caverns"},
        {"mountains_band_limited", "Smooth mountains"},
    });
    std::vector<WorldType> found;
    std::error_code error;
    for (std::filesystem::directory_iterator it(preset_folder, error), end; !error && it != end;
         it.increment(error)) {
        const auto id = it->path().stem().string();
        // user_* are the player's own presets, which the screen lists separately.
        if (it->path().extension() != ".json" || id.starts_with("user_"))
            continue;
        std::ifstream file(it->path());
        const auto preset = nlohmann::json::parse(file, nullptr, false);
        if (!preset.is_object() || !preset.contains("generation_params"))
            continue;
        const auto name = std::find_if(
            known.begin(), known.end(), [&](const auto& entry) { return id == entry.first; });
        found.push_back({id,
                         name != known.end() ? std::string(name->second)
                         : preset.contains("name") && preset["name"].is_string()
                             ? preset["name"].get<std::string>()
                             : id,
                         preset.contains("experimental") && preset["experimental"].is_boolean() &&
                             preset["experimental"].get<bool>()});
    }
    const auto rank = [&](const WorldType& type) {
        return std::find_if(known.begin(),
                            known.end(),
                            [&](const auto& entry) { return type.id == entry.first; }) -
               known.begin();
    };
    std::sort(found.begin(), found.end(), [&](const WorldType& a, const WorldType& b) {
        // Experimental presets stay offered, but after every other one.
        return std::tuple(a.experimental, rank(a), a.id) <
               std::tuple(b.experimental, rank(b), b.id);
    });
    return found;
}

} // namespace Luminumbra::Client::UI
