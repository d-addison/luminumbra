#pragma once

// Stand-in shapes for a hearth: a ring of stones, an ash bed, one log per fuel slot and
// the woodpile beside it; and, when something cooks, a rig of two stakes and a bar, a pot and
// the food, coloured raw, done or burnt. A real kit replaces them (docs/hearth-cooking.md).

#include "luminumbra_common/world/Hearths.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <span>
#include <vector>

namespace luminumbra::game {
class ItemCatalogue;
}

namespace Luminumbra::Client::App {

using HearthSnapshot = std::shared_ptr<const Rendering::StaticDrawSnapshot>;

class HearthDraws {
public:
    static constexpr float kReachMetres = 96.0f;

    // The hearths near the eye, or null without one. The same snapshot is returned until
    // something visible changes. `items` tells how far the food has cooked; without it all
    // food looks raw.
    HearthSnapshot Frame(std::span<const world::Hearth> hearths,
                         const glm::vec3& eye,
                         const luminumbra::game::ItemCatalogue* items = nullptr);
    // `world` with the hearths of the last Frame added. Either can be missing.
    HearthSnapshot AddTo(HearthSnapshot world);

private:
    std::vector<std::int64_t> m_key;
    std::uint64_t m_revision = 0;
    HearthSnapshot m_hearths;
    HearthSnapshot m_world;
    HearthSnapshot m_combined;
};

} // namespace Luminumbra::Client::App
