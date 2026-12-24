#pragma once

// Stand-in shapes for a hearth: a ring of stones, an ash bed, one log per fuel slot and
// the woodpile beside it. A real kit replaces them.

#include "luminumbra_common/world/Hearths.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <span>
#include <vector>

namespace Luminumbra::Client::App {

using HearthSnapshot = std::shared_ptr<const Rendering::StaticDrawSnapshot>;

class HearthDraws {
public:
    static constexpr float kReachMetres = 96.0f;

    // The hearths near the eye, or null without one. The same snapshot is returned until
    // something visible changes.
    HearthSnapshot Frame(std::span<const world::Hearth> hearths, const glm::vec3& eye);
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
