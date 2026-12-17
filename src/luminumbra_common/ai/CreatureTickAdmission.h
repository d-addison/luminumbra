#pragma once

#include "../components/CreatureComponents.h"
#include "../systems/RegionConsumerGate.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/registry.hpp>
#include <entt/entity/storage.hpp>

namespace luminumbra::ai {

// Reused tick-local decisions for the creature roster, captured before any movement.
// Storage retains its pages across captures; lookup is constant time per participant.
// The elapsed value belongs to the pre-movement owner, just like boolean admission.
// Coarse offspring are deferred. Uncaptured legacy births retain one current tick.
// Other entity kinds retain their existing scheduling. This cache is neither saved nor hashed.
class CreatureTickAdmission {
public:
    void Capture(const entt::registry& registry,
                 const ::Luminumbra::world::RegionConsumerGate& gate,
                 const ::Luminumbra::world::ActiveRegionLedger* ledger = nullptr) {
        namespace C = ::Luminumbra::Components;
        m_entries.clear();
        for (const auto entity : registry.view<const C::CreatureComponent>()) {
            const auto* owner = registry.try_get<C::CreatureRegionComponent>(entity);
            const auto* tier = registry.try_get<C::CreatureCoarseComponent>(entity);
            const bool full = !tier || tier->tier == C::CreatureTier::Full;
            const auto window =
                owner ? OwnerWindow(*owner, gate, ledger) : gate.AdmissionFor(entity);
            const auto mode = !window.allowed ? Mode::Suspended : full ? Mode::Full : Mode::Coarse;
            m_entries.emplace(entity, mode, mode == Mode::Full ? window.elapsed_ticks : 0u);
        }
    }

    // Perception, planning, flocking, steering and full lifecycle consumers
    // share this decision for both actors and the sources they can observe.
    [[nodiscard]] bool Allows(entt::entity entity) const {
        return !m_entries.contains(entity) || m_entries.get(entity).mode == Mode::Full;
    }

    [[nodiscard]] bool AllowsCoarse(entt::entity entity) const {
        return m_entries.contains(entity) && m_entries.get(entity).mode == Mode::Coarse;
    }

    void DeferNewborn(entt::entity entity) {
        m_entries.emplace(entity, Mode::Suspended, 0u);
    }

    // Uncaptured newborns and non-creature opt-ins can consume only the current tick.
    // EnTT membership includes the generation, so a reused handle cannot inherit history.
    [[nodiscard]] std::uint32_t ElapsedTicks(entt::entity entity) const {
        return m_entries.contains(entity) ? m_entries.get(entity).elapsed_ticks : 1;
    }

    // Called after this tick's consumers, before a captured owner is destroyed.
    void Forget(entt::entity entity) {
        m_entries.remove(entity);
    }

    // Const diagnostic: number of creature owners visited by the latest capture.
    [[nodiscard]] std::size_t owner_visits() const {
        return m_entries.size();
    }

private:
    // Durable creatures use the sealed scheduler tick. Deferred plant work
    // and plant resume windows never create additional creature cadences.
    static ::Luminumbra::world::RegionConsumerGate::Admission
    OwnerWindow(const ::Luminumbra::Components::CreatureRegionComponent& owner,
                const ::Luminumbra::world::RegionConsumerGate& gate,
                const ::Luminumbra::world::ActiveRegionLedger* ledger) {
        namespace W = ::Luminumbra::world;
        const W::RegionKey key{owner.owner_x, owner.owner_z};
        if (!ledger)
            return gate.AdmissionForOwner(key);
        const auto& record = ledger->records().at(key);
        const auto tick = ledger->tick();
        const auto stamp = owner.region_stamp;
        const auto shift = record.cadence_shift;
        const bool due = record.state != W::RegionState::Frozen && record.last_ticked == tick;
        // Different phases can be due in the same absolute window after a transfer.
        const bool fresh = stamp < tick && (!stamp || (stamp >> shift) < (tick >> shift));
        return {due && fresh, 1u};
    }

    enum class Mode : std::uint8_t {
        Suspended,
        Full,
        Coarse
    };
    struct Entry {
        Mode mode;
        std::uint32_t elapsed_ticks;
    };
    entt::storage<Entry> m_entries;
};

// Optional elapsed opt-in for state assignments. With no elapsed gate, preserve the
// legacy boolean contract (including an allowed zero window). Captured creature owners
// survive movement; uncaptured newborns keep the cache's single current tick. Other
// opted-in entities resolve their own regional owner rather than the cache's fallback.
[[nodiscard]] inline bool
AllowsElapsedParticipant(const entt::registry& registry,
                         entt::entity entity,
                         const CreatureTickAdmission* admission,
                         const ::Luminumbra::world::RegionConsumerGate* elapsed_gate) {
    if (admission && !admission->Allows(entity)) {
        return false;
    }
    if (!elapsed_gate) {
        return true;
    }
    if (admission && registry.all_of<::Luminumbra::Components::CreatureComponent>(entity)) {
        return admission->ElapsedTicks(entity) != 0;
    }
    return elapsed_gate->ElapsedTicks(entity) != 0;
}

} // namespace luminumbra::ai
