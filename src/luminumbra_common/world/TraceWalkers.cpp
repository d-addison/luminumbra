#include "TraceWalkers.h"

#include "body/BodyRegistry.h"
#include "body/Buoyancy.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <vector>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;

struct Step {
    TraceCellKey cell;
    std::int32_t height_mm = 0;
    glm::vec3 at{0.0f};
    glm::vec3 travel{0.0f};

    // Two animals in one cell leave one mark, and it may not depend on their storage order.
    [[nodiscard]] auto order() const {
        return std::tuple(cell.z, cell.x, height_mm, at.x, at.z, travel.x, travel.z);
    }
};

void Offer(std::vector<Step>& steps, glm::vec3 at, glm::vec3 travel) {
    Step step;
    step.at = at;
    step.travel = travel;
    // A NaN fails the comparison.
    if (!(std::hypot(travel.x, travel.z) >= TraceWalkers::kMinimumSpeed) ||
        !SimulatedTraceField::world_to_cell(at, step.cell, step.height_mm))
        return;
    steps.push_back(step);
}

void Stamp(SimulatedTraceField& field,
           std::vector<Step>& steps,
           std::uint64_t tick,
           TraceActorKind actor) {
    std::sort(steps.begin(), steps.end(), [](const Step& a, const Step& b) {
        return a.order() < b.order();
    });
    for (const auto& step : steps) {
        const auto* cell = field.find_cell(step.cell);
        const bool same_ground = cell && std::abs(static_cast<std::int64_t>(cell->height_mm) -
                                                  step.height_mm) <=
                                             SimulatedTraceField::kHeightToleranceMm;
        if (same_ground && cell->actor == actor &&
            (cell->flags & SimulatedTraceField::kPathWearMask) != 0 &&
            tick < cell->last_stamp_tick + TraceWalkers::kRestepTicks)
            continue;
        // A road needs no more marks than it has.
        if (same_ground && cell->actor == TraceActorKind::Road)
            continue;
        field.stamp_step(step.at, step.travel, tick, actor);
    }
}

} // namespace

void TraceWalkers::Record(SimulatedTraceField& field,
                          const body::BodyRegistry& bodies,
                          const entt::registry& registry,
                          std::uint64_t tick) {
    std::vector<Step> steps;
    const auto creatures =
        registry.view<const Components::TransformComponent, const Components::CreatureComponent>();
    for (const auto entity : creatures) {
        const auto& creature = creatures.get<const Components::CreatureComponent>(entity);
        if (creature.eaten)
            continue;
        const auto* motion = registry.try_get<Components::CreatureLocomotionStateComponent>(entity);
        if (motion && !motion->grounded)
            continue;
        Offer(steps,
              creatures.get<const Components::TransformComponent>(entity).position,
              {creature.wish_x, 0.0f, creature.wish_z});
    }
    Stamp(field, steps, tick, TraceActorKind::Creature);

    // Players last: where both walk, the player's print is on top.
    steps.clear();
    for (const auto& entry : bodies.entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind != body::BodyKind::Avatar ||
            state.support.kind != body::SupportKind::Terrain ||
            state.medium == static_cast<std::uint8_t>(body::SurfaceMode::Swim))
            continue;
        const glm::vec3 feet = {static_cast<float>(static_cast<double>(state.position_mm[0]) / 1000.0),
                                static_cast<float>(static_cast<double>(state.position_mm[1]) / 1000.0),
                                static_cast<float>(static_cast<double>(state.position_mm[2]) / 1000.0)};
        Offer(steps,
              feet,
              {static_cast<float>(state.velocity_mm_s[0]) * 0.001f,
               0.0f,
               static_cast<float>(state.velocity_mm_s[2]) * 0.001f});
    }
    Stamp(field, steps, tick, TraceActorKind::Player);
}

} // namespace Luminumbra::world
