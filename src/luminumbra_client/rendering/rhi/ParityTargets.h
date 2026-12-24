#pragma once

#include "FrameStages.h"
#include "GraphicsDevice.h"

#include <array>
#include <cstdint>
#include <memory>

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
    // The OpenGL name, or zero.
    [[nodiscard]] u32 framebuffer(TargetHandle target) const;
    // Where the pipeline draws the frame instead of the window. Not past the life of this.
    // Empty extent for a target that is not one of these.
    [[nodiscard]] FrameStages::OffscreenTarget output(TargetHandle target, Extent extent) const;
    [[nodiscard]] bool
    read_rgba(TargetHandle target, Extent extent, std::span<std::uint8_t> pixels) const;
    [[nodiscard]] bool read_ao(TargetHandle target, Extent extent, std::span<float> pixels) const;

private:
    struct Plane {
        TextureHandle texture;
        TargetHandle target;
    };
    RenderResourceRegistry& resources_;
    // Owns nothing. It only tells a redirect whether this capture still runs.
    std::shared_ptr<const RenderResourceRegistry> alive_;
    std::array<Plane, 3> planes_{};
    int draw_ = 0, read_ = 0, active_ = 0, texture_ = 0, unpack_ = 0;
    std::array<int, 4> viewport_{};
};

} // namespace Luminumbra::Rendering::Rhi
