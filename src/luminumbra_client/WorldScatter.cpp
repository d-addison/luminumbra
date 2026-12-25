#include "WorldScatter.h"

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/LandmarkVolumes.h"
#include "rendering/ImpostorCoverage.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::Client {

const ScatterLayerRule& ScatterRule(ScatterLayer layer) {
    static constexpr std::array<ScatterLayerRule, kScatterLayerCount> kRules{{
        {World::kTreeSitesPerAxis, World::kMaxTreesPerCell, 1150.0f},
        {World::kRockSitesPerAxis, World::kRockSitesPerAxis * World::kRockSitesPerAxis, 900.0f},
        {World::kBushSitesPerAxis, World::kMaxBushesPerCell, 850.0f},
        // Too small to matter further out. The site lattice belongs to the ecotope rules.
        {0, 240, 160.0f},
    }};
    return kRules.at(static_cast<std::size_t>(layer));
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

ScatterParams ScatterWorldParams(const Systems::SHIELD_WorldSystem& world) {
    const auto rules = World::WorldPlantRules(world);
    ScatterParams params;
    params.seed = static_cast<std::uint64_t>(world.get_seed());
    params.biome_names = ScatterBiomeNames(world);
    params.spawn_anchor = rules.spawn;
    params.spawn_clear_radius_m = rules.clear_radius_m;
    params.spawn_clear_overlook_m = rules.clear_overlook_m;
    params.landmarks = rules.landmarks;
    return params;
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
    const std::uint64_t key = World::ScatterKey(m_params.seed, cell.x, cell.z, 0x100ull + 3);
    std::uint64_t index = 0;
    std::erase_if(out, [&](const ScatterPlacement& placement) {
        return !landmark_allows(placement, World::ScatterMix(key ^ World::ScatterMix(index++)));
    });
    return out;
}

std::vector<ScatterPlacement> WorldScatter::trees(ScatterCell cell) const {
    const World::PlantSiteRules rules{m_params.spawn_anchor,
                                      m_params.spawn_clear_radius_m,
                                      m_params.spawn_clear_overlook_m,
                                      m_params.landmarks};
    std::vector<ScatterPlacement> out;
    for (const auto& site : World::StandingTrees(
             m_params.seed, m_params.biome_names, rules, m_queries, cell.x, cell.z)) {
        ScatterPlacement placement{.position = site.position,
                                   .scale = site.scale,
                                   .rotation = site.rotation,
                                   .settle = site.settle};
        if (choose_part(ScatterLayer::Tree, site.biome, site.part_roll, placement.part))
            out.push_back(placement);
    }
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
    if (cell.layer == ScatterLayer::Tree)
        return trees(cell);
    std::vector<std::uint64_t> rank;
    for (const auto& site : World::PlantSites(World::PlantLayer::Bush,
                                              m_params.seed,
                                              m_params.biome_names,
                                              {},
                                              m_queries,
                                              cell.x,
                                              cell.z)) {
        ScatterPlacement placement{.position = site.position,
                                   .scale = site.scale,
                                   .rotation = site.rotation,
                                   .settle = site.settle};
        if (!choose_part(cell.layer, site.biome, site.part_roll, placement.part))
            continue;
        out.push_back(placement);
        rank.push_back(site.rank);
    }
    const auto limit = static_cast<std::size_t>(ScatterRule(cell.layer).max_per_cell);
    const std::uint64_t cutoff = World::PlantRankCutoff(rank, limit);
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
