#include "AcousticTerrain.h"

#include "systems/SHIELD_WorldSystem.h"
#include "world/Chunk.h"

#include <cstdint>
#include <vector>

namespace Luminumbra::Client::Audio {
namespace {

constexpr std::size_t kCorners = 17;

// Chunks at a coarse level of detail, or still generating, have other sizes.
bool HasDensity(const Chunk& chunk) {
    return chunk.sdf_data.size() == kCorners * kCorners * kCorners;
}
bool HasHeights(const Chunk& chunk) {
    return chunk.heightmap_data.size() == kCorners * kCorners;
}

} // namespace

std::optional<std::uint64_t> AcousticTerrain::Revision(const glm::ivec3& brick) {
    const auto chunk = world_.find_streamed_chunk(IVec3(brick));
    if (!chunk || (!HasDensity(*chunk) && !HasHeights(*chunk)))
        return std::nullopt;
    // voxel_revision restarts when a chunk is regenerated or loaded again, so the
    // chunk object and the arrays it holds are part of the key.
    std::uint64_t key = 14'695'981'039'346'656'037ull;
    const auto mix = [&key](std::uint64_t value) {
        key = (key ^ value) * 1'099'511'628'211ull;
        key ^= key >> 32;
    };
    mix(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(chunk.get())));
    mix(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(chunk->sdf_data.data())));
    mix(chunk->sdf_data.size() + (chunk->material_data.size() << 20));
    mix(chunk->voxel_revision());
    return key;
}

bool AcousticTerrain::Fill(const glm::ivec3& brick,
                           std::array<std::uint8_t, AcousticBrick::kCells>& cells) {
    const auto chunk = world_.find_streamed_chunk(IVec3(brick));
    if (!chunk)
        return false;
    if (HasDensity(*chunk))
        return AcousticCellsFromDensity(
            chunk->sdf_data, chunk->material_data, chunk->heightmap_data, brick.y, cells);
    if (!HasHeights(*chunk))
        return false;
    std::vector<float> density(kCorners * kCorners * kCorners);
    for (std::size_t z = 0; z < kCorners; ++z)
        for (std::size_t y = 0; y < kCorners; ++y)
            for (std::size_t x = 0; x < kCorners; ++x)
                density[x + kCorners * (y + kCorners * z)] =
                    static_cast<float>(brick.y * AcousticBrick::kSide + static_cast<int>(y)) -
                    chunk->heightmap_data[x + kCorners * z];
    return AcousticCellsFromDensity(density, {}, chunk->heightmap_data, brick.y, cells);
}

} // namespace Luminumbra::Client::Audio
