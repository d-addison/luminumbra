#pragma once

// sim.fire — deterministic emergent FIRE SPREAD across combustible entities.
//
// MODEL. Each tick, every Burning combustible is a heat SOURCE; every Unburnt
// combustible is a candidate. A candidate ignites when the total heat delivered to
// it (summed over all sources + any IgnitionSourceComponent) meets or exceeds its
// ignition resistance, which rises with moisture and falls with available fuel.
// Heat from a source FALLS OFF with distance (within the source's ignition radius)
// and is BIASED DOWNWIND: the dot of the unit source->candidate direction with the
// wind vector adds (downwind) or subtracts (upwind) heat, so fires run with the
// wind. A Burning cell burns down its burn_ticks_remaining and becomes Burnt
// (inert: stops spreading, can't re-ignite).
//
// DETERMINISM (this changes sim state -> world_hash):
//   * Ordered snapshots fix floating heat accumulation: the legacy path sorts
//     runtime handles; the candidate path orders common simulation identities.
//   * TWO-PHASE:  SNAPSHOTS the burning sources + ignition sources and tallies
//     heat per candidate WITHOUT mutating;  APPLIES ignition / burn-down. So
//     ignition this tick depends only on LAST tick's burning set — the result does
//     not depend on iteration order (a just-ignited cell cannot chain-ignite within
//     the same tick).
//   * Math uses only IEEE basic ops + Luminumbra::DeterministicMath (Sqrt) — NO
//     libm transcendentals, NO wall-clock, NO std::random. Ignition is a pure
//     THRESHOLD COMPARE, so no RNG is required (offset +17 is reserved for an
//     optional stochastic-ignition variant, intentionally NOT used here).
//   * run == replay holds: identical registry + tick + wind -> identical result.
//
// GATING: gated by the presence of CombustibleComponent (+ TransformComponent for
// position). A registry with NO combustibles does ZERO work and mutates nothing, so
// the canonical NetworkStateHash baseline stays byte-identical.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "../components/CombustionComponents.h"
#include "../components/CoreComponents.h"
#include "../core/DeterministicMath.h" // Sqrt (libm-free / IEEE-deterministic)

#include "../simulation/SimulationParticipantOrder.h"
#include "RegionConsumerGate.h"

namespace luminumbra::sim {

namespace Comp = ::Luminumbra::Components;

// Distinct world-seed offset reserved for fire (registry note above). Only used if
// a stochastic-ignition variant is added; the default threshold path needs no RNG.
inline constexpr std::uint64_t kFireSeedOffset = 17ull;

// --- spread tuning (deterministic constants) ---
//   * kFireBaseHeat: heat delivered at zero distance by a fully-burning source.
//   * kFireWindGain: how strongly wind biases heat (added/subtracted via the
//     direction.wind dot product, scaled by source heat).
//   * a candidate's ignition RESISTANCE = kFireIgnitionBase + moisture*kFireMoistureResist,
//     reduced by fuel (dry, fuel-rich cells light easily). When delivered heat >=
//     resistance the cell ignites.
//   * kFireBurnTicks: default burn duration when a cell is ignited by spread.
inline constexpr float kFireBaseHeat = 1.0f;
inline constexpr float kFireWindGain = 0.6f;
inline constexpr float kFireIgnitionBase = 0.25f;
inline constexpr float kFireMoistureResist = 1.5f;  // moisture(0..1) * this -> resistance
inline constexpr float kFireFuelEase = 0.20f;       // fuel(0..1) * this -> resistance reduction
inline constexpr std::uint32_t kFireBurnTicks = 90; // ~3s @ 30Hz

// Prevalidated verb results, sorted by target. An action applies once at the
// due step, never retroactively across an elapsed regional window.
struct FireAction {
    std::uint64_t target;
    std::uint64_t actor;
    bool permitted;
    bool extinguish;
    std::uint16_t heat_milli;
};

struct PropFireInputs {
    const Comp::BurnMaterials* materials = nullptr;
    std::span<const FireAction> actions{};
};

using FireTransition = Comp::FireTransition;

struct FireSpreadStats {
    // Observational candidate-order work only; never saved or hashed.
    std::size_t ordering_visits = 0;
    std::vector<FireTransition> transitions; // ordered prop feedback and support invalidations
    std::size_t prop_neighbor_tests = 0;
    int considered = 0; // combustibles examined this tick
    int ignited = 0;    // Unburnt -> Burning this tick
    int burnt_out = 0;  // Burning -> Burnt this tick
};

struct FireIgnitionSource {
    glm::vec2 position{0.0f};
    float radius = 3.0f;
    float intensity = 1.0f;
    std::uint64_t source_id = 0;
};

// Whether every participant can be ordered by its simulation identity. Entity handles differ
// between a world and its restored copy, and the order decides the last bit of summed heat.
inline bool FireParticipantsIdentified(const entt::registry& reg) {
    const auto identified = [&](auto view) {
        return std::all_of(view.begin(), view.end(), [&](entt::entity entity) {
            const auto* identity = reg.try_get<const Comp::SimulationIdentityComponent>(entity);
            return identity && ::Luminumbra::simulation::IsValidSimulationId(identity->id);
        });
    };
    return identified(reg.view<const Comp::CombustibleComponent>()) &&
           identified(reg.view<const Comp::IgnitionSourceComponent>());
}

namespace fire_detail {
struct PropStep {
    Comp::PropCombustionComponent* prop = nullptr;
    const Comp::BurnMaterial* row = nullptr;
    const FireAction* action = nullptr;
    std::uint64_t id = 0;

