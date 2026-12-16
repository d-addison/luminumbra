#pragma once

#include "../RenderResourceRegistry.h"

namespace Luminumbra::Rendering {
class RenderPipeline;

namespace Rhi {

enum class PreviewUse {
    TerrainSlice,
    World,
    MenuBackdrop
};

// Context-thread storage. Reacquire texture() after ensure() changes size.
// Never retain a borrowed ImGui reference across resize or reset.
class PreviewImage {
public:
    explicit PreviewImage(PreviewUse use)
        : m_use(use) {}
    bool ensure(int width, int height);
    void reset();
    int width() const {
        return m_width;
    }
    int height() const {
        return m_height;
    }
    TextureHandle texture() const {
        return m_resources.texture("color");
    }
    const RenderResourceRegistry& resources() const {
        return m_resources;
    }

    bool upload_rgb(std::span<const unsigned char> pixels);
    bool redirect(RenderPipeline& pipeline) const;
    void copy_backdrop(bool capture) const;

private:
    PreviewUse m_use;
    int m_width = 0, m_height = 0;
    RenderResourceRegistry m_resources;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
