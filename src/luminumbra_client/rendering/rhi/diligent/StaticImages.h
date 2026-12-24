#pragma once

#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Sampler.h"
#include "Texture.h"

namespace Luminumbra::Rendering {
struct StaticSampler;
struct StaticTexture;

namespace Rhi::DiligentBackend {

// Images and samplers as a static scene or a kit describes them.
Diligent::SamplerDesc static_sampler(const StaticSampler& source, float bias);
// With the levels from `first` on. Null if the device refuses.
Diligent::RefCntAutoPtr<Diligent::ITexture>
static_image(Diligent::IRenderDevice& device, const StaticTexture& source, unsigned first);

} // namespace Rhi::DiligentBackend
} // namespace Luminumbra::Rendering
