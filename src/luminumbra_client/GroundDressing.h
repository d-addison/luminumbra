#pragma once

// The small stones, low shrubs and arranged scenes that lie on the ground near the
// player. data/common/ecotopes says what belongs in each biome, data/common/vignettes how
// a scene is arranged. Only seed, cell and world reads decide, so a host and its visitors
// see the same ground. Nothing here is solid or simulated.

#include "WorldScatter.h"
#include "luminumbra_common/authoring/VariationSet.h"
#include "luminumbra_common/props/Vignette.h"
#include "luminumbra_common/world/DiscoveredPlaces.h"
#include "luminumbra_common/world/Ecotope.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Client {

class GroundDressing {
public:
    struct Part {
        std::uint32_t index = 0; // into ScatterParams::parts
        float sink = 0;          // share of its scale that lies in the ground
    };
    using Parts = std::map<std::string, Part>;
    // Structures that stand in [min, max) metres (world::PlacesInArea).
    using Places = std::function<std::vector<world::DiscoveredPlace>(int, int, int, int)>;

    // `data` is the data/common folder. Throws std::invalid_argument on bad data.
    static GroundDressing Load(const std::filesystem::path& data,
                               const World::BiomeTable& biomes,
                               Parts parts,
                               Places places,
                               const World::WorldgenFileReader& read = World::ReadWorldgenFile);

    // At most ScatterRule(ScatterLayer::Dressing).max_per_cell placements. Thread-safe.
    std::vector<ScatterPlacement>
    cell(std::uint64_t seed, ScatterCell cell, const ScatterQueries& queries) const;

private:
    struct Scene {
        Props::Vignette vignette;
        std::map<std::string, std::array<double, 2>> scale_by_slot;
    };
    struct Ground;

    void arrange(const std::string& scene,
                 std::uint64_t seed,
                 int x,
                 int z,
                 std::uint32_t ordinal_base,
                 Ground& ground) const;

    Parts m_parts;
    Places m_places;
    Authoring::VariationSets m_sets;
    World::EcotopeRules m_rules;
    std::map<std::string, Scene> m_scenes;
};

} // namespace Luminumbra::Client
