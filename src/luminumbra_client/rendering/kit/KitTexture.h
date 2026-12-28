#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Kit {
inline constexpr char kPayloadKey[] = "luminumbra.payloadSha256";

// Mask is a single-channel occlusion map and Hdr is linear half-float RGB
// data. Neither has a Basis profile, and no glTF material slot carries HDR.
enum class MapKind {
    Color,
    Normal,
    Orm,
    Emissive,
    Mask,
    Hdr
};
struct TextureSupport {
    bool bc1 = false, bc5 = false, bc7 = false, bc4 = false, bc6h = false;
};

constexpr bool Srgb(MapKind kind) {
    return kind == MapKind::Color || kind == MapKind::Emissive;
}

// Lowercase names used by the processor index and its command line.
std::string_view Name(MapKind kind);
MapKind KindNamed(std::string_view name);

// Direct payloads carry one BC Vulkan format per map kind, BC7 for colour and
// ORM, BC5 for normals, BC4 for masks and BC6H for HDR, in Zstd levels.
std::uint32_t DirectFormat(MapKind kind);
// The exact data format descriptor the reader admits for a direct payload.
std::vector<std::uint8_t> DirectDescriptor(MapKind kind);

// Throws on an unsupported profile or a damaged level. With no capabilities
// the result is RGBA8 (RGBA16F for HDR), also used for offline measurements.
// A zero Vulkan format selects the Basis path; any other must be the direct
// BC format of the map kind.
Rendering::StaticTexture
Transcode(std::span<const std::uint8_t> bytes, MapKind kind, TextureSupport support = {});

// The first texel of the last level as RGBA8, which in a complete chain is the mean. Only for
// BC7 and RGBA8.
std::array<std::uint8_t, 4> LastTexel(const Rendering::StaticTexture& texture);

// Pad a square of tightly packed linear RGBA8 views to the tier extent
// and generate a complete deterministic BC7 chain.
// For octahedral normals supply the padded silhouette from the colour bake.
Rendering::StaticTexture EncodeAtlas(std::span<const std::uint8_t> rgba,
                                     unsigned width,
                                     unsigned side,
                                     std::vector<std::uint8_t> coverage = {});

// Load the processor sidecars for one authored material. The identity must
// include the immutable part generation, just like the static mesh identity.
using TextureOpener = std::unique_ptr<std::istream> (*)(const std::filesystem::path&);
void LoadTextures(Rendering::StaticMaterial& material,
                  const std::filesystem::path& mesh,
                  std::size_t materialIndex,
                  TextureSupport support,
                  TextureOpener open = nullptr,
                  bool color_only = false);
} // namespace Luminumbra::Kit
