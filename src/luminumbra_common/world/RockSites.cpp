#include "RockSites.h"

#include "../core/InstalledPacks.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <shared_mutex>
#include <utility>

namespace Luminumbra::World {
namespace {

constexpr float kTau = 6.2831853f;
// The first players stand up to 16 m from the spawn, and a rock is several metres wide.
constexpr float kSpawnClearRadius = 24.0f;
// Names the rock layer in the scatter's random streams.
constexpr std::uint64_t kRockSalt = 0x101;

struct RockCover {
    const char* biome;
    float rocks;
};
// Every other biome has 1.
constexpr auto kRockCover = std::to_array<RockCover>({
    {"wetland", 0.5f},
    {"alpine", 1.5f},
    {"tundra", 1.3f},
    {"desert", 1.2f},
    {"badlands", 1.5f},
});

bool PlaceRock(ScatterSite& site,
               std::span<const std::string> biome_names,
               const ScatterQueries& queries,
               RockSite& out) {
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    out.part_roll = site.draw();
    const std::size_t none = biome_names.size();
    out.biome =
        none == 0 || !queries.biome_id ? none : std::min<std::size_t>(queries.biome_id(x, z), none);
    const float cover = out.biome < none ? ScatterRockCover(biome_names[out.biome]) : 1.0f;
    constexpr float kFlat = 0.05f, kSlopeGain = 0.7f;
    if (roll >= (kFlat + kSlopeGain) * cover)
        return false;
    const float h = queries.terrain_height(x, z);
    const float min_ground = queries.water_level(x, z) + 0.3f;
    if (h <= min_ground)
        return false;
    // A few boulders on flats, many more on scree.
    const float slope = GradientSlope(queries, x, z);
    if (roll >= (kFlat + std::min(slope * 0.9f, kSlopeGain)) * cover)
        return false;
    const auto ground = PropGround(queries, x, h, z);
    if (!ground || *ground <= min_ground)
        return false;
    float s = 0.8f + site.draw() * 2.2f;
    if (site.draw() > 0.93f)
        s *= 2.6f; // rare sentinel boulders
    out.scale = glm::vec3(s, s * (0.7f + 0.5f * site.draw()), s);
    out.yaw = site.draw() * kTau;
    out.rotation = glm::angleAxis(out.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    out.settle = 0.35f * s;
    out.position = {x, *ground - out.settle, z};
    out.surface = {x, *ground, z};
    return true;
}

} // namespace

std::uint64_t ScatterMix(std::uint64_t z) {
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

std::uint64_t ScatterKey(std::uint64_t seed, std::int32_t x, std::int32_t z, std::uint64_t salt) {
    std::uint64_t key = ScatterMix(seed ^ salt);
    key = ScatterMix(key ^ static_cast<std::uint32_t>(x));
    return ScatterMix(key ^ static_cast<std::uint32_t>(z));
}

float ScatterUnit(std::uint64_t bits) {
    return static_cast<float>(static_cast<double>(bits >> 11) * (1.0 / 9007199254740992.0));
}

// Probe the two one-metre cells around the heightmap estimate. As in
// SimulationTerrain::first_surface, interpolate the four SDF nodes in X then
// Z on each plane before solving the vertical zero crossing. A shaft without
// nearby support is an opening, not a site for a tree on the cave floor.
std::optional<float> PropGround(const ScatterQueries& queries, float x, float h, float z) {
    const float x0 = std::floor(x), z0 = std::floor(z);
    if (queries.structure_in_cell &&
        queries.structure_in_cell(static_cast<int>(x0), static_cast<int>(z0)))
        return std::nullopt;
    const auto plane = [&](float y) {
        const auto row = [&](float wz) {
            return std::lerp(
                queries.density_at(x0, y, wz), queries.density_at(x0 + 1, y, wz), x - x0);
        };
        return std::lerp(row(z0), row(z0 + 1), z - z0);
    };
    float y = std::floor(h) + 1;
    float above = plane(y);
    for (int cell = 0; cell < 2 && above >= 0; ++cell) {
        y -= 1;
        const float below = plane(y);
        if (below <= 0 && above > below)
            return y - below / (above - below);
        above = below;
    }
    return std::nullopt;
}

float GradientSlope(const ScatterQueries& queries, float x, float z) {
    constexpr float kProbe = 3.0f;
    const float sx = queries.terrain_height(x + kProbe, z) - queries.terrain_height(x - kProbe, z);
    const float sz = queries.terrain_height(x, z + kProbe) - queries.terrain_height(x, z - kProbe);
    return std::sqrt(sx * sx + sz * sz) / kProbe;
}

float ScatterRockCover(const std::string& biome) {
    const auto it =
        std::ranges::find_if(kRockCover, [&](const RockCover& c) { return biome == c.biome; });
    return it == kRockCover.end() ? 1.0f : it->rocks;
}

ScatterQueries ScatterWorldQueries(const Systems::SHIELD_WorldSystem& world) {
    const auto* ws = &world;
    return {
        .terrain_height = [ws](float x, float z) { return ws->GetTerrainHeightAt(x, z); },
        .water_level = [ws](float x, float z) { return ws->WaterLevelAt(x, z); },
        .density_at = [ws](float x, float y, float z) { return ws->get_density_at(Vec3(x, y, z)); },
        .structure_in_cell = [ws](int x, int z) { return ws->StructureOccupiesSurfaceCell(x, z); },
        .vegetation_density =
            [ws](float x, float z) {
                return ws->biomes_enabled() ? ws->BiomeBlendAt(x, z).density : 0.3f;
            },
        .biome_id = [ws](float x, float z) { return ws->BiomeIdAt(x, z); },
        .read_scope = [ws]() -> std::shared_ptr<void> {
            return std::make_shared<std::shared_lock<std::shared_mutex>>(
                ws->acquire_worldgen_sample_scope());
        },
    };
}

std::vector<std::string> ScatterBiomeNames(const Systems::SHIELD_WorldSystem& world) {
    std::vector<std::string> names;
    if (world.biomes_enabled()) {
        for (std::size_t id = 0; id < world.biome_table().size(); ++id)
            names.push_back(world.biome_table().name_for(static_cast<std::uint8_t>(id)));
    }
    return names;
}

RockSiteRules WorldRockRules(const Systems::SHIELD_WorldSystem& world, const RockShapes& shapes) {
    if (!shapes || shapes->empty())
        return {};
    const auto spawn = TerrainSpawn(world);
    return {{static_cast<float>(spawn.x), static_cast<float>(spawn.z)}, kSpawnClearRadius};
}

std::vector<RockSite> RockSites(std::uint64_t seed,
                                std::span<const std::string> biome_names,
                                const RockSiteRules& rules,
                                const ScatterQueries& queries,
                                std::int32_t cell_x,
                                std::int32_t cell_z) {
    const auto scope = queries.read_scope ? queries.read_scope() : nullptr;
    constexpr float kPitch = kScatterCellSize / static_cast<float>(kRockSitesPerAxis);
    const float left = static_cast<float>(cell_x) * kScatterCellSize;
    const float back = static_cast<float>(cell_z) * kScatterCellSize;
    const std::uint64_t key = ScatterKey(seed, cell_x, cell_z, kRockSalt);
    std::vector<RockSite> out;
    std::uint64_t index = 0;
    for (int row = 0; row < kRockSitesPerAxis; ++row) {
        for (int column = 0; column < kRockSitesPerAxis; ++column, ++index) {
            ScatterSite site;
            site.rng = ScatterMix(key ^ ScatterMix(index));
            RockSite rock;
            rock.rank = site.rng;
            // The draws are below 1, so a site never leaves its cell.
            site.x = left + (static_cast<float>(column) + site.draw()) * kPitch;
            site.z = back + (static_cast<float>(row) + site.draw()) * kPitch;
            const auto away = glm::vec2(site.x, site.z) - rules.clear_center;
            if (glm::dot(away, away) < rules.clear_radius_m * rules.clear_radius_m)
                continue;
            if (PlaceRock(site, biome_names, queries, rock))
                out.push_back(rock);
        }
    }
    return out;
}

std::function<std::shared_ptr<const RockField>(const Systems::SHIELD_WorldSystem&)>
WorldRockFields(RockShapes shapes) {
    if (!shapes || shapes->empty())
        return {};
    return [shapes = std::move(shapes)](const Systems::SHIELD_WorldSystem& world) {
        struct Scatter {
            std::uint64_t seed = 0;
            std::vector<std::string> biomes;
            RockSiteRules rules;
            ScatterQueries queries;
            std::map<std::pair<int, int>, std::vector<glm::vec3>> cells;
        };
        // Filled at the first query, after the world loaded its biomes and structures.
        auto state = std::make_shared<std::optional<Scatter>>();
        const auto sites = [&world, shapes, state](int column_x, int column_z) {
            if (!*state)
                *state = Scatter{static_cast<std::uint64_t>(world.get_seed()),
                                 ScatterBiomeNames(world),
                                 WorldRockRules(world, shapes),
                                 ScatterWorldQueries(world),
                                 {}};
            auto& scatter = **state;
            constexpr int kColumns = static_cast<int>(kScatterCellSize) / CHUNK_SIZE_X;
            static_assert(kColumns * CHUNK_SIZE_X == static_cast<int>(kScatterCellSize));
            const auto cell_of = [](int column) {
                return column >= 0 ? column / kColumns : -((-column + kColumns - 1) / kColumns);
            };
            const std::pair cell{cell_of(column_x), cell_of(column_z)};
            if (const auto found = scatter.cells.find(cell); found != scatter.cells.end())
                return found->second;
            // The field keeps its columns, so only new neighbouring columns come back here.
            constexpr std::size_t kKeptCells = 64;
            if (scatter.cells.size() >= kKeptCells)
                scatter.cells.clear();
            auto& points = scatter.cells[cell];
            for (const auto& rock : RockSites(scatter.seed,
                                              scatter.biomes,
                                              scatter.rules,
                                              scatter.queries,
                                              cell.first,
                                              cell.second))
                points.push_back(rock.surface);
            return points;
        };
        return std::make_shared<const RockField>(shapes, sites);
    };
}

RockShapes InstalledRockShapes(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> packs;
    for (const auto& pack : Content::InstalledKitPacks(root))
        packs.push_back(pack.directory);
    return LoadRockShapes(packs);
}

} // namespace Luminumbra::World
