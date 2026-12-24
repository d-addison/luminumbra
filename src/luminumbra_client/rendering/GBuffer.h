#pragma once

#include "RenderResourceHandles.h"
#include <array>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;

// Attachment order matches the registry's G-buffer layout. Retain the exact
// group selected at creation or resize, including the optional authored plane.
struct GBuffer {
    Rhi::TargetHandle target{};
    std::array<Rhi::TextureHandle, 7> images{};
    RenderResourceRegistry* owner = nullptr;

    Rhi::TextureHandle position() const {
        return images[0];
    }
    Rhi::TextureHandle normal() const {
        return images[1];
    }
    Rhi::TextureHandle albedo() const {
        return images[2];
    }
    Rhi::TextureHandle material() const {
        return images[3];
    }
    // RG16F at render resolution. Previous minus current in right/down pixels,
    // evaluated without projection jitter for TAAU.
    Rhi::TextureHandle motion() const {
        return images[4];
    }
    Rhi::TextureHandle depth() const {
        return images[5];
    }
    Rhi::TextureHandle authored() const {
        return images[6];
    }
};

} // namespace Luminumbra::Rendering
