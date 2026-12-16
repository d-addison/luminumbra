#pragma once

#include "../fields/EnergyFieldState.h"
#include "../simulation/SimulationEventBus.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Persistence {

// SPN1 owns general deliveries and retained field input. The ground member
// continues to own its notifications. Both share one sequence allocator.
struct SimulationPendingState {
    using Energy = luminumbra::fields::EnergyFieldState;
    using Bus = luminumbra::simulation::OrderedEventBus;
    static constexpr const char* kMember = "chunks/region/simulation-pending.spn";
    static constexpr std::size_t kMaxFileBytes = 64u * 1024u * 1024u;

    std::uint64_t next_sequence = 0;
    std::vector<luminumbra::simulation::SimulationEvent> events;
    int channels = 0;
    std::vector<Energy::RegionalDeposit> deposits;

    [[nodiscard]] static SimulationPendingState capture(const Bus& bus, const Energy* energy);
    [[nodiscard]] static SimulationPendingState capture_energy(const Energy* energy);
    [[nodiscard]] std::string event_bytes() const;
    [[nodiscard]] std::string deposit_bytes() const;
    [[nodiscard]] std::string encode() const;
    static bool decode(std::string_view bytes, SimulationPendingState& out, std::string& error);
};
} // namespace Luminumbra::Persistence
