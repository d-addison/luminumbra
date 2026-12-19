#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <luminumbra/rendering/StaticScene.h>
#include <span>

namespace Luminumbra::Kit {
inline constexpr char kPayloadKey[] = "luminumbra.payloadSha256";

enum class MapKind {
    Color,
    Normal,
    Orm,
    Emissive
};
struct TextureSupport {
    bool bc1 = false, bc5 = false, bc7 = false;
};

constexpr bool Srgb(MapKind kind) {
    return kind == MapKind::Color || kind == MapKind::Emissive;
}

// Throws on an unsupported profile or a damaged level. With no capabilities
// the result is RGBA8, also used for the offline material measurements.
Rendering::StaticTexture
Transcode(std::span<const std::uint8_t> bytes, MapKind kind, TextureSupport support = {});

// Load the processor sidecars for one authored material. The identity must
// include the immutable part generation, just like the static mesh identity.
void LoadTextures(Rendering::StaticMaterial& material,
                  const std::filesystem::path& mesh,
                  std::size_t materialIndex,
                  TextureSupport support);
} // namespace Luminumbra::Kit
