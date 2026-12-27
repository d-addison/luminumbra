#include "RegionPopulator.h"

#include "../ai/CreatureSquare.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "ActiveRegionLedger.h"
#include "RegionRng.h"
#include "Residents.h"
#include "TerrainSpawn.h"
#include "WildlifeGround.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace Luminumbra::world {
namespace {
constexpr std::uint64_t kPlacements = 8;
constexpr double kWindowM = static_cast<double>(luminumbra::ai::WildlifeBounds::kSquareMm) / 1000;
constexpr double kElbowRoomM = 2.0;

// Checks every 64 m window around the place, not only the grid squares, so founders cannot
// crowd both sides of a square's edge.
bool KeepsItsDistance(const luminumbra::ai::WildlifeBounds& bounds,
                      std::span<const Luminumbra::Vec3> players,
                      std::span<const RegionPopulator::Founder> placed,
                      float x,
                      float z,
                      bool hunts) {
    if (!WildlifeGround::ClearOfPlayers(bounds, players, x, z, hunts))
        return false;
    std::uint32_t animals = 0;
    std::uint32_t predators = 0;
    for (const auto& other : placed) {
        const double dx = std::abs(static_cast<double>(x) - other.position.x);
        const double dz = std::abs(static_cast<double>(z) - other.position.z);
        if (dx < kElbowRoomM && dz < kElbowRoomM)
            return false;
        if (dx >= kWindowM || dz >= kWindowM)
            continue;
        ++animals;
        predators += other.predator ? 1 : 0;
    }
    return animals < bounds.animals_per_square &&
           (!hunts || predators < bounds.predators_per_square);
}
// The drawn place, or one beside it when a rock or a trunk stands there.
std::optional<glm::vec3>
ClearGround(const Luminumbra::Systems::SHIELD_WorldSystem& terrain, float x, float z) {
    return Luminumbra::World::AnimalGroundClearOfSolids(terrain,
                                                        {x, terrain.GetTerrainHeightAt(x, z), z});
}

} // namespace

std::vector<RegionPopulator::Founder>
RegionPopulator::Plan(std::uint64_t seed,
                      RegionKey key,
                      const luminumbra::ai::DistantPolicy& policy,
                      const WildlifeGround& ground,
                      const Surroundings& around,
                      const Luminumbra::Systems::SHIELD_WorldSystem& terrain,
                      luminumbra::ai::DistantPopulation& counts) {
    std::vector<Founder> plan;
    const auto& founders = policy.Founders();
    if (!founders)
        return plan;
    const auto& bounds = policy.Bounds();
    // Tick zero fixes the layout for the lifetime of the world. Each slot consumes
    // three draws even if its species is filtered out or the roster is full.
    const RegionRng rng(seed, key, RegionRngTag::Population, 0);
    const auto coordinate = [&](std::int32_t region, std::uint64_t draw) {
        const std::int32_t border = bounds ? kBorderM : 16;
        const auto width = static_cast<std::uint64_t>(bounds ? 512 - 2 * border : 480);
        const auto offset = border + static_cast<std::int32_t>(rng.draw(draw) % width);
        return static_cast<float>(static_cast<std::int64_t>(region) * 512 + offset);
    };
    for (std::size_t slot = 0; slot < founders->size(); ++slot) {
        const auto id = (*founders)[slot];
        const bool hunts = bounds && around.hunts(id);
        // A place that is only crowded, too close or impassable is drawn again.
        // The first place outside the habitat ends the slot, or every region
        // would hold every species that any corner of it suits.
        for (std::uint64_t attempt = 0; attempt < (bounds ? kPlacements : 1); ++attempt) {
            const auto draw =
                attempt == 0 ? slot * 3
                             : founders->size() * 3 + (slot * (kPlacements - 1) + attempt - 1) * 2;
            float x = coordinate(key.x, draw);
            float z = coordinate(key.z, draw + 1);
            if (!ground.LivesAt(id, x, z)) {
                if (attempt == 0)
                    break;
                continue;
            }
            // Test generated terrain and water only. Resident water depends on streaming.
            if (!ground.Dry(x, z))
                continue;
            const auto clear = ClearGround(terrain, x, z);
            if (!clear || !ground.LivesAt(id, clear->x, clear->z) ||
                !ground.Dry(clear->x, clear->z))
                continue;
            x = clear->x;
            z = clear->z;
            // A search around a solid may have shifted the draw towards the border.
            const auto inside = [](float at, std::int32_t region) {
                const double offset = static_cast<double>(at) - 512.0 * region;
                return offset >= kBorderM && offset < 512 - kBorderM;
            };
            if (bounds && (!inside(x, key.x) || !inside(z, key.z)))
                continue;
            const auto square = luminumbra::ai::SquareOfPosition(x, z);
            if (bounds &&
                (!KeepsItsDistance(*bounds, around.players, plan, x, z, hunts) ||
                 !policy.SquareOpen(counts, square, hunts) || !ground.HasPassingLane(x, z)))
                continue;
            if (Residents::Blocks(around.residents, {x, 0, z}, {x, 0, z}, true))
                continue;
            if (!policy.TryAdd(counts, id, key.x, key.z))
                break;
            policy.Arrive(counts, square, hunts);
            const float y = terrain.GetTerrainHeightAt(x, z) + 1.2f;
            if (!std::isfinite(y) || y < -1048576 || y >= 1048576)
                throw std::invalid_argument("Invalid regional founder terrain height");
            plan.push_back({{x, y, z}, id, (rng.draw(slot * 3 + 2) & 1u) != 0, hunts});
            break;
        }
    }
    return plan;
}

} // namespace Luminumbra::world
