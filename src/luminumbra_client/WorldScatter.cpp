#include "WorldScatter.h"

#include "rendering/ImpostorCoverage.h"
#include "rendering/LandmarkVolumes.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::Client {

namespace {

using World::GradientSlope;
using World::PropGround;
using World::ScatterKey;
using World::ScatterMix;
using World::ScatterUnit;

constexpr float kTau = 6.2831853f;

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

} // namespace

const ScatterLayerRule& ScatterRule(ScatterLayer layer) {
    static constexpr std::array<ScatterLayerRule, kScatterLayerCount> kRules{{
        {10, 80, 1150.0f},
        {World::kRockSitesPerAxis, World::kRockSitesPerAxis * World::kRockSitesPerAxis, 900.0f},
        {16, 200, 850.0f},
        // Too small to matter further out. The site lattice belongs to the ecotope rules.
        {0, 240, 160.0f},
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

std::vector<ScatterPlacement> WorldScatter::rocks(ScatterCell cell) const {
    std::vector<ScatterPlacement> out;
    for (const auto& site : World::RockSites(
             m_params.seed, m_params.biome_names, m_params.rock_rules, m_queries, cell.x, cell.z)) {
        ScatterPlacement placement{.position = site.position,
                                   .scale = site.scale,
                                   .rotation = site.rotation,
                                   .settle = site.settle,
                                   .surface = site.surface};
        if (!choose_part(ScatterLayer::Rock, site.biome, site.part_roll, placement.part))
            continue;
        const bool solid =
            m_params.solid_rocks && World::ChooseRock(site.surface, *m_params.solid_rocks);
        if (solid || landmark_allows(placement, site.rank))
            out.push_back(placement);
    }
    return out;
}

std::vector<ScatterPlacement> WorldScatter::dressing(ScatterCell cell) const {
    if (!m_params.dressing)
        return {};
    auto out = m_params.dressing(cell, m_queries);
    const std::uint64_t key = ScatterKey(m_params.seed, cell.x, cell.z, 0x100ull + 3);
    std::uint64_t index = 0;
    std::erase_if(out, [&](const ScatterPlacement& placement) {
        return !landmark_allows(placement, ScatterMix(key ^ ScatterMix(index++)));
    });
    return out;
}

std::vector<ScatterPlacement> WorldScatter::cell(ScatterCell cell) const {
    std::vector<ScatterPlacement> out;
    if (m_layer_parts.at(static_cast<std::size_t>(cell.layer)).empty())
        return out;
    if (cell.layer == ScatterLayer::Rock)
        return rocks(cell);
    if (cell.layer == ScatterLayer::Dressing)
        return dressing(cell);
    const auto scope = m_queries.read_scope ? m_queries.read_scope() : nullptr;
    const auto& rule = ScatterRule(cell.layer);
    const float pitch = kScatterCellSize / static_cast<float>(rule.sites_per_axis);
    const float left = static_cast<float>(cell.x) * kScatterCellSize;
    const float back = static_cast<float>(cell.z) * kScatterCellSize;
    const std::uint64_t key = ScatterKey(
        m_params.seed, cell.x, cell.z, 0x100ull + static_cast<std::uint64_t>(cell.layer));
    std::vector<std::uint64_t> rank;
    std::uint64_t index = 0;
    for (int row = 0; row < rule.sites_per_axis; ++row) {
        for (int column = 0; column < rule.sites_per_axis; ++column, ++index) {
            Site site;
            site.rng = ScatterMix(key ^ ScatterMix(index));
            const std::uint64_t site_rank = site.rng;
            // The draws are below 1, so a site never leaves its cell.
            site.x = left + (static_cast<float>(column) + site.draw()) * pitch;
            site.z = back + (static_cast<float>(row) + site.draw()) * pitch;
            ScatterPlacement placement;
            const bool kept = cell.layer == ScatterLayer::Tree ? place_tree(site, placement)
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
