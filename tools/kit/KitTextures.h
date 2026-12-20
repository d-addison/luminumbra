#pragma once

#include "rendering/kit/KitTexture.h"

struct cgltf_data;
struct cgltf_image;

namespace Luminumbra::Kit {
// Direct BC payloads are the first-party default. Basis Universal remains
// selectable per kit; embedded KHR_texture_basisu images pass through.
enum class TextureMode {
    Bc,
    Basis
};
std::span<const std::uint8_t> EmbeddedBasis(const cgltf_image* image);
// Fail closed if the output's siblings cannot be inspected.
bool HasKitTextureCompanions(const std::string& output);
bool WriteKitTextures(const cgltf_data& data,
                      const std::string& output,
                      TextureMode mode = TextureMode::Bc);
// --decode-ktx2 KIND INPUT OUTPUT writes mip zero as RGBA8, or RGBA16F for
// hdr. --encode-ktx2 KIND INPUT OUTPUT writes a direct BC payload from a PNG,
// or from a float image such as Radiance HDR for hdr.
bool TextureCommand(int argc, char* argv[]);
} // namespace Luminumbra::Kit
