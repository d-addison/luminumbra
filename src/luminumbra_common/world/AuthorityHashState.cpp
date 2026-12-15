#include "AuthorityHashState.h"

#include "../ai/CreaturePersistence.h"
#include "../persistence/PlantPersistence.h"
#include "../persistence/SimulationPendingState.h"
#include "../persistence/WorldClockAuthority.h"
#include "GameSession.h"

#include <map>
#include <stdexcept>
#include <utility>

namespace Luminumbra::world {
namespace {
using Pending = Persistence::SimulationPendingState;
using Energy = luminumbra::fields::EnergyFieldState;

void AppendU64(std::string& bytes, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
}

RegionKey Owner(const IVec3& coords) {
    RegionKey key;
    Persistence::WorldSaveService::region_coords_for_chunk(coords, key.x, key.z);
    return key;
}
} // namespace

AuthorityHashState AuthorityHashState::Capture(const GameSession& session) {
    AuthorityHashState result;
    if (!session.ActiveRegionsEnabled())
        return result;
    result.ecology = Persistence::WorldClockAuthority::CanonicalBytes(session.GetWorldClock()) +
                     session.GetActiveRegionLedger().canonical_bytes() +
                     session.GetGroundObjects().canonical_bytes() +
                     session.CaptureGroundNotifications().canonical_bytes() +
                     session.GetFieldPages().canonical_bytes();
    // The growth slot alone excludes inherited genes and durable owner stamps.
    // Use persistent IDs, never the transient registry handle, for these plants.
    const auto& registry = session.GetRegistry();
    if (luminumbra::foliage::HasPersistentPlantIdentity(registry)) {
        Ecs::EntityRegistrySnapshot plants;
        std::string error;
        if (!luminumbra::foliage::BuildPlantEntitySnapshot(registry, plants, error))
            throw std::runtime_error(error);
        result.ecology +=
            "|regional_plants:v1:" + Ecs::SerializeEntityRegistrySnapshotJson(std::move(plants));
    }
    const auto pending =
        Pending::capture(session.GetSimulationEventBus(), session.GetEnergyFieldState());
    // The ground projection already carries the shared cursor, even on exhaustion.
    if (!pending.events.empty())
        result.pending_events = pending.event_bytes();
    if (!pending.deposits.empty())
        result.pending_deposits = pending.deposit_bytes();
    return result;
}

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

void FrozenAuthority::Adopt(ActiveRegionLedger& candidate,
                            const GroundObjectStore& objects,
                            const FieldPageState& pages,
                            const Energy* values,
                            const luminumbra::ai::CreatureSnapshot& creatures,
                            const std::filesystem::path& directory,
                            bool indexed,
                            const WorldStreamingState& chunks,
                            std::span<const IVec3> durable,
                            const std::stop_token& stop) {
    if (!candidate.needs_frozen_projection_adoption())
        return;
    const FrozenAuthority authority{candidate, objects, pages, values};
    // Index the validated candidate once. A legacy save may contain disk-only
    // chunks that were intentionally excluded from the boot residency set.
    std::map<RegionKey, Persistence::RegionDigestInputs> inputs;
    for (const auto& chunk : chunks.snapshot_chunks())
        if (chunk)
            inputs[Owner(chunk->get_coords())].live.push_back(chunk);
    for (const auto& coords : durable)
        inputs[Owner(coords)].durable.push_back(coords);
    std::map<RegionKey, luminumbra::ai::CreatureSnapshot> by_owner;
    for (const auto& creature : creatures.entities) {
        const auto& owner = creature.components.at("Region").at("data");
        by_owner[{owner.at("owner_x").get<int>(), owner.at("owner_z").get<int>()}]
            .entities.push_back(creature);
    }
    Persistence::RegionDigestOperation operation(directory, indexed);
    candidate.adopt_frozen_projection([&](RegionKey key) {
        if (stop.stop_requested())
            throw std::runtime_error("Saved-world validation cancelled.");
        auto& region = inputs[key];
        region.require_index = indexed;
        const auto found = by_owner.find(key);
        authority.Project(key,
                          region,
                          found == by_owner.end()
                              ? std::string{}
                              : luminumbra::ai::SerializeCreatureSnapshot(found->second));
        return operation.digest(key, region);
    });
}
} // namespace Luminumbra::world
