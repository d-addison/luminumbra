#pragma once

#include "../ai/ThirstSystem.h"

#include <cstdint>
#include <map>
#include <optional>
#include <utility>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::world {

// Where an animal finds water in a generated world: the nearest wet point of an 8 m lattice
// within an animal's 40 m sense of water. Only the generated terrain and its resting water
// decide it, never what has streamed in, so every machine gives the same answer. What it
// remembers between calls only saves work.
class DrinkingPlaces {
public:
    explicit DrinkingPlaces(const Systems::SHIELD_WorldSystem& terrain)
        : m_terrain(&terrain) {}

    // An animal drinks within this distance of the point, which can lie past the shore.
    static constexpr float kDrinkRadius = 6.0f;

    [[nodiscard]] std::optional<luminumbra::ai::NearWater> Nearest(float x, float z);

private:
    bool Wet(std::int32_t x, std::int32_t z);

    const Systems::SHIELD_WorldSystem* m_terrain;
    std::map<std::pair<std::int32_t, std::int32_t>, bool> m_wet;
};

} // namespace Luminumbra::world
