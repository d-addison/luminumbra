#pragma once

#include <cstdint>

namespace Luminumbra::Components {

// One immutable identity per authoritative ECS participant, independent of its roles
// and runtime handle. Assign before admission; copy unchanged when staging the entity.
// Zero is unassigned. Admitted IDs are [1, 2^63); ground objects retain their own id field
// and consume the same ledger allocator. Admitted creatures restore the ID from their owner record.
struct SimulationIdentityComponent {
    std::uint64_t id = 0;
};

// Client-only decoration that lives in the session registry (ambient wildlife, water
// holes, the ant colony). It never takes an identity from the shared cursor and is
// never part of an authoritative hash, save or roster check.
struct ClientDressingTag {};

} // namespace Luminumbra::Components
