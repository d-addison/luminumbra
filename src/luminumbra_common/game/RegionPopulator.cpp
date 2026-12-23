#include "RegionPopulator.h"

#include "../ai/CreatureSpeciesRegistry.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "../world/RegionRng.h"

#include <cmath>
#include <stdexcept>

namespace luminumbra::game {

std::vector<RegionPopulator::Founder>
RegionPopulator::Plan(std::uint64_t seed,
                      Luminumbra::world::RegionKey key,
                      const luminumbra::ai::DistantPolicy& policy,
                      const luminumbra::ai::CreatureSpeciesRegistry& species,
                      const Luminumbra::Systems::SHIELD_WorldSystem& terrain,
                      luminumbra::ai::DistantPopulation& counts) {
    std::vector<Founder> plan;
    if (!policy.Founders())
        return plan;
    using Luminumbra::world::RegionRng;
    using Luminumbra::world::RegionRngTag;
    // Tick zero fixes the layout for the lifetime of the world. Each slot consumes
    // three draws even if its species is filtered out or the roster is full.
    const RegionRng rng(seed, key, RegionRngTag::Population, 0);
    std::uint64_t draw = 0;
    for (const auto id : *policy.Founders()) {
        const auto coordinate = [&](std::int32_t region) {
            const auto offset = 16 + static_cast<std::int32_t>(rng.draw(draw++) % 480);
            return static_cast<float>(static_cast<std::int64_t>(region) * 512 + offset);
        };
        const float x = coordinate(key.x);
        const float z = coordinate(key.z);
        const bool female = (rng.draw(draw++) & 1u) != 0;
        const auto* entry = species.Find(id);
        if (!entry)
            throw std::invalid_argument("Missing regional founder species");
        if (!entry->biomes.empty() &&
            !entry->lives_in(terrain.biome_table().name_for(terrain.SurfaceBiomeIdAt(x, z))))
            continue;
        // Test generated terrain and water only. Resident water depends on streaming.
        const float ground = terrain.GetTerrainHeightAt(x, z);
        if (ground <= terrain.WaterLevelAt(x, z))
            continue;
        if (!policy.TryAdd(counts, id, key.x, key.z))
            continue;
        const float y = ground + 1.2f;
        if (!std::isfinite(y) || y < -1048576 || y >= 1048576)
            throw std::invalid_argument("Invalid regional founder terrain height");
        plan.push_back({{x, y, z}, id, entry->predator, female});
    }
    return plan;
}

} // namespace luminumbra::game
