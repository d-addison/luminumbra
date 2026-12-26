#pragma once

#include "Canopy.h"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

// The engine's own broadleaf trees. Geometry and textures are pure functions of the fixed
// recipes in GeneratedTrees.cpp: no asset files, no world seed, no simulation input. They
// stand in every forest until a kit replaces them through RenderPipeline::set_canopy_variants.
//
// All mesh levels share one set of leaf sprays and centre lines and differ only in how round
// the bark is, so a level switch cannot move the silhouette. Levels 1 and 2 are the same mesh.
// The renderer picks the coarsest level that meets the pixel limit, so each tree has two
// mesh batches per role: 3 trees x (2 levels x 3 roles + 1 billboard) = 21 draws of 24.
std::vector<Canopy> GenerateTrees();

// One rounded mass of a shrub, in the shrub's own metres.
struct BushLobe {
    glm::vec3 center;
    glm::vec3 scale;
};

// A shrub made of the trees' leaf sprays, for the "leaf_spray" texture: one mesh for each range
// of kBushLodDistance, nearest first. Each mesh fills the box from `lo` to `hi`, extended down to
// local height 0.
inline constexpr std::size_t kBushMeshLevels = 4;
std::array<MeshPayload, kBushMeshLevels> GenerateBush(std::span<const BushLobe> lobes,
                                                      const glm::vec3& lo,
                                                      const glm::vec3& hi,
                                                      std::uint64_t seed);

// One layer of the static-model arrays: 512 x 512 RGBA8, full mip chain, level 0 first.
struct GeneratedTreeTexture {
    static constexpr int side = 512;
    static constexpr int mips = 10;
    std::vector<std::uint8_t> albedo;  // sRGB, alpha is the leaf cutout
    std::vector<std::uint8_t> normal;  // tangent space, +Y up
    std::vector<std::uint8_t> surface; // occlusion, roughness, metallic
};

// "trunk_bark", "branch_bark" or "leaf_spray"; throws std::invalid_argument for other names.
GeneratedTreeTexture GenerateTreeTexture(std::string_view name);

} // namespace Luminumbra::Rendering
