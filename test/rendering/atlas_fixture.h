#pragma once
#include "app/WorldContentKit.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace AtlasTest {
inline const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;

inline std::string ReadAtlasFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot open " + path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

inline Luminumbra::Client::App::WorldContentKit Kit() {
    using namespace Luminumbra::Client::App;
    const auto atlasFile = root / "data/common/atlas_biomes.json";
    const auto pins = nlohmann::json::parse(ReadAtlasFile(root / "parts-library/pins.json"));
    const auto nearBytes = ReadAtlasFile(std::filesystem::path(KIT_FIXTURE_DIR) / "near.glb");
    const auto farBytes = ReadAtlasFile(std::filesystem::path(KIT_FIXTURE_DIR) / "far.glb");
    const auto bytes = [](const std::string& data) {
        return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()),
                                             data.size());
    };
    return LoadWorldContentKit(
        ReadAtlasFile(atlasFile),
        ReadAtlasFile(root / "data/common/atlas_content.json"),
        ReadAtlasFile(root / "parts-library/manifests/atlas-fixture-v1.json"),
        {{"near.glb", bytes(nearBytes)}, {"far.glb", bytes(farBytes)}},
        pins.at("atlas-fixture-v1").at("world_content_sha256").get<std::string>());
}

inline Luminumbra::Client::App::PartSounds
Sounds(const Luminumbra::Client::App::WorldContentKit& kit) {
    return LoadPartSounds(
        kit,
        ReadAtlasFile(root / "parts-library/manifests/atlas-fixture-v1.sound.json"),
        ReadAtlasFile(root / "data/audio/sfx_main.bank.json"));
}

} // namespace AtlasTest
