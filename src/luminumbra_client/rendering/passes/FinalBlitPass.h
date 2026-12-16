#pragma once
#include "../RenderContext.h"
#include "../rhi/GraphicsDevice.h"
#include "core/Profiler.h"

namespace Luminumbra::Rendering {
class FinalBlitPass {
public:
    void execute(const RenderContext& ctx, Rhi::TargetHandle destination = {}) const {
        LUMIN_PROFILE_ZONE_N("GL FinalBlitPass.execute");
        if (!ctx.registry)
            return;
        (void)Rhi::current_device().graphics().present({*ctx.registry,
                                                        ctx.fullscreen_inputs().scene.target,
                                                        destination,
                                                        {ctx.internal_w(), ctx.internal_h()},
                                                        {ctx.dest_width(), ctx.dest_height()},
                                                        !ctx.offscreen_active});
    }
};
} // namespace Luminumbra::Rendering
