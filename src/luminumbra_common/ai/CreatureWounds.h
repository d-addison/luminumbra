#pragma once

// What a hit does to an animal: it loses health, runs from the place the hit came from, heals
// when it is left alone, and dies through the same marks as an animal that dies of age. Health
// is a share of the animal's own full health, in whole millionths. An animal that was never
// hurt has no CreatureWoundComponent, so a world without fights is exactly as before.

#include "../components/CreatureComponents.h"
#include "DistantContentLimits.h"

#include <array>
#include <cstdint>
#include <entt/entity/registry.hpp>

namespace luminumbra::ai {

class CreatureSpeciesRegistry;

inline constexpr std::uint32_t kFullCreatureHealth = 1'000'000;
// Damage points that empty an animal whose species file names no number.
inline constexpr std::uint32_t kDefaultCreatureHealthPoints = 100;

// Ticks at 30 per second.
struct CreatureWoundRules {
    std::uint64_t flee_ticks = 10 * 30;
    std::uint64_t rest_ticks = 30 * 30; // without a hit, before healing starts
    std::uint32_t heal_per_tick = 111;  // from nothing to full in about five minutes
};

// The share of its health one hit takes from an animal of this toughness and size.
[[nodiscard]] std::uint32_t
CreatureHealthLoss(std::uint32_t damage, std::uint32_t health_points, float size_scale);

// Health at `tick`. Healing is worked out from the tick of the last hit, so an animal in the
// distant tier heals at the same rate without a step of its own.
[[nodiscard]] std::uint32_t
CreatureHealthAt(const Luminumbra::Components::CreatureWoundComponent& wound,
                 std::uint64_t tick,
                 const CreatureWoundRules& rules = {});

// First tick at which it stops running. A restarted clock treats the hit as fresh.
[[nodiscard]] std::uint64_t
CreatureFleeUntil(const Luminumbra::Components::CreatureWoundComponent& wound,
                  std::uint64_t tick,
                  const CreatureWoundRules& rules = {});

// First tick at which a wounded hunter may notice a player again.
[[nodiscard]] std::uint64_t
CreatureCalmUntil(const Luminumbra::Components::CreatureWoundComponent& wound,
                  std::uint64_t tick,
                  std::uint32_t calm_ticks,
                  const CreatureWoundRules& rules = {});

// The number of a creature in combat, for example CombatTarget::id. Persistent creatures have a
// stable one. The others exist only in this session, so their handle is enough.
[[nodiscard]] std::uint64_t CreatureId(const entt::registry& registry, entt::entity entity);

enum class CreatureHurt : std::uint8_t {
    Nothing,
    Wounded,
    Killed
};

// One hit. `from` is the place it came from, in metres. A carcass and a hit without damage
// change nothing.
CreatureHurt HurtCreature(entt::registry& registry,
                          entt::entity entity,
                          std::uint32_t damage,
                          const std::array<float, 2>& from,
                          std::uint64_t tick,
                          const CreatureSpeciesRegistry* species,
                          const CreatureWoundRules& rules = {});

// Before the brain step: says who still runs, and forgets wounds once healed and past any
// hunter calm period.
void AdvanceCreatureWounds(entt::registry& registry,
                           std::uint64_t tick,
                           const CreatureSpeciesRegistry* species = nullptr,
                           const CreatureWoundRules& rules = {});

} // namespace luminumbra::ai
