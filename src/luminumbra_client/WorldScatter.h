#pragma once

// Trees, rocks and bushes for any part of the world, one cell at a time.
//
// WorldScatter::cell() is a pure function of the world seed and the cell. Every
// site draws from a stream keyed by (seed, cell, layer, site), so a cell gives the
// same result on every visit, by any route, and no layer can move another one.
// Nothing here touches GL or the registry, so jobs may compute cells in parallel.
// WorldScatterStreamer decides which cells exist and owns their entities.
//
// To add content, append a ScatterPart: what to draw, and where it belongs.
//
// The results are client decoration. They never feed world_hash, saves or the
// simulation. Where rocks stand comes from World::RockSites, which every peer shares.

#include "luminumbra_common/world/PlantSites.h"
#include "luminumbra_common/world/RockField.h"
#include "luminumbra_common/world/RockSites.h"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace Luminumbra::Client {

enum class ScatterLayer : std::uint8_t {
    Tree,
    Rock,
    Bush,
    Dressing, // stones, low shrubs and small scenes by habitat (GroundDressing)
};
inline constexpr std::size_t kScatterLayerCount = 4;

using World::kScatterCellSize;
using World::ScatterBiomeNames;
using World::ScatterQueries;
using World::ScatterRockCover;
using World::ScatterWorldQueries;

// Fixed limits of one layer. A cell holds sites_per_axis squared candidate sites
// and never more than max_per_cell placements.
struct ScatterLayerRule {
    int sites_per_axis;
    int max_per_cell;
    float reach_m; // a cell is wanted while its nearest point is this close
};
const ScatterLayerRule& ScatterRule(ScatterLayer layer);

struct ScatterCell {
    ScatterLayer layer = ScatterLayer::Tree;
    std::int32_t x = 0; // floor(world x / kScatterCellSize)
    std::int32_t z = 0;
    auto operator<=>(const ScatterCell&) const = default;
};

// One static mesh. A part with several (trunk, branches, leaves) draws them all
// at the same transform.
struct ScatterMesh {
    std::string key;
    std::uint32_t material = 0;
};

// One species or prop that a layer can place.
struct ScatterPart {
    ScatterLayer layer = ScatterLayer::Tree;
    std::vector<ScatterMesh> meshes{};
    // Highest local Y before scale, for landmark protection. Zero means unknown,
    // which counts as tall. Trees always count as tall (World::StandingTrees).
    float top_m = 0;
    // Relative weight against the other parts of the layer, by biome name. Empty
    // means weight 1 in every biome. A biome that is not listed has weight 0.
    std::vector<std::pair<std::string, float>> biome_weights{};
};

struct ScatterPlacement {
    glm::vec3 position{0.0f}; // already settled into the ground
    glm::vec3 scale{1.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    std::uint32_t part = 0; // index into ScatterParams::parts
    float settle = 0;       // how far below the ground surface position.y lies
    // Rocks only: the ground point that World::RockSites gives every peer. A kit rock
    // stands on it, drawn and solid.
    glm::vec3 surface{0.0f};
};

struct ScatterParams {
    std::uint64_t seed = 0;
    std::vector<ScatterPart> parts;
    // Biome names by id. Empty means the world has no biomes, and trees then use
    // their full density everywhere.
    std::vector<std::string> biome_names{};
    // No tree stands this close to the spawn anchor, so a new player never starts
    // inside a crown. Zero turns it off.
    // World::WorldPlantRules says where that is, or a tree could be tended where none is drawn.
    glm::vec2 spawn_anchor{0.0f};
    float spawn_clear_radius_m = 16.0f;
    // The clearing stretches this far toward +Z, so the raised view over the spawn
    // grove (TimelapseVista::GroveFraming) does not stand inside a crown either.
    float spawn_clear_overlook_m = 20.0f;
    std::shared_ptr<const World::LandmarkVolumes> landmarks{};
    // Collision shapes of the installed kit rocks. A rock that they make solid is drawn
    // whatever the landmark rules of this client say.
    World::RockShapes solid_rocks{};
    // Must equal the rules of the world's rock field (World::WorldRockRules).
    World::RockSiteRules rock_rules{};
    // The placements of a dressing cell. Pure and thread-safe. Empty means none.
    std::function<std::vector<ScatterPlacement>(ScatterCell, const ScatterQueries&)> dressing{};
};

// Share of the full tree density that a biome carries: 1 in woodland, 0 where no
// trees belong. A biome this table does not know follows its ground cover.
using World::ScatterTreeCover;

// One tree part for each named canopy, or one for the shared tree keys when none is
// named. The parts have equal weight and one height, so their number changes neither
// where trees stand nor how many there are.
std::vector<ScatterPart> ScatterTreeParts(std::span<const std::string> canopies, float top_m);

// Seed, biomes, spawn and landmarks as the simulation of `world` uses them. No parts yet.
ScatterParams ScatterWorldParams(const Systems::SHIELD_WorldSystem& world);

class WorldScatter {
public:
    WorldScatter(ScatterParams params, ScatterQueries queries);

    // The placements of one cell in site order. Thread-safe.
    std::vector<ScatterPlacement> cell(ScatterCell cell) const;

    const std::vector<ScatterPart>& parts() const {
        return m_params.parts;
    }
    // Most meshes in one part of the layer; 0 when the layer has no parts.
    std::size_t meshes_per_placement(ScatterLayer layer) const;

private:
    std::vector<ScatterPlacement> rocks(ScatterCell cell) const;
    std::vector<ScatterPlacement> dressing(ScatterCell cell) const;
    std::vector<ScatterPlacement> trees(ScatterCell cell) const;
    // Weighted choice among the layer's parts, or false when none grows here.
    bool choose_part(ScatterLayer layer, std::size_t biome, float roll, std::uint32_t& part) const;
    bool landmark_allows(const ScatterPlacement& placement, std::uint64_t site) const;

    ScatterParams m_params;
    ScatterQueries m_queries;
    std::array<std::vector<std::uint32_t>, kScatterLayerCount> m_layer_parts;
    // Per biome slot, one weight per part. The last slot is "no biome".
    std::vector<std::vector<float>> m_weights;
};

// Cells of the layer whose nearest point lies within reach of the focus, nearest
// first. Ties are broken by cell so the order never depends on history.
std::vector<ScatterCell> ScatterCellsInReach(ScatterLayer layer, glm::vec2 focus, float reach_m);
float ScatterCellDistance(ScatterCell cell, glm::vec2 focus);

} // namespace Luminumbra::Client
