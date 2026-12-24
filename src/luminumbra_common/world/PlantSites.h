#pragma once

// Where wild trees and bushes stand. PlantSites() is a pure function of the world seed and the
// 128 m cell, like RockSites(), so every peer agrees on the tree a player tends. Nothing here may
// depend on the graphics settings or the meshes of one peer.

#include "RockSites.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace Luminumbra::World {

enum class PlantLayer : std::uint8_t {
    Tree,
    Bush,
};

inline constexpr int kTreeSitesPerAxis = 10;
inline constexpr int kMaxTreesPerCell = 80;
inline constexpr int kBushSitesPerAxis = 16;
inline constexpr int kMaxBushesPerCell = 200;

// Trees keep clear of the spawn, and further along +z where the first view looks.
struct PlantSiteRules {
    glm::vec2 spawn{0.0f};
    float clear_radius_m = 16.0f;
    float clear_overlook_m = 20.0f;
};

struct PlantSite {
    glm::vec3 position{0.0f}; // already settled into the ground
    glm::vec3 scale{1.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    float settle = 0;      // how far below the ground surface position.y lies
    std::size_t biome = 0; // index into the biome names, or their count without one
    float part_roll = 0;   // 0..1, picks the mesh
    std::uint64_t rank = 0;
};

// Trees per unit of grove cover in a biome, 0..1.
[[nodiscard]] float ScatterTreeCover(const std::string& biome, float vegetation);

// Every site of the cell that can carry a plant, before a full cell is thinned.
[[nodiscard]] std::vector<PlantSite> PlantSites(PlantLayer layer,
                                                std::uint64_t seed,
                                                std::span<const std::string> biome_names,
                                                const PlantSiteRules& rules,
                                                const ScatterQueries& queries,
                                                std::int32_t cell_x,
                                                std::int32_t cell_z);

// Sites below this rank stay when a cell holds more than its limit. Thins evenly: dropping the
// tail would leave a bare strip along one edge.
[[nodiscard]] std::uint64_t PlantRankCutoff(std::span<const std::uint64_t> ranks,
                                            std::size_t limit);

// The wild tree nearest `at` on the ground plane, within `reach` metres.
[[nodiscard]] std::optional<PlantSite> NearestWildTree(std::uint64_t seed,
                                                       std::span<const std::string> biome_names,
                                                       const PlantSiteRules& rules,
                                                       const ScatterQueries& queries,
                                                       const glm::vec3& at,
                                                       float reach);

} // namespace Luminumbra::World
