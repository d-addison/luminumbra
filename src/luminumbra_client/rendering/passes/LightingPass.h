#pragma once

#include "../FrameBufferObject.h"
#include "../RenderContext.h"

#include <filesystem>
#include <memory>
#include <string>

namespace Luminumbra::Rendering {

class FarWorldTerrainCoverage;
class Shader;
class RenderResourceRegistry;

// Deferred lighting render pass extracted from RenderPipeline.
// Owns the lighting FBO (HDR color + opaque color copy + depth renderbuffer)
// and the lighting shader. -T12: routed through the RenderContext
// seam — execute/copy/overlay read frame state (g-buffer/shadow/ssao/caustics/
// terrain/aether/light state, screen, the shared quad, stats out-pointer) from
// the RenderContext instead of RenderPipeline. The shadow-cascade fixup (which
// mutates the shared ShadowMap private state + calls a pipeline-private) is
// hoisted to make_lighting_context at the call site; ctx.cascade_splits +
// ctx.light_space_matrices carry the resolved values.
class LightingPass {
public:
    struct CallerState {
        bool depth_test_enabled = false;
        const FarWorldTerrainCoverage* terrain = nullptr;
        glm::vec3 sun_travel{0.0f};
        static CallerState QueryExternal();
    };
    Rhi::CloudShadowField
    prepare_cloud_shadows(const CloudRenderState& cloud, Vec3 eye, bool replay = false);
    struct FarSunStats {
        u32 dispatches = 0;
        u32 columns = 0;
        u32 max_probes = 0;
        u32 uploaded_bytes = 0;
    };
    // Prepare and bind the visibility field for the immediately following draw.
    bool prepare_far_sun(const FarWorldTerrainCoverage& terrain, glm::vec3 sun_travel);
    const FarSunStats& far_sun_stats() const noexcept {
        return m_far_sun_stats;
    }
    static const char* far_sun_source();
    LightingPass();
    ~LightingPass();

    void init_shader(const std::filesystem::path& root_path);
    void init_environment_brdf(RenderResourceRegistry& registry);
    void destroy_environment_brdf(RenderResourceRegistry& registry);
    u32 environment_brdf_texture() const {
        return m_environment_brdf;
    }
    // Root path retained so the lightning overlay program can be built by prewarm or,
    // failing that, lazily on first strike.
    std::filesystem::path m_root_path;
    // the lighting FBO (HDR color attachment + depth
    // renderbuffer) and the standalone opaque-color copy are REGISTRY-OWNED. The
    // lightning scene-copy scratch (m_lightning_scene_copy) uses the same registry. It
    // is a lazily-sized strike-only scratch, not created here. The
    // FrameBufferObject struct captures the complete lighting attachment group.
    void init_lighting_fbo(RenderResourceRegistry& registry, u32 width, u32 height);
    void destroy_lighting_fbo(RenderResourceRegistry& registry);
    void reset_shader();

    void copy_lighting_color_to_opaque_texture(const RenderContext& ctx);
    // Shipping dispatch supplies known enable state; direct hosts preserve arbitrary state.
    // Opt in only when a skybox replaces cleared-depth color before any reader.
    void execute(const RenderContext& ctx, const CallerState& caller, bool skybox_follows = false);
    void execute_external(const RenderContext& ctx, bool skybox_follows = false);
    // Preserve the existing direct-call boundary for previews and pass consumers.
    void execute(const RenderContext& ctx, bool skybox_follows = false) {
        return execute_external(ctx, skybox_follows);
    }
    bool depth_copied_from_gbuffer() const {
        return m_depth_copied_from_gbuffer;
    }

    // full-scene lightning light-pulse + bolt overlay. A strike is a
    // deterministic SIM world event (in the `weather` world_hash sub-hash); this is
    // the one-way  render response. Drawn as a tiny additive full-screen pass
    // into the lighting FBO AFTER the skybox/water/particles so the transient flash
    // + the screen-space bolt composite over BOTH the lit terrain and the sky (the
    // main lighting shader only shades G-buffer geometry; the skybox overwrites sky
    // pixels). A no-op (zero added cost) when no strike is active. Owned by the
    // LightingPass so the lightning injection stays part of the lighting subsystem.
    void execute_lightning_overlay(const RenderContext& ctx);
    // Builds the lightning overlay program ahead of the first strike (world-entry
    // prewarm). Needs init_shader to have recorded the shader root; frozen replay never
    // initializes. A program that already exists is kept, so this is idempotent, and
    // execute_lightning_overlay stays the lazy fallback. Returns true when the program is
    // present and valid.
    bool prewarm_lightning_overlay(const RenderContext& ctx);
    // Explicit reload for a layout-rejected overlay (it is deleted, so the roster cannot
    // reload it): clears the rejection latch and builds once. Does nothing when the
    // overlay was not rejected, when frozen replay is active, or before init_shader.
    // Returns true when no rejection remains.
    bool reload_rejected_lightning_overlay(const RenderContext& ctx);
    // Why the overlay was rejected by layout validation; empty when it is not latched.
    // Cleared by a successful reload and by reset_shader.
    const std::string& lightning_overlay_rejection() const {
        return m_lightning_overlay_rejection;
    }

    FrameBufferObject& lighting_fbo() {
        return m_lighting_fbo;
    }
    const FrameBufferObject& lighting_fbo() const {
        return m_lighting_fbo;
    }
    const std::unique_ptr<Shader>& shader() const {
        return m_lighting_shader;
    }
    // The lightning overlay program: null until prewarm or the first strike builds it, and
    // non-null but invalid after a failed build so the shader roster can reload it.
    const std::unique_ptr<Shader>& lightning_overlay_shader() const {
        return m_lightning_overlay_shader;
    }

private:
    struct CloudResources;
    std::unique_ptr<CloudResources> m_clouds;
    struct FarSunResources;
    std::unique_ptr<FarSunResources> m_far_sun;
    FarSunStats m_far_sun_stats;
    struct UniformNames;
    std::unique_ptr<UniformNames> m_uniform_names;
    FrameBufferObject m_lighting_fbo;
    bool m_depth_copied_from_gbuffer = false;
    Rhi::TextureHandle m_brdf{};
    u32 m_environment_brdf = 0; // registry-owned; independent of framebuffer size
    std::unique_ptr<Shader> m_lighting_shader;
    std::unique_ptr<Shader> m_contribution_shader;
    RenderResourceRegistry* m_registry = nullptr;
    Rhi::ProgramHandle m_contribution_source_program{};
    Rhi::TextureHandle m_contribution{};
    unsigned int m_contribution_texture = 0;
    unsigned int m_contribution_width = 0;
    unsigned int m_contribution_height = 0;
    void reset_contributions();
    bool prepare_contributions(const RenderContext& ctx);
    // the lightning overlay program (full-screen additive). Built by prewarm during
    // world entry, or lazily on first use when prewarm did not run.
    std::unique_ptr<Shader> m_lightning_overlay_shader;
    // Non-empty after layout validation deleted the overlay program: the latch that keeps
    // strike frames from rebuilding it.
    std::string m_lightning_overlay_rejection;
    // Single build path shared by prewarm and the lazy first-strike fallback.
    void build_lightning_overlay_shader();
    // Scratch texture holding a copy of the composited scene the overlay reads
    // (additive over the current lighting FBO color). Sized to the framebuffer.
    Rhi::TextureHandle m_lightning_scene_copy{};
    int m_lightning_copy_w = 0;
    int m_lightning_copy_h = 0;
};

} // namespace Luminumbra::Rendering
