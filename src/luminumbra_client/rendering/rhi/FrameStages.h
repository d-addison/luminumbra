#pragma once

#include "GraphicsDevice.h"

#include <cstddef>
#include <memory>

namespace Luminumbra::Rendering {
struct GBuffer;
struct RenderContext;

namespace Rhi::FrameStages {

void startup();
void begin_frame();
void finish_shadow(Extent scene);
[[nodiscard]] bool begin_plants(const RenderResourceRegistry&, const GBuffer&, Extent scene);
void finish_gbuffer();
[[nodiscard]] bool begin_decals(const RenderResourceRegistry&, const GBuffer&, Extent scene);
void decal_blend(bool traces);
void finish_decals();
void begin_lighting();
[[nodiscard]] bool begin_water(const RenderResourceRegistry&, TargetHandle lighting);
// Fills the occlusion image with white, which darkens nothing.
void clear_occlusion(const RenderResourceRegistry&, TargetHandle occlusion);
void finish_geometry();
void release_target();

struct CloudTarget {
    TargetHandle target;
    TextureHandle color;
    Extent extent{};
    int scale = 0;
};
CloudTarget create_cloud(RenderResourceRegistry&, Extent extent, int scale);
void destroy_cloud(RenderResourceRegistry&, CloudTarget&);

// External hosts own their framebuffer until clear. World previews can resize or
// disappear independently, so resolve their captured generation on every use.
struct OffscreenTarget {
    Extent extent{};
    u32 external = 0;
    TargetHandle preview{};
    std::weak_ptr<const RenderResourceRegistry> owner{};

    u32 framebuffer() const;
};
[[nodiscard]] bool prepare_output(RenderContext&, const OffscreenTarget* redirect);
[[nodiscard]] bool begin_debug_view(const RenderContext&);
void clear_output(RenderResourceRegistry&);

inline constexpr std::size_t kErrorLimit = 256;
std::size_t drain_errors();

} // namespace Rhi::FrameStages
} // namespace Luminumbra::Rendering
