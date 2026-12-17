#pragma once

#include "GraphicsDevice.h"

namespace Luminumbra::Rendering::Rhi {

struct PixelRegion {
    u32 x, y;
    Extent extent;
};

enum class PixelFormat {
    RGB8,
    RGBA8
};

struct WindowBackBuffer {
    Extent extent;
};
struct ColorAttachment {
    const RenderResourceRegistry& resources;
    TargetHandle target;
    u32 index = 0;
};
using PixelSource = std::variant<WindowBackBuffer, ColorAttachment>;

// Synchronous diagnostic reads only. Rows are tightly packed, bottom first.
// A missing/retired attachment can never select a window.
[[nodiscard]] bool read_pixels(PixelSource source,
                               PixelRegion region,
                               PixelFormat format,
                               std::span<unsigned char> destination);

} // namespace Luminumbra::Rendering::Rhi
