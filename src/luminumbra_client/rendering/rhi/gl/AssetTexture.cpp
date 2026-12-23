#include "../AssetTexture.h"
#include "KitTexture.h"
#include "Resources.h"

#include <algorithm>
#include <bit>
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi {

bool Gl::Resources::generate_mips(RenderResourceRegistry& registry,
                                  std::string_view key,
                                  TextureHandle handle) {
    const auto entry = registry.m_owned_textures.find(key);
    const auto name = sampled_name(registry, handle, ViewDimension::Image2D);
    if (!name || entry == registry.m_owned_textures.end() || entry->second.handle != handle)
        return false;
    glGenerateTextureMipmap(name);
    if (glGetError() != GL_NO_ERROR)
        return false;
    const auto& desc = entry->second.desc;
    const auto levels = static_cast<u32>(std::bit_width(std::max(desc.width, desc.height)));
    entry->second.allocation_bytes = RenderResourceRegistry::texture_allocation_bytes(desc, levels);
    return true;
}

std::unique_ptr<AssetTexture>
AssetTexture::upload(int width, int height, int channels, std::span<const unsigned char> pixels) {
    if (width <= 0 || height <= 0)
        return {};
    TextureDesc desc;
    desc.width = static_cast<u32>(width);
    desc.height = static_cast<u32>(height);
    switch (channels) {
        case 1:
            desc.format = StorageFormat::R8Unorm;
            break;
        case 2:
            desc.format = StorageFormat::RG8Unorm;
            break;
        case 3:
            desc.format = StorageFormat::RGB8Unorm;
            break;
        case 4:
            desc.format = StorageFormat::RGBA8Unorm;
            break;
        default:
            return {};
    }
    if (pixels.size() != RenderResourceRegistry::texture_allocation_bytes(desc))
        return {};
    desc.min_filter = SamplerFilter::LinearMipmapLinear;
    desc.mag_filter = SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = SamplerWrap::Repeat;
    desc.expected_layout = "sampled";
    desc.debug_label = "asset.texture";

    const Gl::TextureUnpack unpack;
    auto asset = std::make_unique<AssetTexture>();
    auto& resources = asset->m_resources;
    const auto handle = resources.create_texture("asset", desc);
    const auto name = Gl::Resources::sampled_name(resources, handle, ViewDimension::Image2D);
    if (!name)
        return {};
    // Preserve the loader's successful binding on the active texture unit.
    glBindTexture(GL_TEXTURE_2D, name);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    width,
                    height,
                    Gl::native_format(desc.format).pixels,
                    GL_UNSIGNED_BYTE,
                    pixels.data());
    if (glGetError() != GL_NO_ERROR || !Gl::Resources::generate_mips(resources, "asset", handle))
        return {};
    return asset;
}

} // namespace Luminumbra::Rendering::Rhi
