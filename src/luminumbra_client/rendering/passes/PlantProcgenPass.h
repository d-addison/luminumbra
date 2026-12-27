#pragma once

#include "../RenderContext.h"

#include "../rhi/PlantDraw.h"
#include "../rhi/Program.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

class Camera;
class Shader;

// The plant pass draws one combined world-space batch into the G-buffer.
// Structural edits replace the batch. Biomass edits scale disjoint ranges
// of existing vertices without changing the draw or the simulation.
class PlantProcgenPass {
public:
    // Signed U selects leaf or bark. Zero is reserved for gameplay markers.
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
                    std::uint64_t signature,
                    std::span<const Vec3> live_offsets = {});
    [[nodiscard]] bool scale_plants(std::span<const Rhi::PlantScale> changes,
                                    std::uint64_t signature) {
        return m_draw.scale_plants(m_scale_program.handle(), changes, signature);
    }

    // Growth playback for the plants that are changing stage. Both are
    // absent for a field at rest. `has_growth_kernel` is false when the
    // kernel could not be built, and then a stage change shows at once.
    bool has_growth_kernel() const {
        return static_cast<bool>(m_grow_program);
    }
    [[nodiscard]] bool set_growth_streams(std::span<const float> order,
                                          std::span<const std::uint32_t> start_words) {
        return m_draw.set_growth_streams(order, start_words);
    }
    std::size_t growth_stream_bytes() const {
        return m_draw.growth_stream_bytes();
    }
    void release_growth_streams() {
        m_draw.release_growth_streams();
    }
    [[nodiscard]] bool grow_plants(std::span<const Rhi::PlantGrow> plants) {
        return m_draw.grow_plants(m_grow_program.handle(), plants);
    }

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
    static constexpr std::size_t kMaxChangesPerFrame = Rhi::PlantDraw::kMaxChanges;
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
    Rhi::Program m_scale_program;
    Rhi::Program m_grow_program;
    Rhi::PlantDraw m_draw;
    std::size_t m_changes = 0;
    bool m_enabled = false;
};

} // namespace Luminumbra::Rendering
