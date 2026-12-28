#pragma once

#include "luminumbra/core/Types.h"
#include "luminumbra_common/ai/ForagingSystem.h"
#include "luminumbra_common/ai/ScentField.h"

#include <cstdint>
#include <functional>
#include <optional>

#include <entt/entity/registry.hpp>

namespace Luminumbra::Rendering {
struct ScentFieldRenderMirror;
}
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client {

// The square of scent cells that ants walk on, and where it lies in the world.
struct AntGround {
    int cells = 0;
    float cell_size = 1.0f;
    float origin_x = 0.0f; // of cell 0
    float origin_z = 0.0f;

    [[nodiscard]] Vec2 World(int x, int z) const {
        return {origin_x + static_cast<float>(x) * cell_size,
                origin_z + static_cast<float>(z) * cell_size};
    }
};
[[nodiscard]] AntGround AntGroundOf(const world::GameSession& session);

using DryNest = std::function<bool(float, float)>;

struct AntColonySize {
    int ants = 24;
    std::int32_t food = 1000000;
};

// Puts a nest near `spawn`, a near and a far food source, and the ants, all inside `ground`.
void SpawnAntColony(entt::registry& registry,
                    const AntGround& ground,
                    const Vec3& spawn,
                    const AntColonySize& size,
                    const DryNest& dry = {});

// Copies the food and home trails for the ground decal. Returns the strongest trail.
float ShowScentTrails(Rendering::ScentFieldRenderMirror& mirror,
                      const luminumbra::ai::ScentField& field,
                      const AntGround& ground);

// The ant colony of a visited world. The host's world has none in its simulation and no rule
// reads ants, so every visitor keeps a colony of their own at the same nest. It only ever
// touches its own registry and scent, never the visited world.
class VisitedAnts {
public:
    // Ants further from the viewer than this wait.
    static constexpr float kNearM = 160.0f;
    static constexpr int kMaxTicksPerFrame = 8;

    // Follows the visited world to `tick`. The first call settles the colony.
    void Follow(std::uint64_t tick,
                const Vec3& spawn,
                const Vec3& eye,
                const AntColonySize& size,
                const luminumbra::ai::ForagingParams& rules,
                const DryNest& dry = {});
    void Leave() {
        *this = {};
    }

    [[nodiscard]] bool settled() const {
        return m_field.has_value();
    }
    [[nodiscard]] const entt::registry& registry() const {
        return m_registry;
    }
    // Only when settled.
    [[nodiscard]] const luminumbra::ai::ScentField& field() const {
        if (!m_field)
            throw std::bad_optional_access();
        return *m_field;
    }
    [[nodiscard]] const AntGround& ground() const {
        return m_ground;
    }

private:
    entt::registry m_registry;
    std::optional<luminumbra::ai::ScentField> m_field;
    AntGround m_ground;
    std::uint64_t m_tick = 0;
};

} // namespace Luminumbra::Client
