#pragma once

#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Sampler.h"
#include "Texture.h"

#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Shared by the standalone kit probe and the runtime immutable texture upload.
inline Diligent::TEXTURE_FORMAT image_format(const StaticTexture& texture) {
    using namespace Diligent;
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

// Images and samplers as a static scene or a kit describes them.
Diligent::SamplerDesc static_sampler(const StaticSampler& source, float bias);
// With the levels from `first` on. Null if the device refuses.
Diligent::RefCntAutoPtr<Diligent::ITexture>
static_image(Diligent::IRenderDevice& device, const StaticTexture& source, unsigned first);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
