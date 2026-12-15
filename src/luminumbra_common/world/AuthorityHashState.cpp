#include "AuthorityHashState.h"

#include "../fields/EnergyFieldState.h"

namespace Luminumbra::world {
namespace {
using Energy = luminumbra::fields::EnergyFieldState;

void AppendU64(std::string& bytes, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
}
} // namespace

std::string AuthorityHashState::FoldEcology(std::string_view base) const {
    if (ecology.empty())
        return std::string(base);
    return Persistence::StableChecksum(std::string(base) + ecology + pending_events +
                                       pending_deposits);
}

std::string AuthorityHashState::EnergyHash(const Energy& energy, std::string_view deposits) {
    auto bytes = energy.CanonicalRegionalBytes();
    bytes += deposits;
    return bytes.empty() ? std::string{} : Persistence::StableChecksum(bytes);
}

std::optional<std::uint64_t> FrozenAuthority::Stamp(const ActiveRegionLedger& ledger,
                                                    RegionKey key) {
    const auto record = ledger.records().find(key);
    if (record == ledger.records().end() || record->second.state != RegionState::Frozen ||
        record->second.wake_pending)
        return std::nullopt;
    return record->second.frozen_digest;
}

void FrozenAuthority::Project(RegionKey key,
                              Persistence::RegionDigestInputs& inputs,
                              std::string_view creature_bytes) const {
    inputs.ground_object_bytes = ground.region_bytes(key);
    auto& bytes = inputs.field_page_bytes;
    bytes = fields.region_bytes(key);
    if (!creature_bytes.empty()) {
        bytes += "|creatures:";
        bytes += creature_bytes;
    }
    if (energy)
        bytes += energy->RegionBytes(key);
    const auto debt = ledger.water_debts().find(key);
    if (debt != ledger.water_debts().end()) {
        bytes += "|water_debt:";
        AppendU64(bytes, debt->second);
    }
    const auto age = ledger.energy_ages().find(key);
    if (age != ledger.energy_ages().end()) {
        bytes += "|energy_age:";
        AppendU64(bytes, age->second);
    }
}
} // namespace Luminumbra::world
