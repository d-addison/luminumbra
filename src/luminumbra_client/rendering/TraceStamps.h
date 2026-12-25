#pragma once

#include "DecalStampInstances.h"
#include "luminumbra_common/fields/SimulatedTraceField.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <optional>
#include <vector>

namespace Luminumbra::Rendering {

// Boot prints, paw prints and soot for the tracks near the viewer (docs/decals.md). A reader of
// the shared trace field; it never writes to it.
[[nodiscard]] std::vector<DecalWorldInstance>
BuildTraceStamps(const Materials::DecalManifest& manifest,
                 const world::SimulatedTraceField& field,
                 glm::vec3 eye,
                 std::uint64_t tick);

// Rebuilds the stamps only when the field, the viewer's cell or the fade step changed.
class TraceStamps {
public:
    static constexpr int kRadiusCells = 20;

    // Empty when the last list still stands.
    [[nodiscard]] std::optional<std::vector<DecalWorldInstance>>
    Update(const Materials::DecalManifest& manifest,
           const world::SimulatedTraceField& field,
           glm::vec3 eye,
           std::uint64_t tick);

private:
    struct View {
        const world::SimulatedTraceField* field = nullptr;
        std::uint64_t generation = 0;
        std::uint64_t fade_step = 0;
        glm::ivec2 cell{0};
        bool operator==(const View&) const = default;
    };
    std::optional<View> m_view;
};

} // namespace Luminumbra::Rendering
