#pragma once

#include "world/WorldAnomalySweep.h"
#include <optional>

namespace Luminumbra {
class Chunk;

namespace WorldAnomalySweepTool {

// The generator fills caller-owned scratch chunks. Never publish them to streaming.
// Hold one worldgen sample scope across the scalar sweep, scatter and voxel reads.
using GenerateChunk = std::function<void(Chunk&)>;
world::SweepReport RunVoxelSweep(world::SweepSource source,
                                 const world::SweepOptions& options,
                                 const GenerateChunk& generate,
                                 std::optional<int> sampling_seed = std::nullopt);
std::string VoxelSweepJson(const world::SweepReport& report, const std::string& preset_hash);

} // namespace WorldAnomalySweepTool
} // namespace Luminumbra
