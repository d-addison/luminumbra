#pragma once

#include "../RenderContext.h"

#include "../rhi/PlantDraw.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

class Camera;
class Shader;

// ===========================================================================
//  render-only PROCEDURAL plant pass (behind render.plant_procgen,
// OFF by default). Renders the new PROGRAMMATICALLY/GENETICALLY/ATMOSPHERICALLY
// grown plants (foliage::GeneratePlant -> TessellatePlant) directly into the
// deferred G-buffer, instead of relying only on the baked static tree models.
//
// The caller (main_client) bakes ONE combined CPU vertex/index buffer for a
// bounded subset of the deterministic tree-scatter positions, with each plant's
// local mesh already TRANSFORMED TO WORLD SPACE at its position. It pushes that
// buffer (plus a signature) via set_plants; the pass uploads it to a dedicated
// VAO/VBO/EBO ONCE and re-uploads only when the signature changes (flag toggle /
// position rebuild). execute draws it into the SAME G-buffer FBO the static
// meshes write (view position, octahedral view normal, albedo, depth), so the
// lighting pass shades it like any other solid geometry.
//
// nothing here touches the sim or world_hash. When disabled (or
// no plants pushed) the pass issues zero GL work, so default behaviour is
// byte-identical.
//
// converted to the RenderContext seam. execute takes a
// const RenderContext& (screen size + the per-frame time snapshot) instead of a
// RenderPipeline&, so the pass reaches no pipeline privates and needs no friend.
// u_time MUST come from ctx.time_seconds (the single per-frame glfwGetTime
// snapshot), NOT a fresh glfwGetTime, so the seam is deterministic.
// ===========================================================================
class PlantProcgenPass {
public:
    // One uploaded vertex (world-space pos + world-space normal + a bake flag in
    // uv.x: 0 = woody branch, 1 = leaf card). Matches the plant_procgen.vert
    // attribute layout (locations 0/1/2/3).
    using Vertex = Rhi::PlantVertex;

    PlantProcgenPass();
    ~PlantProcgenPass();

    void init_shader(const std::filesystem::path& root_path);
    void init_buffers();
    void destroy_buffers();
    void reset_shader();

    // Replace the combined plant mesh. Re-uploads to the GPU only when
    // `signature` differs from the last upload (cheap no-op otherwise). An empty
    // mesh clears the pass (subsequent execute is a no-op).
    void set_plants(const std::vector<Vertex>& vertices,
                    const std::vector<std::uint32_t>& indices,
                    std::uint64_t signature);

    void set_enabled(bool on) {
        m_enabled = on;
    }
    bool enabled() const {
        return m_enabled;
    }
    std::uint64_t signature() const {
        return m_draw.signature();
    }
    std::size_t index_count() const {
        return m_draw.index_count();
    }

    bool has_buffers() const {
        return m_draw.has_buffers();
    }
    // Test inspection of the whole vertex store, including any tail beyond the current upload.
    std::vector<Vertex> read_vertex_store() const {
        return m_draw.read_vertex_store();
    }

    // Initial composition, live updates and nested captures share one allowance
    // until the pipeline finishes the frame, even when the batch is empty.
    static constexpr std::size_t kMaxChangesPerFrame = 256;
    void begin_plant_frame() {
        m_changes = 0;
    }
    bool admit_plant_change() {
        if (m_changes >= kMaxChangesPerFrame)
            return false;
        ++m_changes;
        return true;
    }

    // Draws the combined plant mesh into the currently-bound G-buffer FBO. The
    // caller binds the FBO + sets the viewport (same pattern as the
    // far-field injection). No-op when disabled, no shader, or no geometry.
    void execute(const RenderContext& ctx, const Camera& camera);

private:
    std::unique_ptr<Shader> m_shader;
    Rhi::PlantDraw m_draw;
    std::size_t m_changes = 0;
    bool m_enabled = false;
};

} // namespace Luminumbra::Rendering
