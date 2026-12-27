#include "CreatureWounds.h"

#include "../components/AlarmComponents.h"
#include "../components/MortalComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "CreatureSpeciesRegistry.h"
#include "CreatureTickAdmission.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace luminumbra::ai {
namespace {
namespace C = Luminumbra::Components;

std::uint64_t Since(const C::CreatureWoundComponent& wound, std::uint64_t tick) {
    return tick > wound.hit_tick ? tick - wound.hit_tick : 0;
}
} // namespace

std::uint32_t
CreatureHealthLoss(std::uint32_t damage, std::uint32_t health_points, float size_scale) {
    const double size =
        std::isfinite(size_scale) ? std::clamp(static_cast<double>(size_scale), 0.1, 10.0) : 1.0;
    const auto size_milli = static_cast<std::uint64_t>(std::llround(size * 1000.0));
    const auto full = std::uint64_t{std::max(health_points, 1u)} * size_milli;
    const auto loss = (std::uint64_t{damage} * kFullCreatureHealth * 1000 + full / 2) / full;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(loss, kFullCreatureHealth));
}

std::uint32_t CreatureHealthAt(const C::CreatureWoundComponent& wound,
                               std::uint64_t tick,
                               const CreatureWoundRules& rules) {
    const auto since = Since(wound, tick);
    if (since <= rules.rest_ticks)
        return wound.health;
    // Long before this many ticks every animal is whole again.
    const auto healing = std::min<std::uint64_t>(since - rules.rest_ticks, kFullCreatureHealth);
    return static_cast<std::uint32_t>(
        std::min<std::uint64_t>(wound.health + healing * rules.heal_per_tick, kFullCreatureHealth));
}

std::uint64_t CreatureFleeUntil(const C::CreatureWoundComponent& wound,
                                std::uint64_t tick,
                                const CreatureWoundRules& rules) {
    return std::min(wound.hit_tick, tick) + rules.flee_ticks;
}

std::uint64_t CreatureCalmUntil(const C::CreatureWoundComponent& wound,
                                std::uint64_t tick,
                                std::uint32_t calm_ticks,
                                const CreatureWoundRules& rules) {
    return CreatureFleeUntil(wound, tick, rules) + calm_ticks;
}

std::uint64_t CreatureId(const entt::registry& registry, entt::entity entity) {
    if (const auto* identity = registry.try_get<C::SimulationIdentityComponent>(entity))
        return identity->id;
    return (std::uint64_t{1} << 40) | entt::to_integral(entity);
}

CreatureHurt HurtCreature(entt::registry& registry,
                          entt::entity entity,
                          std::uint32_t damage,
                          const std::array<float, 2>& from,
                          std::uint64_t tick,
                          const CreatureSpeciesRegistry* species,
                          const CreatureWoundRules& rules) {
    auto* const creature = registry.try_get<C::CreatureComponent>(entity);
    auto* const mortal = registry.try_get<C::MortalComponent>(entity);
    if (!creature || creature->eaten || (mortal && mortal->dead != 0) || damage == 0)
        return CreatureHurt::Nothing;
    const auto* const definition = species ? species->Find(creature->species_id) : nullptr;
    const auto* const genome = registry.try_get<C::CreatureGenomeComponent>(entity);
    const auto loss =
        CreatureHealthLoss(damage,
                           definition ? definition->health_points : kDefaultCreatureHealthPoints,
                           genome ? genome->size_scale : 1.0f);
    auto& wound = registry.get_or_emplace<C::CreatureWoundComponent>(entity);
    const auto health = CreatureHealthAt(wound, tick, rules);
    wound.health = health > loss ? health - loss : 0;
    wound.from_x = from[0];
    wound.from_z = from[1];
    wound.hit_tick = tick;
    wound.flees = tick < CreatureFleeUntil(wound, tick, rules);
    // Startled as if it had met a predator. The herd system spreads it and lets it fade.
    if (auto* alarm = registry.try_get<C::AlarmComponent>(entity))
        alarm->level = 1.0f;
    if (wound.health != 0)
        return CreatureHurt::Wounded;
    // The same marks as in the lifespan step, so a carcass is a carcass however it died.
    registry.remove<C::CreatureWoundComponent>(entity);
    creature->eaten = true;
    if (mortal)
        mortal->dead = 1;
    return CreatureHurt::Killed;
}

void AdvanceCreatureWounds(entt::registry& registry,
                           std::uint64_t tick,
                           const CreatureSpeciesRegistry* species,
                           const CreatureWoundRules& rules) {
    std::vector<entt::entity> healed;
    const auto* admission = registry.ctx().find<CreatureTickAdmission>();
    for (const auto entity : registry.view<C::CreatureWoundComponent>()) {
        if (admission && !admission->Allows(entity) && !admission->AllowsCoarse(entity))
            continue;
        auto& wound = registry.get<C::CreatureWoundComponent>(entity);
        // A world whose clock started again must not wait for the old one.
        wound.hit_tick = std::min(wound.hit_tick, tick);
        wound.flees = tick < CreatureFleeUntil(wound, tick, rules);
        const auto* const creature = registry.try_get<C::CreatureComponent>(entity);
        const auto* const definition =
            creature && species ? species->Find(creature->species_id) : nullptr;
        const auto calm_until =
            definition && definition->attack
                ? CreatureCalmUntil(wound, tick, definition->attack->calm_ticks, rules)
                : std::uint64_t{0};
        if (!creature || creature->eaten ||
            (CreatureHealthAt(wound, tick, rules) == kFullCreatureHealth && tick >= calm_until))
            healed.push_back(entity);
    }
    registry.remove<C::CreatureWoundComponent>(healed.begin(), healed.end());
}

} // namespace luminumbra::ai
