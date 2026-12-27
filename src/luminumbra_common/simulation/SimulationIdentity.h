#pragma once

#include "components/SimulationIdentityComponent.h"
#include "world/ActiveRegionLedger.h"

#include <cstdint>
#include <optional>
#include <stdexcept>

#include <entt/entity/registry.hpp>

namespace Luminumbra::simulation {

[[nodiscard]] inline bool IsValidSimulationId(std::uint64_t id) noexcept {
    return id != 0 && id < world::ActiveRegionLedger::kPersistentIdLimit;
}

// Session registries use the ledger even when regional scheduling is disabled.
struct SimulationIdentitySource {
    world::ActiveRegionLedger* ledger;
};
using PlantIdentitySource = SimulationIdentitySource;

// Exhaustion returns nullopt; envelope capacity throws exactly as the shared allocator.
// Allocated IDs stay consumed even if the participant is subsequently destroyed.
[[nodiscard]] inline std::optional<Components::SimulationIdentityComponent>
AllocateSimulationIdentity(world::ActiveRegionLedger& ledger) {
    std::uint64_t id = 0;
    if (!ledger.allocate_persistent_id(id))
        return std::nullopt;
    return Components::SimulationIdentityComponent{.id = id};
}

// Session-only participants consume the same cursor as plants and durable
// creatures. Reserve before creation so exhaustion leaves no half-admitted role.
[[nodiscard]] inline entt::entity CreateSimulationParticipant(entt::registry& registry) {
    const auto* source = registry.ctx().find<SimulationIdentitySource>();
    if (!source || !source->ledger)
        throw std::logic_error("Missing simulation identity allocator");
    const auto identity = AllocateSimulationIdentity(*source->ledger);
    if (!identity)
        throw std::length_error("Simulation identity exhausted");
    const auto entity = registry.create();
    registry.emplace<Components::SimulationIdentityComponent>(entity, *identity);
    return entity;
}

// Client-only decoration: no identity, no cursor use, excluded from authoritative hashes.
[[nodiscard]] inline entt::entity CreateClientDressing(entt::registry& registry) {
    const auto entity = registry.create();
    registry.emplace<Components::ClientDressingTag>(entity);
    return entity;
}

} // namespace Luminumbra::simulation
