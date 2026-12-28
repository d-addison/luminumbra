#include "PlantSites.h"

#include "../systems/SHIELD_WorldSystem.h"
#include "LandmarkVolumes.h"
#include "TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::World {
namespace {

constexpr float kTau = 6.2831853f;
// Name the layers in the scatter's random streams.
constexpr std::uint64_t kTreeSalt = 0x100;
constexpr std::uint64_t kBushSalt = 0x102;

// Smooth value noise in 0..1. Groves run across cell edges because the lattice
// belongs to the world and not to a cell.
float Grove(std::uint64_t seed, float x, float z) {
    constexpr float kGroveSize = 96.0f;
    constexpr std::uint64_t kGroveSalt = 0x67726F7665ull;
    const float gx = x / kGroveSize, gz = z / kGroveSize;
    const float x0 = std::floor(gx), z0 = std::floor(gz);
    const auto node = [&](int dx, int dz) {
        return ScatterUnit(ScatterKey(seed,
                                      static_cast<std::int32_t>(x0) + dx,
                                      static_cast<std::int32_t>(z0) + dz,
                                      kGroveSalt));
    };
    const auto smooth = [](float t) {
        return t * t * (3.0f - 2.0f * t);
    };
    const float tx = smooth(gx - x0), tz = smooth(gz - z0);
    return std::lerp(
        std::lerp(node(0, 0), node(1, 0), tx), std::lerp(node(0, 1), node(1, 1), tx), tz);
}

// The heightmap ignores the cave SDF, so a column can sit under a cavern roof.
bool Roofed(const ScatterQueries& queries, float x, float h, float z) {
    for (float up = 1.0f; up <= 6.0f; up += 1.0f) {
        if (queries.density_at(x, h + up, z) < 0.0f)
            return true;
    }
    return false;
}

struct TreeCover {
    const char* name;
    float trees;
};
constexpr auto kTreeCover = std::to_array<TreeCover>({
    {"woodland", 1.0f},
    {"wetland", 0.45f},
    {"highlands", 0.35f},
    {"plains", 0.35f},
    {"strand", 0.08f},
    {"alpine", 0.0f},
    {"tundra", 0.0f},
    {"desert", 0.0f},
    {"badlands", 0.0f},
});

const TreeCover* FindCover(const std::string& biome) {
    const auto it =
        std::ranges::find_if(kTreeCover, [&](const TreeCover& c) { return biome == c.name; });
    return it == kTreeCover.end() ? nullptr : &*it;
}

std::size_t
BiomeAt(std::span<const std::string> biome_names, const ScatterQueries& queries, float x, float z) {
    const std::size_t none = biome_names.size();
    return none == 0 || !queries.biome_id ? none
                                          : std::min<std::size_t>(queries.biome_id(x, z), none);
}

bool PlaceTree(ScatterSite& site,
               std::uint64_t seed,
               std::span<const std::string> biome_names,
               const PlantSiteRules& rules,
               const ScatterQueries& queries,
               PlantSite& out) {
    constexpr float kGroveBase = 0.22f;
    constexpr float kGroveGain = 0.62f;
    constexpr float kSlopeProbe = 4.0f;
    constexpr float kSlopeMax = 5.5f;
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    out.part_roll = site.draw();
    const float full = kGroveBase + kGroveGain * Grove(seed, x, z);
    if (roll > full)
        return false;
    const std::size_t biome = out.biome = BiomeAt(biome_names, queries, x, z);
    if (biome < biome_names.size()) {
        const auto& name = biome_names[biome];
        const float cover =
            ScatterTreeCover(name, FindCover(name) ? 0.0f : queries.vegetation_density(x, z));
        if (cover <= 0 || roll > full * cover)
            return false;
    }
    glm::vec2 from_spawn = glm::vec2(x, z) - rules.spawn;
    from_spawn.y -= std::clamp(from_spawn.y, 0.0f, std::max(rules.clear_overlook_m, 0.0f));
    const float clear = rules.clear_radius_m;
    if (glm::dot(from_spawn, from_spawn) < clear * clear)
        return false;
    const float h = queries.terrain_height(x, z);
    // Out of the sea and out of perched lakes.
    const float min_ground = queries.water_level(x, z) + 1.0f;
    if (h < min_ground)
        return false;
    for (const auto& [dx, dz] : {std::pair{kSlopeProbe, 0.f},
                                 {-kSlopeProbe, 0.f},
                                 {0.f, kSlopeProbe},
                                 {0.f, -kSlopeProbe}}) {
        if (std::abs(queries.terrain_height(x + dx, z + dz) - h) > kSlopeMax)
            return false;
    }
    if (Roofed(queries, x, h, z))
        return false;
    const auto ground = PropGround(queries, x, h, z);
    if (!ground || *ground < min_ground)
        return false;
    const float base_scale = 0.8f + site.draw() * 1.4f;
    out.yaw = site.draw() * kTau;
    out.rotation = glm::angleAxis(out.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    // A stand reads as grown: saplings to mature trees of different stock.
    const float maturity = 0.5f + 0.5f * site.draw();
    const float stock = 0.826f + 0.378f * site.draw();
    out.scale = glm::vec3(base_scale * maturity * stock);
    out.position = {x, *ground, z};
    return true;
}

bool PlaceBush(ScatterSite& site,
               std::span<const std::string> biome_names,
               const ScatterQueries& queries,
               PlantSite& out) {
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    out.part_roll = site.draw();
    const float cover = std::min(1.0f, queries.vegetation_density(x, z) * 1.8f);
    if (roll >= cover)
        return false;
    const float h = queries.terrain_height(x, z);
    const float min_ground = queries.water_level(x, z) + 0.5f;
    if (h <= min_ground)
        return false;
    const float slope = GradientSlope(queries, x, z);
    // Undergrowth thins out on slopes and leaves the steep ground to the rocks.
    if (slope > 0.85f || roll >= cover * (1.0f - std::min(slope, 0.7f) * 0.85f))
        return false;
    const auto ground = PropGround(queries, x, h, z);
    if (!ground || *ground <= min_ground)
        return false;
    float s = 1.1f + site.draw() * 1.6f;
    if (site.draw() > 0.95f)
        s *= 1.9f; // rare large bush
    out.biome = BiomeAt(biome_names, queries, x, z);
    out.scale = glm::vec3(s, s * (0.7f + 0.4f * site.draw()), s);
    out.yaw = site.draw() * kTau;
    out.rotation = glm::angleAxis(out.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    out.settle = 0.12f * s;
    out.position = {x, *ground - out.settle, z};
    return true;
}

// Calls visit(site) for each site of the cell, placed on the ground plane only.
template<typename Visit>
void ForEachSite(PlantLayer layer,
                 std::uint64_t seed,
                 std::int32_t cell_x,
                 std::int32_t cell_z,
                 const Visit& visit) {
    const int per_axis = layer == PlantLayer::Tree ? kTreeSitesPerAxis : kBushSitesPerAxis;
    const float pitch = kScatterCellSize / static_cast<float>(per_axis);
    const float left = static_cast<float>(cell_x) * kScatterCellSize;
    const float back = static_cast<float>(cell_z) * kScatterCellSize;
    const std::uint64_t key =
        ScatterKey(seed, cell_x, cell_z, layer == PlantLayer::Tree ? kTreeSalt : kBushSalt);
    std::uint64_t index = 0;
    for (int row = 0; row < per_axis; ++row) {
        for (int column = 0; column < per_axis; ++column, ++index) {
            ScatterSite site;
            site.rng = ScatterMix(key ^ ScatterMix(index));
            const std::uint64_t rank = site.rng;
            // The draws are below 1, so a site never leaves its cell.
            site.x = left + (static_cast<float>(column) + site.draw()) * pitch;
            site.z = back + (static_cast<float>(row) + site.draw()) * pitch;
            visit(site, rank);
        }
    }
}

} // namespace

PlantSiteRules WorldPlantRules(const Systems::SHIELD_WorldSystem& world) {
    const auto spawn = TerrainSpawn(world);
    PlantSiteRules rules;
    rules.spawn = {spawn.x, spawn.z};
    rules.landmarks = world.landmarks();
    return rules;
}

float ScatterTreeCover(const std::string& biome, float vegetation) {
    if (const auto* cover = FindCover(biome))
        return cover->trees;
    // Woodland, the densest shipped biome, has 0.84 ground cover. The shipped
    // treeless biomes have 0.1 or less.
    return vegetation <= 0.1f ? 0.0f : std::min(1.0f, vegetation / 0.84f);
}

std::vector<PlantSite> PlantSites(PlantLayer layer,
                                  std::uint64_t seed,
                                  std::span<const std::string> biome_names,
                                  const PlantSiteRules& rules,
                                  const ScatterQueries& queries,
                                  std::int32_t cell_x,
                                  std::int32_t cell_z) {
    const auto scope = queries.read_scope ? queries.read_scope() : nullptr;
    std::vector<PlantSite> out;
    ForEachSite(layer, seed, cell_x, cell_z, [&](ScatterSite site, std::uint64_t rank) {
        PlantSite plant;
        plant.rank = rank;
        if (layer == PlantLayer::Tree ? PlaceTree(site, seed, biome_names, rules, queries, plant)
                                      : PlaceBush(site, biome_names, queries, plant))
            out.push_back(plant);
    });
    return out;
}

std::uint64_t PlantRankCutoff(std::span<const std::uint64_t> ranks, std::size_t limit) {
    if (ranks.size() <= limit)
        return std::numeric_limits<std::uint64_t>::max();
    std::vector<std::uint64_t> sorted(ranks.begin(), ranks.end());
    std::ranges::nth_element(sorted, sorted.begin() + static_cast<std::ptrdiff_t>(limit));
    return sorted[limit];
}

std::vector<PlantSite> StandingTrees(std::uint64_t seed,
                                     std::span<const std::string> biome_names,
                                     const PlantSiteRules& rules,
                                     const ScatterQueries& queries,
                                     std::int32_t cell_x,
                                     std::int32_t cell_z) {
    // The height of a mesh differs between peers, so every tree counts as tall.
    constexpr double kTall = std::numeric_limits<double>::max();
    auto sites = PlantSites(PlantLayer::Tree, seed, biome_names, rules, queries, cell_x, cell_z);
    std::vector<std::uint64_t> ranks;
    ranks.reserve(sites.size());
    for (const auto& site : sites)
        ranks.push_back(site.rank);
    const std::uint64_t cutoff = PlantRankCutoff(ranks, kMaxTreesPerCell);
    std::erase_if(sites, [&](const PlantSite& site) {
        return site.rank >= cutoff ||
               (rules.landmarks &&
                !rules.landmarks->allows({site.position.x, site.position.z}, kTall, site.rank));
    });
    return sites;
}

std::optional<PlantSite> NearestWildTree(std::uint64_t seed,
                                         std::span<const std::string> biome_names,
                                         const PlantSiteRules& rules,
                                         const ScatterQueries& queries,
                                         const glm::vec3& at,
                                         float reach) {
    if (!std::isfinite(at.x) || !std::isfinite(at.z) || !(reach > 0.0f))
        return std::nullopt;
    const auto cell = [](float v) {
        return static_cast<std::int32_t>(std::floor(v / kScatterCellSize));
    };
    std::optional<PlantSite> best;
    float best_distance = reach * reach;
    for (std::int32_t cz = cell(at.z - reach); cz <= cell(at.z + reach); ++cz) {
        for (std::int32_t cx = cell(at.x - reach); cx <= cell(at.x + reach); ++cx) {
            // Sampling the ground of a whole cell is only worth it with a site in reach.
            bool close = false;
            ForEachSite(
                PlantLayer::Tree, seed, cx, cz, [&](const ScatterSite& site, std::uint64_t) {
                    const float dx = site.x - at.x, dz = site.z - at.z;
                    close = close || dx * dx + dz * dz <= best_distance;
                });
            if (!close)
                continue;
            for (const auto& site : StandingTrees(seed, biome_names, rules, queries, cx, cz)) {
                const float dx = site.position.x - at.x, dz = site.position.z - at.z;
                const float distance = dx * dx + dz * dz;
                if (distance > best_distance ||
                    (best && distance == best_distance && site.rank >= best->rank))
                    continue;
                best = site;
                best_distance = distance;
            }
        }
    }
    return best;
}

} // namespace Luminumbra::World
