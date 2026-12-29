#pragma once

#include "RenderResourceHandles.h"
#include "luminumbra/core/Types.h"

#include <glm/glm.hpp>
#include <vector>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;

namespace Rhi {
struct ShadowTargets {
    TextureHandle depth, tint;
    TargetHandle depth_target, tint_target;
};
} // namespace Rhi

struct ShadowMap {
    Rhi::ShadowTargets targets;
    const RenderResourceRegistry* owner = nullptr;
    u32 resolution = 2048;
    static constexpr int CASCADE_COUNT = 4;
    std::vector<glm::mat4> light_space_matrices;
    std::vector<float> cascade_splits;
};

} // namespace Luminumbra::Rendering
