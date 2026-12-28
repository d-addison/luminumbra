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
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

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
    struct Target {
        const Chunk* selected = nullptr;
        u64 geometry_revision = 0;
        u64 ring = 0;
        u64 invalidation = 0;
        int resolution = 0;
        bool resident = false;
        bool has_depth = false;
    };

    std::weak_ptr<const Chunk> source;
    u64 revision = 0;
    u64 ring = 0;
    u64 invalidation = 0;
    int resolution = 0;
    bool resident = false;
    bool has_depth = false;

    Target observe(const Systems::SHIELD_WorldSystem& world,
                   const Chunk* owner,
                   const glm::ivec2& chunk_xz) const;
    bool matches(const Target& target) const;
    void apply(const Systems::SHIELD_WorldSystem& world,
               const Target& target,
               FoliageScatterInput& column);
    bool refresh(const Systems::SHIELD_WorldSystem& world,
                 const Chunk* owner,
                 FoliageScatterInput& column);
};

class FoliageColumnCache {
public:
    using Admit = std::function<bool()>;
    using NeedWater = std::function<bool(const FoliageScatterInput&)>;

    const std::vector<FoliageScatterInput>& update(const Systems::SHIELD_WorldSystem& world,
                                                   std::span<Chunk* const> chunks,
                                                   const Admit& admit = {},
                                                   const NeedWater& need_water = {});
    bool complete() const {
        return last_complete;
    }
    const std::vector<FoliageScatterInput>& columns() const {
        return visible;
    }
    std::uint64_t water_rebuilds() const {
        return water_rebuild_count;
    }

private:
    struct Entry {
        std::optional<FoliageScatterInput> column;
        FoliageWaterStamp water;
        u64 seen = 0;
    };
    std::unordered_map<ChunkID, Entry> entries;
    std::vector<const FoliageScatterInput*> pending;
    std::vector<FoliageScatterInput> visible;
    u64 frame = 0;
    std::uint64_t water_rebuild_count = 0;
    bool last_complete = true;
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
