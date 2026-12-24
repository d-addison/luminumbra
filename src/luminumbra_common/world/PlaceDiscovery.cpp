#include "PlaceDiscovery.h"

#include "../systems/SHIELD_WorldSystem.h"
#include "StructurePlacement.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace Luminumbra::world {
namespace {

bool Searchable(const Vec3& feet) {
    constexpr float kLimit = static_cast<float>(World::kMaxStructureCoordinate) - 4096.0f;
    return std::abs(feet.x) <= kLimit && std::abs(feet.z) <= kLimit && std::isfinite(feet.y);
}

// Calls visit(site, ground) for every site of the pool in [min, max) that passes `is_near`.
// The same site rules as stamping: dry ground and a structure that fits.
template<class Near, class Visit>
void ForEachStanding(const Systems::SHIELD_WorldSystem& world,
                     const World::StructureTemplatePool& pool,
                     std::array<int, 4> area,
                     Near is_near,
                     Visit visit) {
    // Cells are chosen by their centres, so one spacing of padding reaches every site.
    for (auto site : World::SitesInArea(pool,
                                        world.get_seed(),
                                        area[0] - pool.spacing,
                                        area[1] - pool.spacing,
                                        area[2] + pool.spacing,
                                        area[3] + pool.spacing)) {
        if (site.origin.x < area[0] || site.origin.z < area[1] || site.origin.x >= area[2] ||
            site.origin.z >= area[3] || !is_near(site))
            continue;
        const float ground = world.GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                                      static_cast<float>(site.origin.z));
        if (ground < SEA_LEVEL)
            continue;
        site.origin.y = static_cast<int>(std::floor(ground));
        if (!world.AssembleSite(pool, site).empty())
            visit(site, ground);
    }
}

} // namespace

std::vector<DiscoveredPlace>
PlacesInArea(const Systems::SHIELD_WorldSystem& world, int min_x, int min_z, int max_x, int max_z) {
    std::vector<DiscoveredPlace> places;
    const auto beyond = [](int v) {
        return std::abs(static_cast<std::int64_t>(v)) > World::kMaxStructureCoordinate - 4096;
    };
    if (!world.structures_enabled() || beyond(min_x) || beyond(min_z) || beyond(max_x) ||
        beyond(max_z))
        return places;
    for (const auto& pool : world.structure_pools()) {
        if (!pool.ok())
            continue;
        ForEachStanding(
            world,
            pool,
            {min_x, min_z, max_x, max_z},
            [](const auto&) { return true; },
            [&](const auto& site, float) { places.push_back({pool.type, site.origin, 0}); });
    }
    return places;
}

std::vector<DiscoveredPlace> PlacesReached(const Systems::SHIELD_WorldSystem& world,
                                           const Vec3& feet) {
    std::vector<DiscoveredPlace> reached;
    if (!world.structures_enabled() || !Searchable(feet))
        return reached;
    const int x = static_cast<int>(std::floor(feet.x));
    const int z = static_cast<int>(std::floor(feet.z));
    for (const auto& pool : world.structure_pools()) {
        if (!pool.ok())
            continue;
        const float reach = static_cast<float>(pool.footprint_radius) + kPlaceReachMargin;
        const auto pad = static_cast<int>(std::ceil(reach)) + 1;
        ForEachStanding(
            world,
            pool,
            {x - pad, z - pad, x + pad + 1, z + pad + 1},
            [&](const auto& site) {
                const float dx = static_cast<float>(site.origin.x) + 0.5f - feet.x;
                const float dz = static_cast<float>(site.origin.z) + 0.5f - feet.z;
                return dx * dx + dz * dz <= reach * reach;
            },
            [&](const auto& site, float ground) {
                if (feet.y >= ground - kPlaceReachBelow && feet.y <= ground + kPlaceReachAbove)
                    reached.push_back({pool.type, site.origin, 0});
            });
    }
    return reached;
}

bool PlaceSearchGate::enter(const Vec3& feet) {
    if (!Searchable(feet) || std::abs(feet.y) > 1.0e6f)
        return false;
    const auto square = [](float value) {
        return static_cast<std::int32_t>(std::floor(value / kSquareMetres));
    };
    const IVec3 at{square(feet.x), square(feet.y), square(feet.z)};
    const auto slot = (static_cast<std::uint32_t>(at.x) * 73856093u ^
                       static_cast<std::uint32_t>(at.y) * 83492791u ^
                       static_cast<std::uint32_t>(at.z) * 19349663u) %
                      m_recent.size();
    if (m_recent[slot] == at)
        return false;
    m_recent[slot] = at;
    return true;
}

} // namespace Luminumbra::world
