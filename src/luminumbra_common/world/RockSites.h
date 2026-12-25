#pragma once

// Where scattered rocks stand. RockSites() is a pure function of the world seed and the
// 128 m cell, so a client draws and a server blocks the same rocks. Nothing here may
// depend on the graphics settings or the meshes of one peer.

#include "RockField.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::World {

inline constexpr float kScatterCellSize = 128.0f;
inline constexpr int kRockSitesPerAxis = 7;

// Pure, thread-safe world reads. They are called from jobs.
struct ScatterQueries {
    std::function<float(float, float)> terrain_height;
    std::function<float(float, float)> water_level;
    // SOLID is < 0 and air is >= 0.
    std::function<float(float, float, float)> density_at;
    // Generated structures are absent from the scalar density field. Optional.
    std::function<bool(int, int)> structure_in_cell;
    // Ground cover in 0..1.
    std::function<float(float, float)> vegetation_density;
    // Index into the biome names. Optional.
    std::function<std::uint8_t(float, float)> biome_id;
    // Held while a cell is computed, so the world generator cannot change under it.
    // Optional.
    std::function<std::shared_ptr<void>()> read_scope;
};

// The queries and biome names of a real world, which must outlive the queries.
ScatterQueries ScatterWorldQueries(const Systems::SHIELD_WorldSystem& world);
std::vector<std::string> ScatterBiomeNames(const Systems::SHIELD_WorldSystem& world);

// The random stream of every scatter layer.
[[nodiscard]] std::uint64_t ScatterMix(std::uint64_t z);
[[nodiscard]] std::uint64_t
ScatterKey(std::uint64_t seed, std::int32_t x, std::int32_t z, std::uint64_t salt);
[[nodiscard]] float ScatterUnit(std::uint64_t bits); // 0..1, never 1

struct ScatterSite {
    float x = 0;
    float z = 0;
    std::uint64_t rng = 0;

    float draw() {
        rng += 0x9E3779B97F4A7C15ull;
        return ScatterUnit(ScatterMix(rng));
    }
};

// Height of the solid ground near the heightmap estimate `h`. Empty over an opening or
// under a generated structure.
[[nodiscard]] std::optional<float>
PropGround(const ScatterQueries& queries, float x, float h, float z);
[[nodiscard]] float GradientSlope(const ScatterQueries& queries, float x, float z);

// Multiplier on the slope-driven rock density.
[[nodiscard]] float ScatterRockCover(const std::string& biome);

// A disc that stays free of rocks. The default clears nothing.
struct RockSiteRules {
    glm::vec2 clear_center{0.0f};
    float clear_radius_m = 0.0f;
};
// Solid rocks keep off the generated spawn, so nobody starts inside one. Without solid
// rocks the rocks are decoration and stay where they always were.
[[nodiscard]] RockSiteRules WorldRockRules(const Systems::SHIELD_WorldSystem& world,
                                           const RockShapes& shapes);

struct RockSite {
    glm::vec3 surface{0.0f};  // the ground point, which names a kit rock (RockId)
    glm::vec3 position{0.0f}; // of a procedural rock, settled into the ground
    glm::vec3 scale{1.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    float yaw = 0; // `rotation` as radians about +Y
    float settle = 0;
    float part_roll = 0;    // for the choice among procedural meshes
    std::uint64_t rank = 0; // random and fixed per site
    std::size_t biome = 0;  // index into the names, or their count when unknown
};

// The rocks of one cell in site order. Thread-safe.
[[nodiscard]] std::vector<RockSite> RockSites(std::uint64_t seed,
                                              std::span<const std::string> biome_names,
                                              const RockSiteRules& rules,
                                              const ScatterQueries& queries,
                                              std::int32_t cell_x,
                                              std::int32_t cell_z);

// Makes the rock field of each world that a session opens, for
// GameSession::SetRockFieldSource. Empty without shapes. The field keeps what it computed,
// so the generator of a world must not change after the field was first read.
[[nodiscard]] std::function<std::shared_ptr<const RockField>(const Systems::SHIELD_WorldSystem&)>
WorldRockFields(RockShapes shapes);

// The rocks of every kit installed below a runtime root. Null without any. Throws
// std::runtime_error or std::invalid_argument when a pack is damaged.
[[nodiscard]] RockShapes InstalledRockShapes(const std::filesystem::path& root);

} // namespace Luminumbra::World
