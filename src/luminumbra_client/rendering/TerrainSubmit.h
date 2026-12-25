#pragma once

// The G-buffer, each shadow cascade and each view of a shadowed point light invoke this
// callback once. The pipeline
// owns culling and bucket order. The caller owns the active target, shader,
// clip and depth state, and folds the returned counts into its pass statistics.

#include "DrawHistory.h"

#include <array>
#include <cstddef> // std::size_t
#include <cstdint>
#include <functional>  // std::function
#include <glm/glm.hpp> // glm::vec4 (frustum plane)

namespace Luminumbra::Rendering {

class GBufferDiagnosticCapture;

struct DiagnosticTerrainDraw {
    static constexpr HistoryClass history_class = HistoryClass::Rigid;

    std::array<std::int32_t, 3> chunk{};
    int lod = -1;
    std::uint32_t mesh_version = 0;
    std::uint64_t geometry_generation = 0;
};

// A diagnostic refusal clears the identity and nulls the capture. The adapter
// then batches the unconsumed tail and all subsequent buckets normally.
using TerrainIdentityWriter = void (*)(GBufferDiagnosticCapture*&,
                                       const DiagnosticTerrainDraw&,
                                       bool ladder);
void WriteTerrainIdentity(GBufferDiagnosticCapture*& capture,
                          const DiagnosticTerrainDraw& resident,
                          bool ladder);

struct TerrainSubmitStats {
    std::size_t visible_chunks = 0;
    std::size_t draws = 0;
    std::size_t indices = 0;
};

// Submit the visible live-terrain chunks for one set of six frustum planes.
// Returns the cull/draw/index counts; the caller folds them into its own pass
// stats. The array-reference parameter matches the shared terrain-submit signature
// and the current CullHierarchical(const glm::vec4[6]) shape exactly.
using SubmitTerrainChunksFn =
    std::function<TerrainSubmitStats(const glm::vec4 (&frustum_planes)[6])>;

} // namespace Luminumbra::Rendering
