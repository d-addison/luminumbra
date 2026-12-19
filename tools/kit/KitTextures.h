#pragma once

#include "rendering/kit/KitTexture.h"

struct cgltf_data;
struct cgltf_image;

namespace Luminumbra::Kit {
std::span<const std::uint8_t> EmbeddedBasis(const cgltf_image* image);
bool WriteKitTextures(const cgltf_data& data, const std::string& output);
bool TextureCommand(int argc, char* argv[]);
} // namespace Luminumbra::Kit
