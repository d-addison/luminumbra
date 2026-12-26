#pragma once

#include "../LocalShadows.h"
#include "../TerrainSubmit.h"
#include "../rhi/ShadowDraw.h"

#include <array>
#include <functional>
#include <glm/mat4x4.hpp>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;
class Shader;
class ShadowPass;

struct LocalShadowInput {
    const PointLight* light = nullptr; // Null when no light casts a shadow this frame.
    SubmitTerrainChunksFn submit_terrain;
    // Players and animals use the sun's selection, culled again for each face.
    std::function<TerrainSubmitStats(const glm::mat4&, const glm::vec4 (&)[6])> submit_skinned;
    // Trees, props, authored rocks and held items, drawn with the given program.
    std::function<void(Shader&, const glm::vec4 (&)[6])> submit_casters;
};

// Depth of what stands around one point light, as six views that together see every
// direction. The images exist only from the first light on. Every view is redrawn each frame,
// so a shadow never trails what casts it.
class LocalShadowPass {
public:
    // Runs after the sun's shadows and shares their programs. Without a light it draws
    // nothing. After a refusal ready() is false and the light is drawn unshadowed.
    TerrainSubmitStats execute(RenderResourceRegistry& registry,
                               const ShadowPass& sun,
                               const LocalShadowInput& input,
                               const Rhi::RasterState& caller);
    void destroy(RenderResourceRegistry& registry);

    // True when this frame's images belong to this frame's light.
    [[nodiscard]] bool ready() const noexcept {
        return m_ready;
    }
    [[nodiscard]] const Rhi::LocalShadowTargets& targets() const noexcept {
        return m_targets;
    }
    [[nodiscard]] const std::array<glm::mat4, 6>& matrices() const noexcept {
        return m_matrices;
    }

private:
    Rhi::LocalShadowTargets m_targets;
    Rhi::ShadowParameters m_parameters;
    std::array<glm::mat4, 6> m_matrices{};
    bool m_ready = false;
};

} // namespace Luminumbra::Rendering
