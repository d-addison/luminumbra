#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

struct InstalledPack {
    std::string id; // Key in config/game-asset-packs.json.
    std::filesystem::path directory;
};

// How a caller finds the verified packs below a root. Throws when a pack is damaged.
using InstalledPackSource = std::vector<InstalledPack> (*)(const std::filesystem::path& root);

} // namespace Luminumbra::Client::App
