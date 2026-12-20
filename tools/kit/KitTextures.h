#pragma once

#include "rendering/kit/KitTexture.h"

struct cgltf_data;
struct cgltf_texture;

namespace Luminumbra::Kit {
// Direct BC payloads are the first-party default. Basis Universal remains
// selectable for PNG inputs. Embedded KTX2 images pass through in either mode.
enum class TextureMode {
    Bc,
    Basis
};
inline constexpr char kTextureBc[] = "EXT_luminumbra_texture_bc";
// The selected KTX2 source for finish sampling, or an empty span for PNG.
std::span<const std::uint8_t> EmbeddedKtx(const cgltf_data& data, const cgltf_texture& texture);
void ValidateDirectTextures(const cgltf_data& data);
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
