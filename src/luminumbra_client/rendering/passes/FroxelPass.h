#pragma once

#include "../RenderContext.h"
#include "../rhi/Compute.h"
#include "../rhi/Program.h"

#include <array>
#include <filesystem>

namespace Luminumbra::Rendering {

// Froxel volumetric pass extracted from RenderPipeline. Injection and
// integration stay together because they share the compute programs and 3D
// scatter/integrated volumes.
//
// Converted to the RenderContext seam: injection reads volumetric quality,
// camera, output extent, sun/ambient lighting, shadow depth/tint arrays,
// cascade splits, and light-space matrices from ctx; integration reads quality.
// The shader root is pass-specific configuration. Both 3D textures and both
// programs remain pass-owned with the same lazy-init lifetime.
class FroxelPass {
public:
    FroxelPass();
    ~FroxelPass();

    // Initialization failure disables volumetrics until destroy() explicitly
    // releases the state and permits a retry. Frozen replay never initializes.
    bool execute_inject(const RenderContext& ctx, const std::filesystem::path& root_path);
    // Runs the same lazy initialization as the first injection ahead of time, so staged
    // loading can pay for both compute programs and both volumes instead of the first
    // frame. Only ctx.volumetric_quality and ctx.frozen_replay are read. Idempotent: Ready
    // is a no-op, Failed stays Failed without a retry, quality 0 and frozen replay do no GL
    // work. Returns false exactly when execute_inject would. Needs a current GL context.
    bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);
    void execute_integrate(const RenderContext& ctx);
    void destroy(); // Also clears a latched initialization failure for retry.

    Rhi::TextureHandle integrated_texture() const {
        return m_integrated_tex.handle();
    }

private:
    // The single lazy-init path shared by prewarm() and execute_inject().
    bool ensure_initialized(const RenderContext& ctx, const std::filesystem::path& root_path);
    enum class InitializationState {
        Uninitialized,
        Ready,
        Failed
    };
    InitializationState m_initialization_state = InitializationState::Uninitialized;
    Rhi::Program m_inject_program{};
    Rhi::Program m_integrate_program{};
    Rhi::StorageImage m_scatter_tex;    // rgba16f 160x90x64: rgb in-scatter, a sigma
    Rhi::StorageImage m_integrated_tex; // rgba16f 160x90x64: rgb accumulated L, a T
};

} // namespace Luminumbra::Rendering
