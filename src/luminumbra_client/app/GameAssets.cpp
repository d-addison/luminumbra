#include "GameAssets.h"

#include <nlohmann/json.hpp>

#include <stdexcept>

namespace Luminumbra::Client::App {
namespace {

using Content::CheckedPath;
using Content::PinnedPack;
using Content::ReadPackManifest;
using Content::VerifyFiles;

// `missing` receives the reason when no pack is installed and the bundled palette stands in.
std::filesystem::path CheckedFoliageDirectory(const std::filesystem::path& root,
                                              std::string* missing = nullptr) {
    const auto bundled = [&](const std::string& reason) {
        if (missing)
            *missing = reason;
        return root / "data/common/foliage";
    };
    // No installed foliage pack at all: use the bundled palette without needing a manifest.
    if (!std::filesystem::exists(CheckedPath(root, "game-assets/foliage")))
        return bundled("game-assets/foliage does not exist");

    const auto manifest = ReadPackManifest(root);
    if (!manifest.at("packs").contains("foliage-profiles"))
        throw std::runtime_error("Installed foliage pack is not pinned");
    std::string location;
    const auto& pack = PinnedPack(manifest, "foliage-profiles", "foliage", location);
    const auto directory = CheckedPath(root, location);
    if (!std::filesystem::exists(directory))
        return bundled(location + " does not exist");
    auto verified = VerifyFiles(pack, directory, 2);
    if (!verified.erase("data/common/foliage/scatter_set.json"))
        throw std::runtime_error("Missing foliage palette");
    // The registry enumerates this directory. Unlisted species would bypass the pins.
    const auto base = directory / "data/common/foliage";
    for (const auto& entry : std::filesystem::directory_iterator(base / "species")) {
        const auto name = entry.path().lexically_relative(directory).generic_string();
        if (entry.path().extension() != ".json" || !verified.erase(name))
            throw std::runtime_error("Unexpected foliage entry: " + name);
    }
    if (!verified.empty())
        throw std::runtime_error("Incomplete foliage species directory");
    return base;
}

} // namespace

std::filesystem::path FoliageDirectory(const std::filesystem::path& root) {
    try {
        return CheckedFoliageDirectory(root);
    } catch (const std::exception&) {
        // World entry reports the refusal. Never use a partial pack for the menu preview.
        return root / "data/common/foliage";
    }
}

std::string FoliageFallbackWarning(const std::filesystem::path& root) {
    std::string reason;
    try {
        CheckedFoliageDirectory(root, &reason);
    } catch (const std::exception& error) {
        reason = error.what();
    }
    if (reason.empty())
        return {};
    return "The game's plant profiles are not in use: " + reason +
           ". Only the bundled annual and perennial can be planted, and saved plants of other "
           "species keep growing but lose their name and appearance. Run python3 "
           "tools/assets/acquire.py --repair and restart.";
}

std::string VerifyGameAssets(const std::filesystem::path& root) {
    try {
        CheckedFoliageDirectory(root);
    } catch (const std::exception& error) {
        return std::string("Invalid foliage pack. ") + error.what() +
               ". Run python3 tools/assets/acquire.py --pack foliage-profiles --repair and "
               "restart.";
    }
    return {};
}

} // namespace Luminumbra::Client::App
