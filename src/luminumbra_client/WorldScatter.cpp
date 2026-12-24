#include "WorldScatter.h"

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include "rendering/ImpostorCoverage.h"
#include "rendering/LandmarkVolumes.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <shared_mutex>

namespace Luminumbra::Client {

namespace {

constexpr float kTau = 6.2831853f;

std::uint64_t Mix(std::uint64_t z) {
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

std::uint64_t Key(std::uint64_t seed, std::int32_t x, std::int32_t z, std::uint64_t salt) {
    std::uint64_t key = Mix(seed ^ salt);
    key = Mix(key ^ static_cast<std::uint32_t>(x));
    return Mix(key ^ static_cast<std::uint32_t>(z));
}

float Unit(std::uint64_t bits) {
    return static_cast<float>(static_cast<double>(bits >> 11) * (1.0 / 9007199254740992.0));
}

// Smooth value noise in 0..1. Groves run across cell edges because the lattice
// belongs to the world and not to a cell.
float Grove(std::uint64_t seed, float x, float z) {
    constexpr float kGroveSize = 96.0f;
    constexpr std::uint64_t kGroveSalt = 0x67726F7665ull;
    const float gx = x / kGroveSize, gz = z / kGroveSize;
    const float x0 = std::floor(gx), z0 = std::floor(gz);
    const auto node = [&](int dx, int dz) {
        return Unit(Key(seed,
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

// The heightmap ignores the cave SDF, so a column can sit under a cavern roof.
bool Roofed(const ScatterQueries& queries, float x, float h, float z) {
    for (float up = 1.0f; up <= 6.0f; up += 1.0f) {
        if (queries.density_at(x, h + up, z) < 0.0f)
            return true;
    }
    return false;
}

float GradientSlope(const ScatterQueries& queries, float x, float z) {
    constexpr float kProbe = 3.0f;
    const float sx = queries.terrain_height(x + kProbe, z) - queries.terrain_height(x - kProbe, z);
    const float sz = queries.terrain_height(x, z + kProbe) - queries.terrain_height(x, z - kProbe);
    return std::sqrt(sx * sx + sz * sz) / kProbe;
}

struct BiomeCover {
    const char* name;
    float trees;
    float rocks;
};
constexpr auto kBiomeCover = std::to_array<BiomeCover>({
    {"woodland", 1.0f, 1.0f},
    {"wetland", 0.45f, 0.5f},
    {"highlands", 0.35f, 1.0f},
    {"plains", 0.35f, 1.0f},
    {"strand", 0.08f, 1.0f},
    {"alpine", 0.0f, 1.5f},
    {"tundra", 0.0f, 1.3f},
    {"desert", 0.0f, 1.2f},
    {"badlands", 0.0f, 1.5f},
});

const BiomeCover* FindCover(const std::string& biome) {
    const auto it =
        std::ranges::find_if(kBiomeCover, [&](const BiomeCover& c) { return biome == c.name; });
    return it == kBiomeCover.end() ? nullptr : &*it;
}

} // namespace

const ScatterLayerRule& ScatterRule(ScatterLayer layer) {
    static constexpr std::array<ScatterLayerRule, kScatterLayerCount> kRules{{
        {10, 80, 1150.0f},
        {7, 49, 900.0f},
        {16, 200, 850.0f},
    }};
    return kRules.at(static_cast<std::size_t>(layer));
}

float ScatterTreeCover(const std::string& biome, float vegetation) {
    if (const auto* cover = FindCover(biome))
        return cover->trees;
    // Woodland, the densest shipped biome, has 0.84 ground cover. The shipped
    // treeless biomes have 0.1 or less.
    return vegetation <= 0.1f ? 0.0f : std::min(1.0f, vegetation / 0.84f);
}

float ScatterRockCover(const std::string& biome) {
    const auto* cover = FindCover(biome);
    return cover ? cover->rocks : 1.0f;
}

struct WorldScatter::Site {
    float x = 0;
    float z = 0;
    std::uint64_t rng = 0;

    float draw() {
        rng += 0x9E3779B97F4A7C15ull;
        return Unit(Mix(rng));
    }
};

std::vector<ScatterPart> ScatterTreeParts(std::span<const std::string> canopies, float top_m) {
    constexpr std::uint32_t kBark = 2;
    constexpr std::uint32_t kLeaf = 3;
    std::vector<ScatterPart> parts;
    const auto add = [&](const std::string& prefix) {
        parts.push_back({.layer = ScatterLayer::Tree,
                         .meshes = {{prefix + "trunk.lmesh", kBark},
                                    {prefix + "branches.lmesh", kBark},
                                    {prefix + "leaves.lmesh", kLeaf}},
                         .top_m = top_m});
    };
    for (const auto& canopy : canopies)
        add(Rendering::CanopyVariantPrefix(canopy));
    if (parts.empty())
        add(Rendering::TreeMeshPrefix());
    return parts;
}

WorldScatter::WorldScatter(ScatterParams params, ScatterQueries queries)
    : m_params(std::move(params))
    , m_queries(std::move(queries)) {
    const auto& parts = m_params.parts;
    for (std::uint32_t i = 0; i < parts.size(); ++i)
        m_layer_parts.at(static_cast<std::size_t>(parts[i].layer)).push_back(i);
    const std::size_t biomes = m_params.biome_names.size();
    m_weights.assign(biomes + 1, std::vector<float>(parts.size(), 1.0f));
    for (std::size_t biome = 0; biome < biomes; ++biome) {
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& weights = parts[i].biome_weights;
            if (weights.empty())
                continue;
            const auto it = std::ranges::find_if(weights, [&](const auto& entry) {
                return entry.first == m_params.biome_names[biome];
            });
            m_weights[biome][i] = it == weights.end() ? 0.0f : std::max(0.0f, it->second);
        }
    }
}

std::size_t WorldScatter::meshes_per_placement(ScatterLayer layer) const {
    std::size_t most = 0;
    for (const auto part : m_layer_parts.at(static_cast<std::size_t>(layer)))
        most = std::max(most, m_params.parts[part].meshes.size());
    return most;
}

std::size_t WorldScatter::biome_at(float x, float z) const {
    const std::size_t none = m_params.biome_names.size();
    return none == 0 || !m_queries.biome_id ? none
                                            : std::min<std::size_t>(m_queries.biome_id(x, z), none);
}

bool WorldScatter::choose_part(ScatterLayer layer,
                               std::size_t biome,
                               float roll,
                               std::uint32_t& part) const {
    const auto& candidates = m_layer_parts.at(static_cast<std::size_t>(layer));
    const auto& weights = m_weights[biome];
    float total = 0;
    for (const auto i : candidates)
        total += weights[i];
    float target = roll * total;
    bool found = false;
    for (const auto i : candidates) {
        if (weights[i] <= 0)
            continue;
        part = i;
        found = true;
        target -= weights[i];
        if (target < 0)
            break;
    }
    return found;
}

bool WorldScatter::landmark_allows(const ScatterPlacement& placement, std::uint64_t site) const {
    if (!m_params.landmarks)
        return true;
    const float top = m_params.parts[placement.part].top_m;
    const float height = top > 0 && std::isfinite(top)
                             ? std::max(0.f, top * placement.scale.y - placement.settle)
                             : std::numeric_limits<float>::max();
    return m_params.landmarks->allows({placement.position.x, placement.position.z}, height, site);
}

bool WorldScatter::place_tree(Site& site, ScatterPlacement& out) const {
    constexpr float kGroveBase = 0.22f;
    constexpr float kGroveGain = 0.62f;
    constexpr float kSlopeProbe = 4.0f;
    constexpr float kSlopeMax = 5.5f;
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    const float part_roll = site.draw();
    const float full = kGroveBase + kGroveGain * Grove(m_params.seed, x, z);
    if (roll > full)
        return false;
    const std::size_t biome = biome_at(x, z);
    if (biome < m_params.biome_names.size()) {
        const auto& name = m_params.biome_names[biome];
        const float cover =
            ScatterTreeCover(name, FindCover(name) ? 0.0f : m_queries.vegetation_density(x, z));
        if (cover <= 0 || roll > full * cover)
            return false;
    }
    if (!choose_part(ScatterLayer::Tree, biome, part_roll, out.part))
        return false;
    glm::vec2 from_spawn = glm::vec2(x, z) - m_params.spawn_anchor;
    from_spawn.y -= std::clamp(from_spawn.y, 0.0f, std::max(m_params.spawn_clear_overlook_m, 0.0f));
    const float clear = m_params.spawn_clear_radius_m;
    if (glm::dot(from_spawn, from_spawn) < clear * clear)
        return false;
    const float h = m_queries.terrain_height(x, z);
    // Out of the sea and out of perched lakes.
    const float min_ground = m_queries.water_level(x, z) + 1.0f;
    if (h < min_ground)
        return false;
    for (const auto& [dx, dz] : {std::pair{kSlopeProbe, 0.f},
                                 {-kSlopeProbe, 0.f},
                                 {0.f, kSlopeProbe},
                                 {0.f, -kSlopeProbe}}) {
        if (std::abs(m_queries.terrain_height(x + dx, z + dz) - h) > kSlopeMax)
            return false;
    }
    if (Roofed(m_queries, x, h, z))
        return false;
    const auto ground = PropGround(m_queries, x, h, z);
    if (!ground || *ground < min_ground)
        return false;
    const float base_scale = 0.8f + site.draw() * 1.4f;
    out.rotation = glm::angleAxis(site.draw() * kTau, glm::vec3(0.0f, 1.0f, 0.0f));
    // A stand reads as grown: saplings to mature trees of different stock.
    const float maturity = 0.5f + 0.5f * site.draw();
    const float stock = 0.826f + 0.378f * site.draw();
    out.scale = glm::vec3(base_scale * maturity * stock);
    out.position = {x, *ground, z};
    return true;
}

bool WorldScatter::place_rock(Site& site, ScatterPlacement& out) const {
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    const float part_roll = site.draw();
    const std::size_t biome = biome_at(x, z);
    const float cover =
        biome < m_params.biome_names.size() ? ScatterRockCover(m_params.biome_names[biome]) : 1.0f;
    constexpr float kFlat = 0.05f, kSlopeGain = 0.7f;
    if (roll >= (kFlat + kSlopeGain) * cover ||
        !choose_part(ScatterLayer::Rock, biome, part_roll, out.part))
        return false;
    const float h = m_queries.terrain_height(x, z);
    const float min_ground = m_queries.water_level(x, z) + 0.3f;
    if (h <= min_ground)
        return false;
    // A few boulders on flats, many more on scree.
    const float slope = GradientSlope(m_queries, x, z);
    if (roll >= (kFlat + std::min(slope * 0.9f, kSlopeGain)) * cover)
        return false;
    const auto ground = PropGround(m_queries, x, h, z);
    if (!ground || *ground <= min_ground)
        return false;
    float s = 0.8f + site.draw() * 2.2f;
    if (site.draw() > 0.93f)
        s *= 2.6f; // rare sentinel boulders
    out.scale = glm::vec3(s, s * (0.7f + 0.5f * site.draw()), s);
    out.rotation = glm::angleAxis(site.draw() * kTau, glm::vec3(0.0f, 1.0f, 0.0f));
    out.settle = 0.35f * s;
    out.position = {x, *ground - out.settle, z};
    return true;
}

bool WorldScatter::place_bush(Site& site, ScatterPlacement& out) const {
    const float x = site.x, z = site.z;
    const float roll = site.draw();
    const float part_roll = site.draw();
    const float cover = std::min(1.0f, m_queries.vegetation_density(x, z) * 1.8f);
    if (roll >= cover)
        return false;
    const float h = m_queries.terrain_height(x, z);
    const float min_ground = m_queries.water_level(x, z) + 0.5f;
    if (h <= min_ground)
        return false;
    const float slope = GradientSlope(m_queries, x, z);
    // Undergrowth thins out on slopes and leaves the steep ground to the rocks.
    if (slope > 0.85f || roll >= cover * (1.0f - std::min(slope, 0.7f) * 0.85f) ||
        !choose_part(ScatterLayer::Bush, biome_at(x, z), part_roll, out.part))
        return false;
    const auto ground = PropGround(m_queries, x, h, z);
    if (!ground || *ground <= min_ground)
        return false;
    float s = 1.1f + site.draw() * 1.6f;
    if (site.draw() > 0.95f)
        s *= 1.9f; // rare large bush
    out.scale = glm::vec3(s, s * (0.7f + 0.4f * site.draw()), s);
    out.rotation = glm::angleAxis(site.draw() * kTau, glm::vec3(0.0f, 1.0f, 0.0f));
    out.settle = 0.12f * s;
    out.position = {x, *ground - out.settle, z};
    return true;
}

std::vector<ScatterPlacement> WorldScatter::cell(ScatterCell cell) const {
    std::vector<ScatterPlacement> out;
    if (m_layer_parts.at(static_cast<std::size_t>(cell.layer)).empty())
        return out;
    const auto scope = m_queries.read_scope ? m_queries.read_scope() : nullptr;
    const auto& rule = ScatterRule(cell.layer);
    const float pitch = kScatterCellSize / static_cast<float>(rule.sites_per_axis);
    const float left = static_cast<float>(cell.x) * kScatterCellSize;
    const float back = static_cast<float>(cell.z) * kScatterCellSize;
    const std::uint64_t key =
        Key(m_params.seed, cell.x, cell.z, 0x100ull + static_cast<std::uint64_t>(cell.layer));
    std::vector<std::uint64_t> rank;
    std::uint64_t index = 0;
    for (int row = 0; row < rule.sites_per_axis; ++row) {
        for (int column = 0; column < rule.sites_per_axis; ++column, ++index) {
            Site site;
            site.rng = Mix(key ^ Mix(index));
            const std::uint64_t site_rank = site.rng;
            // The draws are below 1, so a site never leaves its cell.
            site.x = left + (static_cast<float>(column) + site.draw()) * pitch;
            site.z = back + (static_cast<float>(row) + site.draw()) * pitch;
            ScatterPlacement placement;
            const bool kept = cell.layer == ScatterLayer::Tree   ? place_tree(site, placement)
                              : cell.layer == ScatterLayer::Rock ? place_rock(site, placement)
                                                                 : place_bush(site, placement);
            if (kept) {
                out.push_back(placement);
                rank.push_back(site_rank);
            }
        }
    }
    // Thin a full cell evenly. Dropping the tail would leave a bare strip along one edge.
    const auto limit = static_cast<std::size_t>(rule.max_per_cell);
    std::uint64_t cutoff = std::numeric_limits<std::uint64_t>::max();
    if (out.size() > limit) {
        auto sorted = rank;
        std::ranges::nth_element(sorted, sorted.begin() + static_cast<std::ptrdiff_t>(limit));
        cutoff = sorted[limit];
    }
    // Landmarks come last, so protecting one never brings other plants into the cell.
    std::vector<ScatterPlacement> kept;
    kept.reserve(std::min(limit, out.size()));
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (rank[i] < cutoff && landmark_allows(out[i], rank[i]))
            kept.push_back(out[i]);
    }
    return kept;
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

float ScatterCellDistance(ScatterCell cell, glm::vec2 focus) {
    const glm::vec2 low = glm::vec2(cell.x, cell.z) * kScatterCellSize;
    const glm::vec2 nearest = glm::clamp(focus, low, low + kScatterCellSize);
    return glm::distance(focus, nearest);
}

std::vector<ScatterCell> ScatterCellsInReach(ScatterLayer layer, glm::vec2 focus, float reach_m) {
    const auto index = [](float v) {
        return static_cast<std::int32_t>(std::floor(v / kScatterCellSize));
    };
    std::vector<std::pair<float, ScatterCell>> found;
    for (std::int32_t z = index(focus.y - reach_m); z <= index(focus.y + reach_m); ++z) {
        for (std::int32_t x = index(focus.x - reach_m); x <= index(focus.x + reach_m); ++x) {
            const ScatterCell cell{layer, x, z};
            const float distance = ScatterCellDistance(cell, focus);
            if (distance <= reach_m)
                found.emplace_back(distance, cell);
        }
    }
    std::ranges::sort(found);
    std::vector<ScatterCell> out;
    out.reserve(found.size());
    for (const auto& entry : found)
        out.push_back(entry.second);
    return out;
}

} // namespace Luminumbra::Client
