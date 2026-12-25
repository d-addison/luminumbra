// Game half of SessionAuthority.h: plant and creature authority of the composed game.

#include "SessionAuthority.h"

#include "PlantPersistence.h"
#include "WorldSaveService.h"
#include "ai/CreatureBodyCodec.h"
#include "ai/CreaturePersistence.h"

#include <string_view>
#include <utility>

namespace Luminumbra::Persistence {

static_assert(std::string_view(kSessionRosterPath) == luminumbra::ai::kCreaturePath);

bool EncodeSessionPlants(const Ecs::EntityRegistrySnapshot& plants,
                         std::string& bytes,
                         std::string& error) {
    return luminumbra::foliage::EncodePlantSnapshot(plants, bytes, error);
}

bool DecodeSessionPlants(const std::string& bytes,
                         Ecs::EntityRegistrySnapshot& plants,
                         std::string& error) {
    return luminumbra::foliage::DecodePlantSnapshot(bytes, plants, error);
}

bool ValidateSessionPlants(const Ecs::EntityRegistrySnapshot& plants,
                           const world::ActiveRegionLedger& ledger,
                           const world::GroundObjectStore& ground,
                           std::string& error) {
    return luminumbra::foliage::ValidatePlantEntitySnapshot(plants, ledger, ground, error);
}

SessionRoster::SessionRoster()
    : m_snapshot(std::make_unique<luminumbra::ai::CreatureSnapshot>()) {}
SessionRoster::~SessionRoster() = default;

std::size_t SessionRoster::MaxBytes() {
    return luminumbra::ai::kMaxStampedCreatureBytes + luminumbra::ai::kMaxCreatureBodyTotalBytes;
}

bool SessionRoster::Load(const std::string& bytes, std::string& error) {
    return luminumbra::ai::LoadCreatureSnapshot(bytes, *m_snapshot, error, {.bodies = true});
}

bool SessionRoster::empty() const {
    return m_snapshot->entities.empty();
}

bool SessionRoster::Validate(const world::ActiveRegionLedger& ledger,
                             const world::GroundObjectStore& ground,
                             const Ecs::EntityRegistrySnapshot& plants,
                             std::string& error) const {
    return luminumbra::ai::ValidateCreatureSnapshot(*m_snapshot, ledger, ground, plants, error);
}

bool SessionRoster::OwnersPopulated(const world::ActiveRegionLedger& ledger) const {
    for (const auto& entity : m_snapshot->entities) {
        const auto& region = entity.components.at("Region").at("data");
        if (!ledger.records()
                 .at({region.at("owner_x").get<int>(), region.at("owner_z").get<int>()})
                 .populated)
            return false;
    }
    return true;
}

void SessionRoster::CollectIds(std::set<std::uint64_t>& ids) const {
    for (const auto& creature : m_snapshot->entities)
        ids.insert(creature.id);
}

void SessionRoster::MoveTo(luminumbra::ai::CreatureSnapshot& destination) {
    destination = std::move(*m_snapshot);
}

std::string ValidateContainerIdentities(const Containers::ContainerSnapshot& containers,
                                        const world::ActiveRegionLedger& ledger,
                                        const world::GroundObjectStore& ground,
                                        const Ecs::EntityRegistrySnapshot& plants,
                                        const luminumbra::ai::CreatureSnapshot& creatures) {
    std::set<std::uint64_t> ids;
    for (const auto& creature : creatures.entities)
        ids.insert(creature.id);
    return ValidateContainerIdentities(containers, ledger, ground, plants, std::move(ids));
}

} // namespace Luminumbra::Persistence