    bool Quenched(const Comp::CombustibleComponent& fuel, bool due) const {
        return fuel.moisture_milli == 1000 || (due && action && action->extinguish);
    }
    std::uint16_t Flame(const Comp::CombustibleComponent& fuel) const {
        return static_cast<std::uint16_t>(row->flame_heat_milli * (1000u - fuel.moisture_milli) /
                                          1000u);
    }

    void Advance(Comp::CombustibleComponent& fuel,
                 std::uint64_t tick,
                 bool due,
                 float incoming,
                 std::uint64_t source,
                 FireSpreadStats& stats) const {
        using State = Comp::BurnState;
        const auto before = fuel.state();
        if (before == State::Burnt) {
            if (prop->ember_ticks_remaining != 0)
                --prop->ember_ticks_remaining;
            prop->heat_milli = prop->ember_ticks_remaining == 0 ? 0 : prop->heat_milli / 2;
        } else if (Quenched(fuel, due) ||
                   (before == State::Unburnt && (!prop->ignition_permitted || !fuel.fuel_milli))) {
            fuel.set_state(State::Unburnt);
            fuel.burn_ticks_remaining = 0;
            prop->heat_milli = 0;
        } else if (before == State::Burning) {
            // Difference of cumulative yields retains sub-unit char across short
            // burns and relights, independent of burn rate.
            const auto yield = [&](unsigned remaining) {
                return remaining * row->char_yield_milli / row->capacity_milli;
            };
            const auto previous = fuel.fuel_milli;
            fuel.fuel_milli -= std::min(previous, row->burn_per_tick);
            prop->char_milli = static_cast<std::uint16_t>(
                std::min<unsigned>(row->char_yield_milli,
                                   prop->char_milli + yield(previous) - yield(fuel.fuel_milli)));
            prop->heat_milli = Flame(fuel);
            if (--fuel.burn_ticks_remaining == 0) {
                fuel.set_state(State::Burnt);
                prop->ember_ticks_remaining = row->ember_ticks;
                if (!row->ember_ticks)
                    prop->heat_milli = 0;
                ++stats.burnt_out;
            }
        } else {
            // Quantize the ordered sum once. Saturated fuel absorbs all heat.
            const auto delivered = static_cast<unsigned>(std::min(1.0f, incoming) * 1000.0f + 0.5f);
            prop->heat_milli =
                static_cast<std::uint16_t>(std::min(1000u, delivered + prop->heat_milli / 2u) *
                                           (1000u - fuel.moisture_milli) / 1000u);
            if (prop->heat_milli >= row->resistance_milli) {
                fuel.set_state(State::Burning);
                fuel.burn_ticks_remaining = Comp::BurnDuration(fuel.fuel_milli, *row);
                prop->ignition_source = source;
                ++stats.ignited;
            }
        }
        if (before != fuel.state())
            stats.transitions.push_back({id, tick, ++prop->transition, before, fuel.state()});
    }
};
} // namespace fire_detail

// Heat one Burning source delivers to a candidate at separation `d` (m), with a
// downwind bias. `dir` is the UNIT source->candidate direction in the xz plane (or
// zero if coincident); `wind` is the wind velocity in xz. Within [0, radius] heat
// falls off linearly to zero at the radius; beyond the radius it is zero. The wind
// term adds heat when the candidate is downwind of the source (dir aligned with
// wind) and removes it when upwind. Clamped to >= 0. Pure / libm-free.
inline float FireHeatContribution(
    float d, float radius, const glm::vec2& dir, const glm::vec2& wind, float source_scale) {
    if (radius <= 0.0f || d > radius)
        return 0.0f;
    // Linear distance falloff in [0,1]: 1 at the source, 0 at the radius.
    const float falloff = 1.0f - (d / radius);
    float heat = kFireBaseHeat * falloff * source_scale;
    // Downwind bias: dir . wind (m/s). Positive => candidate is downwind => more heat.
    const float downwind = dir.x * wind.x + dir.y * wind.y;
    heat += kFireWindGain * downwind * falloff * source_scale;
    return heat > 0.0f ? heat : 0.0f;
}

// Advance fire spread by one fixed tick. Pure function of registry state + tick +
// wind (xz). The absolute tick timestamps prop transitions. It has no
// influence on ignition thresholds.
// StableIdentity is selected by session wiring only at authority activation.
// Elapsed opt-in uses right-aligned windows ending at tick, at most 65,536
// deterministic snapshot/apply steps. Wind and persistent ignition sources are
// sampled at due time. Transient external strikes fire ONCE, on the due step.
// Both endpoints must participate in a substep; newly lit fuel spreads next step.
template<bool StableIdentity = false, bool Elapsed = false, typename AdmissionFor = std::nullptr_t>
inline FireSpreadStats
RunFireSpreadOnTick(entt::registry& reg,
                    std::uint64_t tick,
                    glm::vec2 wind_xz = glm::vec2(0.0f),
                    std::span<const FireIgnitionSource> external_sources = {},
                    const ::Luminumbra::world::RegionConsumerGate& gate = {},
                    const AdmissionFor& admission_for = nullptr,
                    PropFireInputs props = {}) {
    FireSpreadStats stats;
    // A typed lookup can retain captured creature ownership without coupling this
    // system to game AI. It returns RegionConsumerGate::Admission for each entity,
    // using the gate for other opt-ins. Calls inline; there is no type erasure.
    const auto admitted = [&](entt::entity entity) {
        if constexpr (std::is_same_v<AdmissionFor, std::nullptr_t>) {
            return gate.AdmissionFor(entity);
        } else {
            return admission_for(entity);
        }
    };
    const auto allows = [&](entt::entity entity) {
        return admitted(entity).allowed;
    };
    const auto elapsed_ticks = [&](entt::entity entity) {
        return admitted(entity).elapsed_ticks;
    };

    auto view = reg.view<Comp::CombustibleComponent, Comp::TransformComponent>();

    // id-ordered entity list so snapshot + apply are order-independent + deterministic.
    std::vector<entt::entity> ents;
    for (auto e : view) {
        if (allows(e) && (!Elapsed || elapsed_ticks(e) != 0)) {
            ents.push_back(e);
        }
    }
    if constexpr (StableIdentity) {
        stats.ordering_visits += ::Luminumbra::simulation::OrderSimulationParticipants(reg, ents);
    } else {
        std::sort(ents.begin(), ents.end(), [](entt::entity a, entt::entity b) {
            return entt::to_integral(a) < entt::to_integral(b);
        });
    }

    std::vector<std::uint32_t> windows;
    std::uint32_t max_steps = ents.empty() ? 0u : 1u;
    if constexpr (Elapsed) {
        // At most one window per admitted combustible; legacy ticks need none.
        windows.reserve(ents.size());
        max_steps = 0;
        for (auto entity : ents) {
            const auto steps = elapsed_ticks(entity);
            if (steps > 65536)
                throw std::invalid_argument("Invalid fire elapsed window");
            windows.push_back(steps);
            max_steps = std::max(max_steps, steps);
        }
    }
    stats.considered = static_cast<int>(ents.size());

    // Validate the entire component projection before spending any fuel. Only
    // stable-identity runs can opt in. Legacy rosters need no projection storage.
    std::vector<fire_detail::PropStep> bindings;
    std::size_t prop_count = 0;
    if (!props.actions.empty() && !props.materials)
        throw std::invalid_argument("Missing fire material resolver");
    for (std::size_t i = 0; i < props.actions.size(); ++i) {
        const auto& action = props.actions[i];
        if ((i && props.actions[i - 1].target >= action.target) || action.heat_milli > 1000 ||
            !::Luminumbra::simulation::IsValidSimulationId(action.actor))
            throw std::invalid_argument("Invalid fire action");
    }
    for (std::size_t i = 0; i < ents.size(); ++i) {
        auto* prop = reg.try_get<Comp::PropCombustionComponent>(ents[i]);
        if (!prop)
            continue;
        if (!StableIdentity || !props.materials ||
            reg.all_of<Comp::IgnitionSourceComponent>(ents[i]))
            throw std::invalid_argument(
                "Prop fire needs stable identity and a single material source");
        const auto* row = props.materials->Resolve(prop->material_id);
        if (!row ||
            !Comp::ValidPropFire(view.get<Comp::CombustibleComponent>(ents[i]), *prop, *row) ||
            prop->transition > std::numeric_limits<std::uint64_t>::max() - 3 ||
            tick < max_steps - 1u)
            throw std::invalid_argument("Invalid prop burn state or material");
        if (bindings.empty())
            bindings.resize(ents.size());
        const auto id = reg.get<Comp::SimulationIdentityComponent>(ents[i]).id;
        const auto action = std::ranges::lower_bound(props.actions, id, {}, &FireAction::target);
        const bool use = action != props.actions.end() && action->target == id && action->permitted;
        bindings[i] = {prop, row, use ? &*action : nullptr, id};
        ++prop_count;
    }
    // A prop may ignite, extinguish on the due step or burn out. No refuelling
    // can occur inside this window.
    stats.transitions.reserve(prop_count * 3);

    struct Source {
        glm::vec2 pos;
        float radius;
        float scale;
        std::uint32_t steps;
        std::uint64_t id;
    };
    // Scratch contains participating sources only, reused across bounded substeps.
    std::vector<Source> ignitions;
    // Explicit ignition sources (e.g. a torch/lightning) act as extra heat emitters.
    {
        auto ig = reg.view<Comp::IgnitionSourceComponent, Comp::TransformComponent>();
        std::vector<entt::entity> igs;
        for (auto e : ig) {
            if (allows(e) && (!Elapsed || elapsed_ticks(e) != 0)) {
                igs.push_back(e);
            }
        }
        if constexpr (StableIdentity) {
            stats.ordering_visits +=
                ::Luminumbra::simulation::OrderSimulationParticipants(reg, igs);
            // Both lists are sorted. Check their shared identity domain in O(P+Q),
            // allowing one entity to carry both roles but refusing a cross-list collision.
            std::size_t combustible = 0;
            std::size_t ignition = 0;
            while (combustible < ents.size() && ignition < igs.size()) {
                ++stats.ordering_visits;
                const auto fuel_id =
                    reg.get<Comp::SimulationIdentityComponent>(ents[combustible]).id;
                const auto source_id = reg.get<Comp::SimulationIdentityComponent>(igs[ignition]).id;
                if (fuel_id == source_id && ents[combustible] != igs[ignition])
                    throw std::logic_error("Duplicate simulation identity across fire roles");
                if (fuel_id <= source_id)
                    ++combustible;
                if (source_id <= fuel_id)
                    ++ignition;
            }
        } else {
            std::sort(igs.begin(), igs.end(), [](entt::entity a, entt::entity b) {
                return entt::to_integral(a) < entt::to_integral(b);
            });
        }
        for (auto e : igs) {
            const auto& src = ig.get<Comp::IgnitionSourceComponent>(e);
            const auto& tf = ig.get<Comp::TransformComponent>(e);
            const std::uint32_t steps = Elapsed ? elapsed_ticks(e) : 1;
            if (steps > 65536)
                throw std::invalid_argument("Invalid fire ignition window");
            ignitions.push_back(
                {glm::vec2(tf.position.x, tf.position.z),
                 src.radius,
                 src.intensity > 0.0f ? src.intensity : 0.0f,
                 steps,
                 StableIdentity ? reg.get<Comp::SimulationIdentityComponent>(e).id : 0});
        }
    }
    for (const FireIgnitionSource& source : external_sources) {
        const ::Luminumbra::Vec3 position{source.position.x, 0.0f, source.position.y};
        if (gate.AllowsPosition(position) &&
            (!Elapsed || gate.ElapsedTicksAtPosition(position) != 0)) {
            ignitions.push_back({source.position,
                                 source.radius,
                                 source.intensity > 0.0f ? source.intensity : 0.0f,
                                 1,
                                 source.source_id});
        }
    }

    constexpr std::size_t max_tests = 512;
    if (prop_count != 0) {
        // Catch-up can change the burning set between substeps. Reserve its
        // worst case up front. For one step charge only actual source pairs
        // during collection, still before applying any mutations.
        if (max_steps > 1 && ents.size() - 1 + ignitions.size() > max_tests / prop_count)
            throw std::length_error("Prop fire neighbour budget exceeded");
        for (const auto& source : ignitions)
            if (source.id >> 63)
                throw std::invalid_argument("Invalid ignition source identity");
    }

    // --- : per Unburnt candidate, tally heat from all sources; ignite on threshold.
    // Burning cells burn down; at zero they become Burnt. We mutate here only (the
    // source snapshot above already captured last-tick's burning set).
    struct Apply {
        entt::entity e;
        bool ignite;    // Unburnt -> Burning
        bool burn_down; // Burning: decrement / transition
        const fire_detail::PropStep* binding = nullptr;
        float heat = 0.0f;
        std::uint64_t source = 0;
    };
    std::vector<Apply> applies;
    std::vector<Source> sources;
    // At most one heat source and one apply per participating combustible, plus
    // the staged ignition list. Validate the sum before reserving; no allocation
    // occurs during snapshot/apply substeps, even as the burning set grows.
    if (ents.size() > sources.max_size() - ignitions.size())
        throw std::length_error("Fire source capacity exceeded");
    sources.reserve(ents.size() + ignitions.size());
    applies.reserve(ents.size());
    for (std::uint32_t remaining = max_steps; remaining > 0; --remaining) {
        sources.clear();
        applies.clear();
        // Snapshot before any mutation: a source exhausting its final burn tick
        // still delivers heat, and an ignition cannot chain within this substep.
        for (std::size_t index = 0; index < ents.size(); ++index) {
            if constexpr (Elapsed) {
                if (windows[index] < remaining)
                    continue;
            }
            const auto entity = ents[index];
            const auto& cb = view.get<Comp::CombustibleComponent>(entity);
            if (cb.state() != Comp::BurnState::Burning)
                continue;
            const auto& tf = view.get<Comp::TransformComponent>(entity);
            float scale = 1.0f;
            if (!bindings.empty() && bindings[index].prop) {
                const auto& binding = bindings[index];
                if (binding.Quenched(cb, remaining == 1))
                    continue;
                scale = static_cast<float>(binding.Flame(cb)) * 0.001f;
            }
            sources.push_back(
                {{tf.position.x, tf.position.z},
                 cb.ignition_radius,
                 scale,
                 1,
                 StableIdentity ? reg.get<Comp::SimulationIdentityComponent>(entity).id : 0});
        }
        for (const auto& source : ignitions) {
            if (source.steps >= remaining)
                sources.push_back(source);
        }

        for (std::size_t index = 0; index < ents.size(); ++index) {
            if constexpr (Elapsed) {
                if (windows[index] < remaining)
                    continue;
            }
            const auto e = ents[index];
            const auto& cb = view.get<Comp::CombustibleComponent>(e);
            const Comp::BurnState st = cb.state();

            const auto* binding = bindings.empty() ? nullptr : &bindings[index];
            if (binding && binding->prop && st != Comp::BurnState::Unburnt) {
                applies.push_back({e, false, false, binding});
                continue;
            }
            if (st == Comp::BurnState::Burnt)
                continue; // inert

            if (st == Comp::BurnState::Burning) {
                applies.push_back({e, /*ignite*/ false, /*burn_down*/ true});
                continue;
            }

            // Unburnt candidate: sum delivered heat from every source.
            const auto& tf = view.get<Comp::TransformComponent>(e);
            const glm::vec2 cpos(tf.position.x, tf.position.z);

            float heat = 0.0f;
            std::uint64_t source_id = 0;
            if (binding && remaining == 1 && binding->action && !binding->action->extinguish) {
                source_id = binding->action->actor;
                heat = static_cast<float>(binding->action->heat_milli) * 0.001f;
            }
            if (binding && binding->prop) {
                if (max_steps == 1 && sources.size() > max_tests - stats.prop_neighbor_tests)
                    throw std::length_error("Prop fire neighbour budget exceeded");
                stats.prop_neighbor_tests += sources.size();
            }
            float strongest = heat;
            for (const Source& s : sources) {
                const glm::vec2 delta = cpos - s.pos;
                const float dx = delta.x, dz = delta.y;
                const float d = ::Luminumbra::DeterministicMath::Sqrt(dx * dx + dz * dz);
                // Unit direction source->candidate (zero if coincident -> no wind bias,
                // pure base heat at d==0).
                glm::vec2 dir(0.0f);
                if (d > 0.0f) {
                    const float inv = 1.0f / d;
                    dir = glm::vec2(dx * inv, dz * inv);
                }
                const float contribution = FireHeatContribution(d, s.radius, dir, wind_xz, s.scale);
                heat += contribution;
                if (binding && binding->prop) {
                    if (contribution > strongest ||
                        (contribution == strongest && s.id < source_id)) {
                        strongest = contribution;
                        source_id = s.id;
                    }
                }
            }
            if (binding && binding->prop) {
                applies.push_back({e, false, false, binding, heat, source_id});
                continue;
            }

            // Ignition resistance: rises with moisture, falls with fuel. Floor at 0.
            float resistance =
                kFireIgnitionBase + cb.moisture() * kFireMoistureResist - cb.fuel() * kFireFuelEase;
            if (resistance < 0.0f)
                resistance = 0.0f;

            // Need some fuel to actually catch (fuel-exhausted cells can't ignite).
            const bool has_fuel = cb.fuel_milli > 0;
            const bool ignite =
                has_fuel && (heat >= resistance) && (resistance > 0.0f || heat > 0.0f);
            if (ignite)
                applies.push_back({e, /*ignite*/ true, /*burn_down*/ false});
        }

        // Apply in id order (applies is already in id order since ents is).
        for (const Apply& a : applies) {
            auto& cb = reg.get<Comp::CombustibleComponent>(a.e);
            if (a.binding) {
                a.binding->Advance(
                    cb, tick - (remaining - 1u), remaining == 1, a.heat, a.source, stats);
            } else if (a.ignite) {
                cb.set_state(Comp::BurnState::Burning);
                cb.burn_ticks_remaining = kFireBurnTicks;
                ++stats.ignited;
            } else if (a.burn_down) {
                if (cb.burn_ticks_remaining > 0)
                    --cb.burn_ticks_remaining;
                if (cb.burn_ticks_remaining == 0) {
                    cb.set_state(Comp::BurnState::Burnt);
                    cb.fuel_milli = 0; // consumed
                    ++stats.burnt_out;
                }
            }
        }
    }

    return stats;
}

} // namespace luminumbra::sim
