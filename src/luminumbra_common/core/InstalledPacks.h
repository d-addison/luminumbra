#pragma once

// Content packs that tools/assets/acquire.py installed below game-assets/. Clients and
// dedicated servers read the same verified packs.

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace Luminumbra::Content {

struct InstalledPack {
    std::string id; // Key in config/game-asset-packs.json.
    std::filesystem::path directory;
};

// How a caller finds the verified packs below a root. Throws when a pack is damaged.
using InstalledPackSource = std::vector<InstalledPack> (*)(const std::filesystem::path& root);

// Every pinned pack below game-assets/kits/ that is installed, in id order, after checking
// each file against its pin. A pack that is not installed is left out: kits are optional.
// A damaged pack, or one with unlisted files, throws std::runtime_error with the repair step.
std::vector<InstalledPack> InstalledKitPacks(const std::filesystem::path& root);

// Streaming SHA-256 used to verify the acquisition manifest's exact file identities.
std::string AssetFileSha256(const std::filesystem::path& path);

// The checks behind the packs. All throw std::runtime_error.
nlohmann::json ReadPackManifest(const std::filesystem::path& root);
// Joins a manifest path to the root. Refuses links and anything that leaves the root.
std::filesystem::path CheckedPath(const std::filesystem::path& root, const std::string& relative);
// The checked relative paths of the pack.
std::set<std::string> VerifyFiles(const nlohmann::json& pack,
                                  const std::filesystem::path& directory,
                                  std::size_t minimum,
                                  std::size_t maximum = 32);
// The pin names both the version and the install directory. They must agree, so a pack is
// re-pinned by editing config/game-asset-packs.json only.
const nlohmann::json& PinnedPack(const nlohmann::json& manifest,
                                 const char* pack_id,
                                 const char* name,
                                 std::string& install_dir,
                                 bool any_major = false);

} // namespace Luminumbra::Content
