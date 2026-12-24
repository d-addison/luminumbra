#pragma once

#include "RenderResourceHandles.h"

namespace Luminumbra::Rendering {

class RenderResourceRegistry;

struct FrameBufferObject {
    Rhi::LitScene scene{};
    RenderResourceRegistry* owner = nullptr;
};

} // namespace Luminumbra::Rendering
