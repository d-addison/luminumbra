#include "DrinkingPlaces.h"

#include "../systems/SHIELD_WorldSystem.h"

#include <cmath>
#include <cstddef>

namespace Luminumbra::world {
namespace {
constexpr std::int32_t kSpacing = 8;
constexpr std::int32_t kReach = 5; // lattice steps in the 40 m that the thirst system senses
constexpr std::size_t kMostRemembered = 65536;
} // namespace

bool DrinkingPlaces::Wet(std::int32_t x, std::int32_t z) {
    const auto [found, added] = m_wet.try_emplace({x, z}, false);
    if (added) {
        const float wx = static_cast<float>(x * kSpacing);
        const float wz = static_cast<float>(z * kSpacing);
        found->second = m_terrain->GetTerrainHeightAt(wx, wz) <= m_terrain->WaterLevelAt(wx, wz);
    }
    return found->second;
}

std::optional<luminumbra::ai::NearWater> DrinkingPlaces::Nearest(float x, float z) {
    constexpr float kLimit = 1048576.0f;
    if (!(std::abs(x) < kLimit) || !(std::abs(z) < kLimit))
        return std::nullopt;
    if (m_wet.size() > kMostRemembered)
        m_wet.clear();
    const auto cx = static_cast<std::int32_t>(std::floor(x / kSpacing));
    const auto cz = static_cast<std::int32_t>(std::floor(z / kSpacing));
    std::optional<luminumbra::ai::NearWater> nearest;
    float best = 0.0f;
    // A fixed order makes the first of two equally near points win everywhere.
    for (std::int32_t dx = -kReach; dx <= kReach; ++dx)
        for (std::int32_t dz = -kReach; dz <= kReach; ++dz) {
            const float px = static_cast<float>((cx + dx) * kSpacing);
            const float pz = static_cast<float>((cz + dz) * kSpacing);
            const float distance = (px - x) * (px - x) + (pz - z) * (pz - z);
            if ((nearest && distance >= best) || !Wet(cx + dx, cz + dz))
                continue;
            best = distance;
            nearest = luminumbra::ai::NearWater{px, pz, kDrinkRadius};
        }
    return nearest;
}

} // namespace Luminumbra::world
