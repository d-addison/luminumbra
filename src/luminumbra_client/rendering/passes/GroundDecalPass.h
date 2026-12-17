#pragma once

#include "../rhi/DecalDraw.h"

#include <filesystem>
#include <memory>

#include "../ScentFieldRenderMirror.h"

namespace Luminumbra::Rendering {

class Shader;
struct RenderContext;

// Render-only pheromone-trail ground decal. A fullscreen deferred
// decal: it reads the G-buffer view-space position, projects each ground pixel into
// the ScentField grid, and additively tints the albedo where food/home trails exist.
// Fed a ONE-WAY ScentFieldRenderMirror each frame; the sim never reads it back, so the
// pass is determinism-neutral. Default-OFF until a valid, non-empty mirror is uploaded.
class GroundDecalPass {
public:
    GroundDecalPass();
    ~GroundDecalPass();

    void init_shader(const std::filesystem::path& root_path);
    void init_buffers(); // empty VAO (verts from gl_VertexID) + lazy scent texture
    void destroy_buffers();
    void reset_shader();

    // Upload the latest sim->render scent snapshot (RG16F). No-op (and clears active)
    // when the mirror is invalid or all-zero, so the default render is byte-identical.
    void update_scent(const ScentFieldRenderMirror& mirror);

    bool active() const {
        return m_draw.active();
    }

    // Draw the fullscreen decal. Caller binds the G-buffer FBO + the albedo draw buffer
    // and sets additive blend.  pass contract: the view-space position
    // texture comes from the RenderContext G-buffer handle and the inverse-view from
    // ctx.camera. A no-op unless a valid, non-empty scent mirror has been uploaded.
    void execute(const RenderContext& ctx);

private:
    std::unique_ptr<Shader> m_shader;
    Rhi::DecalDraw m_draw;
    float m_scent_scale = 0.9f; // raw Sample() -> intensity (peak deposit ~3.4 -> visible gradient)
};

} // namespace Luminumbra::Rendering
