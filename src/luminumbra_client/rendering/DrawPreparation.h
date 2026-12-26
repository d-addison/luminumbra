#pragma once

#include "DrawPreparationStats.h"
#include "luminumbra_common/world/Chunk.h"
#include "passes/WaterPass.h"
#include "rhi/SceneStorage.h"

#include <cstdint>
#include <glm/gtc/matrix_transform.hpp>
#include <optional>
#include <vector>

namespace Luminumbra::Rendering {

// Only translations, geometry generations and index counts persist across views.
// Animation, camera and history are supplied when the pass executes.
class WaterDrawPreparation {
public:
    struct Inputs {
        std::uint64_t chunk_order;
        bool enabled;
        bool ladder;
        bool shader_ready;

        bool operator==(const Inputs&) const = default;
    };

    void reset() {
        m_cached_inputs.reset();
        m_input.draw_items.clear();
    }

    const WaterPassInput& input() const {
        return m_input;
    }

    template<class Snapshot>
    void prepare(const std::vector<Snapshot>& chunks,
                 const Rhi::SceneStorage& scene,
                 Inputs inputs,
                 bool reuse,
                 DrawPreparationStats& stats) {
        if (reuse && m_cached_inputs == inputs && m_water_revision == scene.water_revision()) {
            ++stats.water_lists_reused;
            return;
        }
        // A failed allocation must never certify a partially rebuilt list.
        reset();
        if (inputs.enabled) {
            for (const auto& chunk : chunks) {
                const auto it = scene.water.find(chunk.id);
                if (it == scene.water.end() ||
                    !WaterPreparationDrawConsumes(it->second.element_count) ||
                    (inputs.ladder &&
                     !it->second.PresentedLadderWaterEligible(inputs.shader_ready))) {
                    continue;
                }
                const auto model = glm::translate(
                    glm::mat4(1.0f),
                    glm::vec3(chunk.coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z)));
                m_input.draw_items.push_back(
                    {model, it->second.geometry, it->second.element_count});
            }
        }
        m_cached_inputs = inputs;
        m_water_revision = scene.water_revision();
        ++stats.water_lists_rebuilt;
    }

private:
    std::optional<Inputs> m_cached_inputs;
    std::uint64_t m_water_revision = 0;
    WaterPassInput m_input;
};

} // namespace Luminumbra::Rendering
