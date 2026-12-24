#pragma once

#include "InstalledPack.h"

#include <filesystem>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

// Application content policy. Engine and headless startup do not require any pack.
// Returns an actionable setup error for a damaged or unpinned pack. An absent plant profile
// pack is not an error: the bundled palette stands in and FoliageFallbackWarning says so.
std::string VerifyGameAssets(const std::filesystem::path& root);

// Previews may run even when world entry is refused. Only select a verified pack.
std::filesystem::path FoliageDirectory(const std::filesystem::path& root);

// Why FoliageDirectory returns the bundled palette, with repair guidance to log at startup.
// Empty when the pinned plant profiles are in use.
std::string FoliageFallbackWarning(const std::filesystem::path& root);

// Every pinned pack below game-assets/kits/ that is installed, in id order, after checking
// each file against its pin. A pack that is not installed is left out: kits are optional.
// A damaged pack, or one with unlisted files, throws std::runtime_error with the repair step.
std::vector<InstalledPack> InstalledKitPacks(const std::filesystem::path& root);

// Streaming SHA-256 used to verify the acquisition manifest's exact file identities.
std::string AssetFileSha256(const std::filesystem::path& path);

} // namespace Luminumbra::Client::App
