#pragma once

// Plain chests for the containers of a world, with a lid that opens. A real kit replaces them.

#include "luminumbra_common/world/WorldContainers.h"

#include <cstdint>
#include <glm/vec3.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <vector>

namespace Luminumbra::Client::App {

using ContainerSnapshot = std::shared_ptr<const Rendering::StaticDrawSnapshot>;

class ContainerDraws {
public:
    static constexpr float kReachMetres = 96.0f;

    // The containers near the eye, or null without one. The same snapshot is returned until
    // one appears, goes or moves its lid.
    ContainerSnapshot Frame(const world::WorldContainers* containers, const glm::vec3& eye);
    // `world` with the containers of the last Frame added. Either can be missing.
    ContainerSnapshot AddTo(ContainerSnapshot world);

private:
    std::vector<std::int64_t> m_key;
    std::uint64_t m_revision = 0;
    ContainerSnapshot m_shown;
    ContainerSnapshot m_world;
    ContainerSnapshot m_combined;
};

} // namespace Luminumbra::Client::App
