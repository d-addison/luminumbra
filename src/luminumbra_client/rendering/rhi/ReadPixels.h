#pragma once

#include "GraphicsDevice.h"

#include <vector>

namespace Luminumbra::Rendering {
struct GBuffer;
}

namespace Luminumbra::Rendering::Rhi {

struct PixelRegion {
    u32 x, y;
    Extent extent;
    // Destination stride in pixels. Zero packs rows tightly, bottom first.
    u32 row_length = 0;
};

enum class PixelFormat {
    RGB8,
    RGBA8,
    R32F,
    RGB32F,
    RGBA32F,
    Depth32F,
    RGBA32UI
};

struct WindowBackBuffer {
    Extent extent;
};
struct ColorAttachment {
    const RenderResourceRegistry& resources;
    TargetHandle target;
    u32 index = 0;
};
struct TextureSlice {
    const RenderResourceRegistry& resources;
    TextureHandle texture;
    u32 mip = 0;
    u32 layer = 0;
};
using PixelSource = std::variant<WindowBackBuffer, ColorAttachment, TextureSlice>;

// Synchronous diagnostic reads only. Depth and unsigned integer reads select
// a texture slice. A missing/retired resource can never select a window.
[[nodiscard]] bool read_pixels(PixelSource source,
                               PixelRegion region,
                               PixelFormat format,
                               std::span<std::byte> destination);
[[nodiscard]] inline bool read_pixels(PixelSource source,
                                      PixelRegion region,
                                      PixelFormat format,
                                      std::span<unsigned char> destination) {
    return read_pixels(source, region, format, std::as_writable_bytes(destination));
}

// Completed-frame captures are tightly packed, bottom first. Only consume the
// destination after a successful read. Depth must match the attached generation.
[[nodiscard]] bool
read_backbuffer_rgb8(int width, int height, std::vector<unsigned char>& destination);
[[nodiscard]] bool read_texture_rgba8(TextureSlice source, std::vector<unsigned char>& destination);
[[nodiscard]] bool
read_capture_depth(const GBuffer& gbuffer, Extent extent, std::span<float> destination);

// Keep the clear and single error poll separate so timing-only sweeps never
// perform a readback or introduce another synchronization point.
void clear_capture_frame();
[[nodiscard]] bool capture_error();

} // namespace Luminumbra::Rendering::Rhi
