#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <cstdint>

namespace Luminumbra::Rendering::Rhi {

// One capture on the context thread. Keep the targets in the dispatch registry
// so retiring them also invalidates any borrowed presentation handles.
class ParityTargets {
public:
    explicit ParityTargets(RenderResourceRegistry& resources);
    ParityTargets(const ParityTargets&) = delete;
    ParityTargets& operator=(const ParityTargets&) = delete;
    ~ParityTargets();

    // Check before allocation or resize can consume a prepared frame's errors.
    [[nodiscard]] static bool clean();
    [[nodiscard]] TargetHandle create_rgba(Extent extent);
    // Transitional binding for RenderPipeline::set_offscreen_target.
    [[nodiscard]] u32 framebuffer(TargetHandle target) const;
    [[nodiscard]] bool
    read_rgba(TargetHandle target, Extent extent, std::span<std::uint8_t> pixels) const;
    [[nodiscard]] bool read_ao(TargetHandle target, Extent extent, std::span<float> pixels) const;

private:
    struct Plane {
        TextureHandle texture;
        TargetHandle target;
    };
    RenderResourceRegistry& resources_;
    std::array<Plane, 3> planes_{};
    int draw_ = 0, read_ = 0, active_ = 0, texture_ = 0, unpack_ = 0;
    std::array<int, 4> viewport_{};
};

} // namespace Luminumbra::Rendering::Rhi
