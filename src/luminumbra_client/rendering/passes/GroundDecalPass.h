#pragma once

#include "../rhi/DecalDraw.h"

#include <filesystem>
#include <memory>

#include "../ScentFieldRenderMirror.h"

namespace Luminumbra::Rendering {

class Shader;
struct RenderContext;

// Project deferred world positions into the client mirrors. Both draws target
// only albedo, before lighting. An empty mirror costs no draw.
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

    Rhi::TraceView update_traces(const TraceFieldRenderMirror& mirror) {
        return m_draw.update_traces(mirror);
    }
    bool traces_active() const {
        return m_draw.traces_active();
    }
    bool active() const {
        return m_draw.active() || traces_active();
    }

    // The caller binds albedo and selects source-over for traces or additive
    // blending for scent. Both use the position and camera from the context.
    void execute(const RenderContext& ctx, bool traces = false);

private:
    std::unique_ptr<Shader> m_shader;
    Rhi::DecalDraw m_draw;
    float m_scent_scale = 0.9f; // raw Sample() -> intensity (peak deposit ~3.4 -> visible gradient)
};

} // namespace Luminumbra::Rendering
