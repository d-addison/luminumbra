#pragma once

#include "FarWorldOwnership.h"
#include "luminumbra_common/world/FarWantedSet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Luminumbra::Rendering {

struct FarVolumeDrawRecord;

// Cached once per uploaded mesh, independent of the sun angle. Each cell covers
// eight by eight density samples. The low/high words are the inclusive Y range
// in the tile vertex lattice. Inverted bounds distinguish gaps and folded surfaces.
struct FarSunTile {
    static constexpr std::size_t kSide = 16;
    static constexpr std::uint32_t kEmpty = 0xffffu;
    static constexpr std::uint32_t kFold = 0xfffeu;
    std::array<float, 4> origin_edge{};
    std::array<std::uint32_t, kSide * kSide> columns{};
};

// Render-thread-only coverage of successful terrain submissions. No GPU pointers
// escape submission. The clipped window is at most eight cells per axis per tier;
// off-window draws cannot overwrite its direct-mapped cells, even with explicit
// manifests. Full key checks prevent absent cells from aliasing resident ones.
// Storage is fixed at five tiers * 64 cells and charged with the renderer owner.
class FarWorldTerrainCoverage {
public:
    // Only immutable CPU summaries survive the draw. A missing slot clears its
    // previous occupant even if a subsequent tile maps to the same bucket.
    // std430 prefix shared by compute and deferred lighting.
    struct alignas(16) SunTiles {
        static constexpr std::size_t kCount = 64 * World::kFarTierCount;
        std::array<decltype(FarSunTile::origin_edge), kCount> origins{};
        std::array<decltype(FarSunTile::columns), kCount> heights{};
    };
    bool UpdateSunTiles(SunTiles& tiles) const noexcept;
    void Clear() noexcept;
    void Begin(const std::array<double, 3>& camera) noexcept;
    // Call only after the current, spanning allocation was successfully drawn.
    void RecordSubmitted(const FarVolumeDrawRecord& record) noexcept;
    // Five direct cell probes, independent of tree count, resident count and
    // world size. The clip/span/arrival tests mirror terrain fragment ownership.
    bool Covers(const std::array<double, 3>& position) const noexcept;

private:
    struct Entry {
        World::FarTileKey key;
        World::FarVolumeSpan span;
        FarWorldArrival arrival;
        double outer_radius = 0;
        bool present = false;
        std::shared_ptr<const FarSunTile> sun_tile;
    };
    static std::size_t Slot(std::int64_t tile_x, std::int64_t tile_z) noexcept;
    std::array<std::array<Entry, 64>, World::kFarTierCount> entries_{};
    std::array<double, 3> camera_{};
};

inline bool FarWorldTerrainCoverage::UpdateSunTiles(SunTiles& tiles) const noexcept {
    bool changed = false;
    std::size_t slot = 0;
    for (const auto& tier : entries_) {
        for (const auto& entry : tier) {
            auto& origin = tiles.origins[slot];
            auto& heights = tiles.heights[slot];
            if (const auto& tile = entry.sun_tile) {
                if (origin != tile->origin_edge || heights != tile->columns) {
                    origin = tile->origin_edge;
                    heights = tile->columns;
                    changed = true;
                }
            } else if (origin[3] != 0) {
                origin = {};
                heights = {};
                changed = true;
            }
            ++slot;
        }
    }
    return changed;
}

} // namespace Luminumbra::Rendering
