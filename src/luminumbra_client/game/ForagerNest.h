#pragma once

#include <cstdint>
#include <memory>

#include <entt/entity/fwd.hpp>

namespace luminumbra::ai {
class ScentField;
}

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client {

struct NestSize {
    int ants = 24;
    std::int32_t food = 1'000'000; // in each of the two sources
};

// One nest of ants near the world's spawn, with a far and a near food source.
// Returns the number of ants placed.
int PlaceForagerNest(entt::registry& registry,
                     const world::GameSession& session,
                     const NestSize& size);

// The nest of a visited world. Its ants live in the client's scene and walk on a trail
// field of their own, so nothing they do reaches the world that the host decides.
class VisitedNest {
public:
    VisitedNest();
    ~VisitedNest();
    VisitedNest(VisitedNest&&) noexcept;
    VisitedNest& operator=(VisitedNest&&) noexcept;

    // Places the nest on the first call. A long frame loses steps instead of catching up.
    void Update(entt::registry& scene,
                const world::GameSession& visited,
                const NestSize& size,
                float seconds);

private:
    std::unique_ptr<luminumbra::ai::ScentField> m_trails;
    float m_due = 0.0f;
};

} // namespace Luminumbra::Client
