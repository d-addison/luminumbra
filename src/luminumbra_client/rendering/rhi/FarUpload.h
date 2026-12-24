#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace Luminumbra {
struct VoxelVertex;

namespace Rendering::Rhi {

// Context-thread owner. Terrain and water are uploaded independently before
// the completed region replaces its predecessor.
struct FarRegionStorage;
struct ReleaseFarRegion {
    void operator()(FarRegionStorage* storage) const noexcept;
};
using FarRegionMesh = std::unique_ptr<FarRegionStorage, ReleaseFarRegion>;

FarRegionMesh upload_far_region(std::span<const VoxelVertex> vertices,
                                std::span<const std::uint32_t> indices,
                                const std::string& label);
void bind_far_region(const FarRegionMesh& mesh);
// Null on OpenGL.
class RegionMesh;
const RegionMesh* region_mesh(const FarRegionMesh& mesh);

} // namespace Rendering::Rhi
} // namespace Luminumbra
