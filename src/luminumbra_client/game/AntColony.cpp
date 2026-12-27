#include "game/AntColony.h"

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/fields/FieldPageState.h"
#include "luminumbra_common/simulation/SimulationIdentity.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/ScentFieldRenderMirror.h"

#include <algorithm>
#include <cmath>

#include <glm/geometric.hpp>

namespace Luminumbra::Client {
namespace {

// The grid and trail rules of the simulated scent field (GameSession.cpp).
constexpr int kCells = 128;
constexpr int kChannels = 4;
constexpr double kDiffusion = 0.25;
constexpr std::size_t kDiffusionPasses = 4;
constexpr double kEvaporation = 0.05;
constexpr double kStrongest = 1.0e6;

} // namespace

AntGround AntGroundOf(const world::GameSession& session) {
    return {session.ScentFieldCells(),
            session.ScentCellSize(),
            session.ScentCellToWorldX(0),
            session.ScentCellToWorldZ(0)};
}

void SpawnAntColony(entt::registry& registry,
                    const AntGround& ground,
                    const Vec3& spawn,
                    const AntColonySize& size) {
    if (ground.cells <= 0)
        return;
    // A spawn near the edge of the grid must not put the nest or the food outside it.
    const auto inside = [&](int cell) {
        return std::clamp(cell, 0, ground.cells - 1);
    };
    const auto cell = [&](float at, float origin) {
        return static_cast<int>(std::lround((at - origin) / ground.cell_size));
    };
    const int nest_x = inside(cell(spawn.x, ground.origin_x));
    const int nest_z = inside(cell(spawn.z, ground.origin_z) + 6);
    const auto place_food = [&](int x, int z) {
        const auto entity = simulation::CreateSimulationParticipant(registry);
        auto& food = registry.emplace<Components::FoodSourceComponent>(entity);
        food.cell_x = inside(x);
        food.cell_z = inside(z);
        food.amount = size.food;
    };
    place_food(nest_x + 14, nest_z);    // a long way
    place_food(nest_x - 9, nest_z + 4); // a short one
    const Vec2 nest = ground.World(nest_x, nest_z);
    for (int i = 0; i < size.ants; ++i) {
        const auto entity = simulation::CreateSimulationParticipant(registry);
        auto& ant = registry.emplace<Components::ForagerComponent>(entity);
        ant.cell_x = ant.home_x = nest_x;
        ant.cell_z = ant.home_z = nest_z;
        auto& transform = registry.emplace<Components::TransformComponent>(entity);
        transform.position = Vec3(nest.x, spawn.y, nest.y);
        transform.scale = Vec3(0.18f);
    }
}

float ShowScentTrails(Rendering::ScentFieldRenderMirror& mirror,
                      const luminumbra::ai::ScentField& field,
                      const AntGround& ground) {
    const int cells = ground.cells;
    if (mirror.cells != cells)
        mirror.resize(cells);
    float strongest = 0.0f;
    std::size_t at = 0;
    for (int z = 0; z < cells; ++z) {
        for (int x = 0; x < cells; ++x) {
            for (const int channel :
                 {luminumbra::ai::kFoodTrailChannel, luminumbra::ai::kHomeTrailChannel}) {
                const float trail = static_cast<float>(field.Sample(channel, x, z));
                mirror.rg[at++] = trail;
                strongest = std::max(strongest, trail);
            }
        }
    }
    mirror.cell_size = ground.cell_size;
    mirror.origin_x = ground.origin_x;
    mirror.origin_z = ground.origin_z;
    mirror.any_scent = strongest > 0.0f;
    mirror.valid = true;
    return strongest;
}

void VisitedAnts::Follow(std::uint64_t tick,
                         const Vec3& spawn,
                         const Vec3& eye,
                         const AntColonySize& size,
                         const luminumbra::ai::ForagingParams& rules) {
    if (!m_field) {
        m_ground = {.cells = kCells,
                    .cell_size = 1.0f,
                    .origin_x = std::floor(spawn.x) - static_cast<float>(kCells / 2),
                    .origin_z = std::floor(spawn.z) - static_cast<float>(kCells / 2)};
        m_field.emplace(kCells, kCells, kChannels);
        // The private colony must never consume identities from the visited world.
        auto& ledger = m_registry.ctx().emplace<world::ActiveRegionLedger>();
        m_registry.ctx().emplace<simulation::SimulationIdentitySource>(&ledger);
        SpawnAntColony(m_registry, m_ground, spawn, size);
        m_tick = tick;
        return;
    }
    const std::uint64_t behind = tick > m_tick ? tick - m_tick : 0;
    m_tick = tick;
    if (glm::distance(Vec2(spawn.x, spawn.z), Vec2(eye.x, eye.z)) > kNearM)
        return;
    const auto steps = std::min<std::uint64_t>(behind, kMaxTicksPerFrame);
    for (std::uint64_t i = 0; i < steps; ++i) {
        luminumbra::ai::RunForagingOnTick(m_registry, *m_field, rules);
        m_field->Step(kDiffusion, kDiffusionPasses, kEvaporation);
        m_field->Clamp(world::FieldPageState::kScentFloor, kStrongest);
    }
}

} // namespace Luminumbra::Client
