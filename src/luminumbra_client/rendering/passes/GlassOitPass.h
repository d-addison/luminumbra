#pragma once

#include "../RenderContext.h"
#include "../RenderInputs.h"
#include "../rhi/GlassDraw.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

class Shader;

struct GlassOitPassInput {
    const std::vector<GlassPaneItem>* glass_items = nullptr;
    u32 glass_vao = 0; // Legacy direct hosts.
    std::filesystem::path root_path;
    Rhi::GlassMeshes meshes{};
    Rhi::GeometryHandle pane{};
};

// Weighted blended order-independent-transparency glass pass extracted from
// RenderPipeline. Accumulation and resolve stay together because they share the
// two accumulation targets, MRT FBO, and shaders.
//
// Converted to the RenderContext seam: accumulation reads the prepared view and
// projection, camera, output/internal extents, opaque-scene color, and shared
// lighting depth from ctx; resolve reads the lit-scene FBO, internal extent, and
// fullscreen quad from ctx. The pane list, pane VAO, visible mesh batches and
// shader root are pass-specific inputs. The adapter owns the lazily created MRT and its
// storage for the lifetime of the pass targets. The shaders can
// additionally be built ahead of time by prewarm. Shader lifetime is independent of
// the targets: a resize rebuilds only the targets (destroy_targets), and a failed or
// layout-rejected shader can be rebuilt on its own (reload_missing_shaders).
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
    // Rebuilds each program that is absent after a build attempt (a layout-rejected
    // program is deleted, so the shader roster cannot reload it), independently of its
    // sibling. Present programs are untouched (the roster reload covers them). A pass
    // that never attempted its shaders stays lazy and frozen replay never initializes.
    // Returns true when both programs are valid; the targets follow on the next glass
    // frame once they are.
    bool reload_missing_shaders(const RenderContext& ctx, const std::filesystem::path& root_path);
    void execute_accum(const RenderContext& ctx, const GlassOitPassInput& input);
    void execute_resolve(const RenderContext& ctx, const GlassOitPassInput& input);
    // Releases the targets only; the shaders (and any prewarm) survive. Used when the
    // internal size changes and the shared lighting depth is replaced.
    void destroy_targets();
    bool accumulated() const {
        return m_accumulated;
    }

    // Releases the targets and the shaders.
    void destroy();

    // Offers an existing 2D R16F texture of the internal extent with nearest filtering
    // as the reveal target. Invalid donors and incomplete borrowed attachments fall
    // back to a private texture. The donor is used only when the targets are next
    // created, belongs to its owner (this pass never deletes it), and must be offered
    // again after destroy_targets(). Zero, or never calling this, keeps a private
    // reveal texture.
    void set_borrowed_reveal_target(u32 texture) {
        m_targets.offer(texture);
    }

    // Const diagnostic for replay admission; shader validity is checked separately.
    bool has_targets() const {
        return static_cast<bool>(m_targets.handle());
    }
    bool reveal_is_borrowed() const {
        return m_targets.borrowed();
    }

    const std::unique_ptr<Shader>& accum_shader() const {
        return m_accum_shader;
    }
    const std::unique_ptr<Shader>& resolve_shader() const {
        return m_resolve_shader;
    }
    // Why the last build of each program was rejected by layout validation; empty when
    // the program is present, failed to compile (it then stays in the roster as an
    // invalid program), or was never attempted. A rejected program is deleted, so this
    // is how the reload report and shader health still see it. Cleared by a successful
    // rebuild and by destroy().
    const std::string& accum_rejection() const {
        return m_accum_rejection;
    }
    const std::string& resolve_rejection() const {
        return m_resolve_rejection;
    }

private:
    // Single shader build path shared by prewarm and the lazy first-glass-frame fallback.
    void build_shaders(const std::filesystem::path& root_path);
    void build_accum_shader(const std::filesystem::path& root_path);
    void build_resolve_shader(const std::filesystem::path& root_path);
    bool shaders_ready() const;
    // Creates the accum/reveal textures and the MRT FBO; false when the FBO is incomplete.
    bool create_targets(const RenderContext& ctx, const Rhi::LitScene& scene);
    std::unique_ptr<Shader> m_accum_shader;
    Rhi::GlassPaneBindings m_pane_locations;
    std::unique_ptr<Shader> m_resolve_shader;
    std::string m_accum_rejection;
    std::string m_resolve_rejection;
    bool m_shaders_built = false; // a build was attempted; cleared only by destroy()
    bool m_accumulated = false;
    std::vector<glm::mat4> m_previous_models;
    bool m_transforms_changed = false;
    Rhi::GlassTargets m_targets;
    RenderResourceRegistry m_external; // Direct hosts without a pipeline registry.
};

} // namespace Luminumbra::Rendering
