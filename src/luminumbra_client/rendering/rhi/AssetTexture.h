#pragma once

#include "../RenderResourceRegistry.h"

#include <memory>
#include <span>

namespace Luminumbra::Rendering::Rhi {

// Context-thread owner. The sampled handle is borrowed until destroy() or
// owner destruction, both of which must precede context teardown.
class AssetTexture {
public:
    [[nodiscard]] static std::unique_ptr<AssetTexture>
    upload(int width, int height, int channels, std::span<const unsigned char> pixels);

    TextureHandle texture() const {
        return m_resources.texture("asset");
    }
    const RenderResourceRegistry& resources() const {
        return m_resources;
    }
    void destroy() {
        m_resources.destroy_owned("asset");
    }

private:
    RenderResourceRegistry m_resources;
};

} // namespace Luminumbra::Rendering::Rhi
