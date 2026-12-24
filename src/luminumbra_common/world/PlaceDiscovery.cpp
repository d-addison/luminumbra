#include "PlaceDiscovery.h"

#include "../systems/SHIELD_WorldSystem.h"
#include "StructurePlacement.h"

#include <cmath>
#include <cstdint>

namespace Luminumbra::world {
namespace {

bool Searchable(const Vec3& feet) {
    constexpr float kLimit = static_cast<float>(World::kMaxStructureCoordinate) - 4096.0f;
    return std::abs(feet.x) <= kLimit && std::abs(feet.z) <= kLimit && std::isfinite(feet.y);
}

} // namespace

std::vector<DiscoveredPlace> PlacesReached(const Systems::SHIELD_WorldSystem& world,
                                           const Vec3& feet) {
    std::vector<DiscoveredPlace> reached;
    if (!world.structures_enabled() || !Searchable(feet))
        return reached;
    for (const auto& pool : world.structure_pools()) {
        if (!pool.ok())
            continue;
        const float reach = static_cast<float>(pool.footprint_radius) + kPlaceReachMargin;
        const auto pad = static_cast<int>(std::ceil(reach)) + pool.spacing;
        const int x = static_cast<int>(std::floor(feet.x));
        const int z = static_cast<int>(std::floor(feet.z));
        // Cells are chosen by their centres, so one spacing of padding reaches every site.
        for (auto site : World::SitesInArea(
                 pool, world.get_seed(), x - pad, z - pad, x + pad + 1, z + pad + 1)) {
            const float dx = static_cast<float>(site.origin.x) + 0.5f - feet.x;
            const float dz = static_cast<float>(site.origin.z) + 0.5f - feet.z;
            if (dx * dx + dz * dz > reach * reach)
                continue;
            // The same site rules as stamping: dry ground and a structure that fits.
            const float ground = world.GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                                          static_cast<float>(site.origin.z));
            if (ground < SEA_LEVEL || feet.y < ground - kPlaceReachBelow ||
                feet.y > ground + kPlaceReachAbove)
                continue;
            site.origin.y = static_cast<int>(std::floor(ground));
            if (!world.AssembleSite(pool, site).empty())
                reached.push_back({pool.type, site.origin, 0});
        }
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
