#pragma once

// =============================================================================
// FoliageSurface — the world surface-query callback behind FoliagePass scatter.
// =============================================================================
// Resolves, at a world (x,z), the terrain surface height + a slope estimate +
// a moisture estimate for ground-cover placement. Placement reads the current water sheet
// on the owner thread and never writes to simulation state.
// The slope is derived from finite-difference height samples; the moisture
// from the biome humidity proxy (the biome density already encodes it, so a
// mild render-side modulation suffices). The query skips underwater columns
// and roofed-cave columns. Shared by the shipping client's in-game scatter
// (main_client), the worldgen preview diorama, and the QA scenario harness.

#include "rendering/passes/FoliagePass.h"

#include <filesystem>
#include <optional>
#include <span>
#include <unordered_map>

namespace Luminumbra {
class Chunk;
}

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Rendering {

bool LoadWorldFoliage(FoliagePass& pass,
                      const std::filesystem::path& data_root,
                      const Systems::SHIELD_WorldSystem& world,
                      std::optional<glm::vec2> spawn = std::nullopt);

// The same rules with an authored kit's parts and species variants behind them.
bool LoadWorldFoliage(FoliagePass& pass,
                      const std::filesystem::path& data_root,
                      const Systems::SHIELD_WorldSystem& world,
                      std::optional<glm::vec2> spawn,
                      const Client::App::WorldContentKit* kit);

// The surface column is shared by gameplay, preview and both capture paths.
std::optional<FoliageScatterInput> FoliageScatterColumn(const Systems::SHIELD_WorldSystem& world,
                                                        const glm::ivec3& coords);

// Only the owner thread inspects residency and applies the current water mask.
struct FoliageWaterStamp {
    std::weak_ptr<const Chunk> source;
    u32 revision = 0;
    u64 ring = 0;
    u64 invalidation = 0;
    int resolution = 0;
    bool resident = false;
    bool has_depth = false;

    void refresh(const Systems::SHIELD_WorldSystem& world,
                 const Chunk* owner,
                 FoliageScatterInput& column);
};

class FoliageColumnCache {
public:
    const std::vector<FoliageScatterInput>& update(const Systems::SHIELD_WorldSystem& world,
                                                   std::span<Chunk* const> chunks);

private:
    struct Entry {
        std::optional<FoliageScatterInput> column;
        FoliageWaterStamp water;
        u64 seen = 0;
    };
    std::unordered_map<ChunkID, Entry> entries;
    std::vector<FoliageScatterInput> visible;
    u64 frame = 0;
};

// Context handed (type-erased) to FoliagePass::SurfaceQuery callbacks.
struct FoliageScatterContext {
    Luminumbra::Systems::SHIELD_WorldSystem* world_system = nullptr;
    // The normal placement path already masks individual roots after ordinal assignment.
    bool masked_by_placement = false;
    std::optional<FoliageScatterInput> last_column{};
    FoliageWaterStamp water{};
};

FoliagePass::SurfaceSample FoliageSurfaceQuery(void* ctx, float world_x, float world_z);

} // namespace Luminumbra::Rendering
