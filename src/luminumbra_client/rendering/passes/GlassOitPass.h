#pragma once

#include "../RenderContext.h"
#include "../RenderInputs.h"

#include <filesystem>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {

class Shader;

struct GlassOitPassInput {
    const std::vector<GlassPaneItem>* glass_items = nullptr;
    u32 glass_vao = 0;
    std::filesystem::path root_path;
};

// Weighted blended order-independent-transparency glass pass extracted from
// RenderPipeline. Accumulation and resolve stay together because they share the
// two accumulation targets, MRT FBO, and shaders.
//
// Converted to the RenderContext seam: accumulation reads the prepared view and
// projection, camera, output/internal extents, opaque-scene color, and shared
// lighting depth from ctx; resolve reads the lit-scene FBO, internal extent, and
// fullscreen quad from ctx. The pane list, pane VAO, and shader root are
// pass-specific inputs. The MRT FBO and textures remain pass-owned raw GL
// objects, preserving their lazy allocation and cleanup lifetime; the shaders can
// additionally be built ahead of time by prewarm.
class GlassOitPass {
public:
    GlassOitPass();
    ~GlassOitPass();

    // Builds the glass_oit and glass_oit_resolve programs ahead of the first glass frame
    // (world-entry prewarm). Only the shaders: the accum/reveal targets borrow the
    // lighting depth and follow the internal size, so execute_accum still creates them on
    // the first glass frame. Frozen replay never initializes, and a pass whose shaders
    // were already attempted keeps its state, so this is idempotent. Returns true when
    // both programs are valid. execute_accum remains the lazy fallback.
    bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);
    void execute_accum(const RenderContext& ctx, const GlassOitPassInput& input);
    void execute_resolve(const RenderContext& ctx, const GlassOitPassInput& input);
    void destroy();

    // Const diagnostic for replay admission; shader validity is checked separately.
    bool has_targets() const {
        return m_fbo != 0 && m_accum_tex != 0 && m_reveal_tex != 0;
    }

    const std::unique_ptr<Shader>& accum_shader() const {
        return m_accum_shader;
    }
    const std::unique_ptr<Shader>& resolve_shader() const {
        return m_resolve_shader;
    }

private:
    // Single shader build path shared by prewarm and the lazy first-glass-frame fallback.
    void build_shaders(const std::filesystem::path& root_path);
    bool shaders_ready() const;
    // Creates the accum/reveal textures and the MRT FBO; false when the FBO is incomplete.
    bool create_targets(const RenderContext& ctx);
    std::unique_ptr<Shader> m_accum_shader;
    std::unique_ptr<Shader> m_resolve_shader;
    u32 m_fbo = 0;
    u32 m_accum_tex = 0;  // RGBA16F: rgb = sum(w*a*c), a = sum(w*a)
    u32 m_reveal_tex = 0; // R16F: product of (1 - a_i)
};

} // namespace Luminumbra::Rendering
