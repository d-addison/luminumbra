#pragma once

#include "rendering/Canopy.h"

#include <fstream>
#include <stdexcept>

namespace CanopyTest {
namespace fs = std::filesystem;
using Luminumbra::Rendering::Canopy;
using namespace Luminumbra::Client::App;
inline const fs::path root = LUMINUMBRA_SOURCE_ROOT;
inline const fs::path directory = fs::path(KIT_FIXTURE_DIR) / "canopy";
inline constexpr auto pin = "a448afd8f6b196eb9d0c8b3ff7977bd23d60682258774188aab662d791e7e01d";

inline std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error(path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

inline Canopy Load(std::string_view document = Read(root /
                                                    "test/fixtures/world_content/canopy.json"),
                   std::string_view expected = pin) {
    const auto bytes = [](const std::string& s) {
        return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             s.size());
    };
    const auto nearGlb = Read(fs::path(KIT_FIXTURE_DIR) / "near.glb");
    const auto farGlb = Read(fs::path(KIT_FIXTURE_DIR) / "far.glb");
    const auto kit =
        LoadWorldContentKit(Read(root / "data/common/atlas_biomes.json"),
                            Read(root / "data/common/atlas_content.json"),
                            Read(root / "parts-library/manifests/atlas-fixture-v1.json"),
                            {{"near.glb", bytes(nearGlb)}, {"far.glb", bytes(farGlb)}},
                            "c7f79e0a84ea88d24f9db2980492fa20715744bec93fcfda2514d55e2be03b34");
    const auto sounds =
        LoadPartSounds(kit,
                       Read(root / "parts-library/manifests/atlas-fixture-v1.sound.json"),
                       Read(root / "data/audio/sfx_main.bank.json"));
    return Canopy::Compile(document, expected, kit, sounds, directory);
}
} // namespace CanopyTest
