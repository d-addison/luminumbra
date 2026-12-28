#pragma once

// Hits and drags of loose props, from the contacts a prop island reports for a tick.

#include "audio/WorldSounds.h"
#include "luminumbra_common/systems/PropIsland.h"

#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::Audio {

// Read from the island before its step and again after it.
using PropSpeeds = std::function<glm::vec3(std::uint64_t body)>;

using PropGround = std::function<GroundSurface(const glm::vec3&)>;

class PropIslandSounds {
public:
    // Contacts are in the island's own metre frame; `origin` places it in the world.
    // The scene names the materials and the masses. Call it once per committed step.
    [[nodiscard]] std::vector<WorldSound> Step(const Systems::PropScene& scene,
                                               const Systems::PropStep& step,
                                               const glm::vec3& origin,
                                               const PropSpeeds& before,
                                               const PropSpeeds& after,
                                               const PropGround& ground = {},
                                               std::uint64_t island = 0);
    // Drags that go on. Request them every frame until the next step.
    [[nodiscard]] const std::vector<WorldSound>& Drags() const {
        return m_drags;
    }
    void Clear() {
        m_drags.clear();
    }

private:
    std::vector<WorldSound> m_drags;
};

} // namespace Luminumbra::Client::Audio
