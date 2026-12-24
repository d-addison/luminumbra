#include "StaticImages.h"
#include "../StaticStore.h"

#include "GraphicsAccessories.hpp"

#include <span>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;
namespace Scenes = StaticScenes;
namespace {
TEXTURE_ADDRESS_MODE address(std::uint32_t wrap) {
    return wrap == Scenes::wrap_repeat   ? TEXTURE_ADDRESS_WRAP
           : wrap == Scenes::wrap_mirror ? TEXTURE_ADDRESS_MIRROR
                                         : TEXTURE_ADDRESS_CLAMP;
}

} // namespace

SamplerDesc static_sampler(const StaticSampler& source, float bias) {
    const auto linear_if = [](bool linear) {
        return linear ? FILTER_TYPE_LINEAR : FILTER_TYPE_POINT;
    };
    const auto smaller = source.min_filter;
    SamplerDesc desc;
    desc.Name = "Static scene";
    desc.MagFilter = linear_if(source.mag_filter == Scenes::filter_linear);
    desc.MinFilter = linear_if(smaller == Scenes::filter_linear ||
                               smaller == Scenes::filter_linear_mip_nearest ||
                               smaller == Scenes::filter_linear_mip_linear);
    desc.MipFilter = linear_if(smaller == Scenes::filter_nearest_mip_linear ||
                               smaller == Scenes::filter_linear_mip_linear);
    // The two plain filters read the first level only. A quarter of a level still lets
    // the driver tell a smaller image from a larger one, as the Vulkan specification
    // advises for this case.
    if (smaller == Scenes::filter_nearest || smaller == Scenes::filter_linear)
        desc.MaxLOD = .25f;
    desc.MipLODBias = bias;
    desc.AddressU = address(source.wrap_s);
    desc.AddressV = address(source.wrap_t);
    return desc;
}

namespace {
TEXTURE_FORMAT image_format(const StaticTexture& texture) {
    const bool srgb = texture.encoding == StaticEncoding::Srgb;
    switch (texture.storage) {
        case StaticStorage::Rgba8:
            return srgb ? TEX_FORMAT_RGBA8_UNORM_SRGB : TEX_FORMAT_RGBA8_UNORM;
        case StaticStorage::Bc1:
            return TEX_FORMAT_BC1_UNORM_SRGB;
        case StaticStorage::Bc4:
            return TEX_FORMAT_BC4_UNORM;
        case StaticStorage::Bc5:
            return TEX_FORMAT_BC5_UNORM;
        case StaticStorage::Bc6h:
            return TEX_FORMAT_BC6H_UF16;
        case StaticStorage::Bc7:
            return srgb ? TEX_FORMAT_BC7_UNORM_SRGB : TEX_FORMAT_BC7_UNORM;
        case StaticStorage::Rgba16f:
            return TEX_FORMAT_RGBA16_FLOAT;
    }
    return TEX_FORMAT_UNKNOWN;
}

} // namespace

RefCntAutoPtr<ITexture>
static_image(IRenderDevice& device, const StaticTexture& source, unsigned first) {
    const auto& top = source.mips[first];
    Diligent::TextureDesc desc;
    desc.Name = "Static scene image";
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = top.width;
    desc.Height = top.height;
    desc.MipLevels = static_cast<Uint32>(source.mips.size() - first);
    desc.Format = image_format(source);
    desc.Usage = USAGE_IMMUTABLE;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    const auto& format = GetTextureFormatAttribs(desc.Format);
    std::vector<TextureSubResData> levels;
    for (const auto& mip : std::span(source.mips).subspan(first)) {
        const auto rows = (mip.height + format.BlockHeight - 1) / format.BlockHeight;
        levels.emplace_back(mip.rgba8.data(), mip.rgba8.size() / rows);
    }
    const TextureData data{levels.data(), desc.MipLevels};
    RefCntAutoPtr<ITexture> image;
    device.CreateTexture(desc, &data, &image);
    return image;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
