#pragma once

#include "../AttributedGl.h"
#include "../RenderContext.h"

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
// programs remain pass-owned raw GL objects with the same lazy-init lifetime.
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

    u32 integrated_texture() const {
        return m_integrated_tex;
    }

private:
    // The single lazy-init path shared by prewarm() and execute_inject().
    bool ensure_initialized(const RenderContext& ctx, const std::filesystem::path& root_path);
    enum class InitializationState {
        Uninitialized,
        Ready,
        Failed
    };
    struct InjectUniforms {
        void Cache(u32 program) noexcept;
        int shadow_cascades = -1;
        int shadow_tint_cascades = -1;
        int shadow_tint_enabled = -1;
        int cascade_splits = -1;
        int inverse_view = -1;
        int camera_pos = -1;
        int tan_half_fov_y = -1;
        int aspect = -1;
        int sun_direction = -1;
        int sun_color = -1;
        int ambient_color = -1;
        int base_density = -1;
        int base_height = -1;
        int density_falloff = -1;
        // The injection shader accepts exactly four cascades.
        std::array<int, 4> light_space_matrices{-1, -1, -1, -1};
    } m_inject_uniforms;
    InitializationState m_initialization_state = InitializationState::Uninitialized;
    AttributedGl::Program m_inject_program{};
    AttributedGl::Program m_integrate_program{};
    u32 m_scatter_tex = 0;    // rgba16f 160x90x64: rgb in-scatter, a sigma
    u32 m_integrated_tex = 0; // rgba16f 160x90x64: rgb accumulated L, a T
};

} // namespace Luminumbra::Rendering
