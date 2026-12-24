#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

// Used only when no readable pin names the tree pack. The pin's version is authoritative.
inline constexpr char kDefaultTreePackId[] = "tree-small-02/1.0.0";

// Application content policy. Engine and headless startup do not require this pack.
// Returns an actionable setup error, or an empty string after verifying every file.
std::string VerifyGameAssets(const std::filesystem::path& root);

// Previews may run even when world entry is refused. Only select a verified pack.
std::filesystem::path FoliageDirectory(const std::filesystem::path& root);

// "<name>/<version>" from the tree pack pin, so a re-pinned 1.x pack needs no code change.
// Falls back to kDefaultTreePackId when the pin is absent or unsupported.
std::string TreePackId(const std::filesystem::path& root);

struct InstalledPack {
    std::string id; // Key in config/game-asset-packs.json.
    std::filesystem::path directory;
};

// Every pinned pack below game-assets/kits/ that is installed, in id order, after checking
// each file against its pin. A pack that is not installed is left out: kits are optional.
// A damaged pack, or one with unlisted files, throws std::runtime_error with the repair step.
std::vector<InstalledPack> InstalledKitPacks(const std::filesystem::path& root);

// Streaming SHA-256 used to verify the acquisition manifest's exact file identities.
std::string AssetFileSha256(const std::filesystem::path& path);

} // namespace Luminumbra::Client::App
