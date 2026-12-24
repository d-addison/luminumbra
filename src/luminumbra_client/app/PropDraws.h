#pragma once

// Draws the loose props near the eye. A part of an installed kit, and each of its pieces, is
// drawn with its model. The engine's own props, and pieces without a model, are drawn from their
// shapes.

#include "app/WorldKits.h"
#include "luminumbra_common/world/LooseProps.h"

#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {

using PropSnapshot = std::shared_ptr<const Rendering::StaticDrawSnapshot>;

class PropDraws {
public:
    static constexpr double kReachMetres = 96.0;
    using Models = std::map<std::string, WorldKitContent::Model>;

    // `tick` is the session's and `seconds` the time since the last frame. A moving prop is
    // drawn on its way between its last two ticks. The same snapshot is returned until
    // something visible changes.
    PropSnapshot Frame(const world::LooseProps& props,
                       const Models& models,
                       const glm::vec3& eye,
                       std::uint64_t tick,
                       double seconds);
    // `world` with the props of the last Frame added. Either can be missing.
    PropSnapshot AddTo(PropSnapshot world);
    void Clear();

private:
    struct Pose {
        glm::dvec3 position{0.0};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        bool operator==(const Pose&) const = default;
    };
    struct Shown {
        std::uint64_t kind = 0;
        std::size_t level = 0;
        Pose from, to, now;
    };
    // Takes over where the props are now. True when others are drawn, or at other levels.
    bool Follow(const world::LooseProps& props, const glm::vec3& eye, std::uint64_t tick);
    [[nodiscard]] const Rendering::StaticDrawSnapshot*
    Source(const world::LooseProps& props, const Models& models, std::uint64_t id, const Shown& at);

    std::map<std::uint64_t, Shown> m_shown;
    // By kind and piece. Forgotten with the kinds that they were made from.
    std::map<std::pair<std::uint64_t, std::uint64_t>, Rendering::StaticDrawSnapshot> m_made;
    World::PropKinds m_kinds;
    std::uint64_t m_tick = 0;
    double m_share = 1.0; // of the way to `to`
    glm::dvec3 m_eye{0.0};
    bool m_known = false;
    std::uint64_t m_revision = 0;
    PropSnapshot m_props;
    PropSnapshot m_world;
    PropSnapshot m_combined;
};

} // namespace Luminumbra::Client::App
