#include "game/ForagerNest.h"

#include "luminumbra_common/ai/ForagingSystem.h"
#include "luminumbra_common/ai/ScentField.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/fields/FieldPageState.h"
#include "luminumbra_common/world/GameSession.h"

#include <algorithm>

namespace Luminumbra::Client {
namespace {
namespace C = Luminumbra::Components;
// The rates of the session's own trail field.
constexpr float kStepSeconds = 1.0f / 30.0f;
constexpr double kDiffusion = 0.25;
constexpr std::size_t kDiffusionPasses = 4;
constexpr double kEvaporation = 0.05;
constexpr double kStrongestTrail = 1.0e6;
constexpr int kMostStepsPerFrame = 4;
} // namespace

int PlaceForagerNest(entt::registry& registry,
                     const world::GameSession& session,
                     const NestSize& size) {
    // Every cell stays on the scent grid, wherever the spawn lies in it.
    const int last = std::max(0, session.ScentFieldCells() - 1);
    const auto on_grid = [last](int cell) {
        return std::clamp(cell, 0, last);
    };
    const auto& spawn = session.GetMetadata().spawnPoint;
    const int nest_x = on_grid(session.ScentWorldToCellX(spawn.x));
    const int nest_z = on_grid(session.ScentWorldToCellZ(spawn.z) + 6);
    const auto food = [&](int x, int z) {
        registry.emplace<C::FoodSourceComponent>(
            registry.create(), on_grid(x), on_grid(z), size.food);
    };
    food(nest_x + 14, nest_z);
    food(nest_x - 9, nest_z + 4);
    const int ants = std::max(0, size.ants);
    for (int i = 0; i < ants; ++i) {
        const auto ant = registry.create();
        auto& forager = registry.emplace<C::ForagerComponent>(ant);
        forager.cell_x = forager.home_x = nest_x;
        forager.cell_z = forager.home_z = nest_z;
        auto& transform = registry.emplace<C::TransformComponent>(ant);
        transform.position = {
            session.ScentCellToWorldX(nest_x), spawn.y, session.ScentCellToWorldZ(nest_z)};
        transform.scale = Vec3(0.18f);
    }
    return ants;
}

VisitedNest::VisitedNest() = default;
VisitedNest::~VisitedNest() = default;
VisitedNest::VisitedNest(VisitedNest&&) noexcept = default;
VisitedNest& VisitedNest::operator=(VisitedNest&&) noexcept = default;

void VisitedNest::Update(entt::registry& scene,
                         const world::GameSession& visited,
                         const NestSize& size,
                         float seconds) {
    if (!m_trails) {
        const int cells = visited.ScentFieldCells();
        m_trails = std::make_unique<luminumbra::ai::ScentField>(cells, cells, 4);
        PlaceForagerNest(scene, visited, size);
    }
    m_due = std::min(m_due + std::max(0.0f, seconds), kMostStepsPerFrame * kStepSeconds);
    for (; m_due >= kStepSeconds; m_due -= kStepSeconds) {
        luminumbra::ai::RunForagingOnTick(scene, *m_trails);
        m_trails->Step(kDiffusion, kDiffusionPasses, kEvaporation);
        m_trails->Clamp(world::FieldPageState::kScentFloor, kStrongestTrail);
    }
}

} // namespace Luminumbra::Client
