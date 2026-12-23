#pragma once

#include "GraphicsDevice.h"

#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <span>

namespace Luminumbra::Rendering {
struct GBuffer;
struct RenderContext;

namespace Rhi {

constexpr bool coverage_extent_supported(Extent extent, u32 layers = 1) {
    constexpr u32 max_pixels = 16u * 1024u * 1024u;
    return extent.width && extent.height && extent.width <= max_pixels / extent.height && layers &&
           layers <= 64;
}

// The peak probe must leave pending errors for frame diagnostics. Invalid
// storage or a failed transfer leaves the caller's NaN sentinel intact.
void read_coverage_peak(const GBuffer& gbuffer, Extent extent, float& depth);
[[nodiscard]] bool coverage_target_valid(const GBuffer& gbuffer, Extent extent);

// The texture identity is for the receipt only. Samples are borrowed for one
// synchronous callback. An empty plane identifies an unavailable source.
struct CoveragePlane {
    const char* name;
    u32 texture = 0;
    Extent extent{};
    u32 layers = 0;
    u32 layer = 0;
    int channels = 0;
    std::span<const float> values{};
};
using CoverageSink = std::function<bool(const CoveragePlane&)>;

[[nodiscard]] bool capture_coverage_sources(const RenderContext& context,
                                            TextureHandle integrated,
                                            ProgramHandle aerial,
                                            const CoverageSink& write);
[[nodiscard]] nlohmann::json capture_coverage_uniforms(ProgramHandle program);

} // namespace Rhi
} // namespace Luminumbra::Rendering
