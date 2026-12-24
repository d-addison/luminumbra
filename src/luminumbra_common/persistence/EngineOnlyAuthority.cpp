// Engine-only half of SessionAuthority.h. A host without a game owns no plants and no
// creatures, so a save that has them is refused. Ignoring them would lose them on the
// next save.

#include "SessionAuthority.h"

#include "ecs/EntitySnapshot.h"

namespace luminumbra::ai {
struct CreatureSnapshot {};
} // namespace luminumbra::ai

namespace Luminumbra::Persistence {
namespace {
constexpr const char* kPlants = "this engine-only host cannot open a world with plants";
constexpr const char* kCreatures = "this engine-only host cannot open a world with creatures";
} // namespace

bool EncodeSessionPlants(const Ecs::EntityRegistrySnapshot&, std::string&, std::string& error) {
    error = kPlants;
    return false;
}

bool DecodeSessionPlants(const std::string&, Ecs::EntityRegistrySnapshot&, std::string& error) {
    error = kPlants;
    return false;
}

bool ValidateSessionPlants(const Ecs::EntityRegistrySnapshot& plants,
                           const world::ActiveRegionLedger&,
                           const world::GroundObjectStore&,
                           std::string& error) {
    if (plants.entities.empty())
        return true;
    error = kPlants;
    return false;
}

SessionRoster::SessionRoster() = default;
SessionRoster::~SessionRoster() = default;

// Only bounds the read that precedes the refusal.
std::size_t SessionRoster::MaxBytes() {
    return 64u * 1024u * 1024u;
}

bool SessionRoster::Load(const std::string&, std::string& error) {
    error = kCreatures;
    return false;
}

bool SessionRoster::empty() const {
    return true;
}

bool SessionRoster::Validate(const world::ActiveRegionLedger&,
                             const world::GroundObjectStore&,
                             const Ecs::EntityRegistrySnapshot&,
                             std::string& error) const {
    error = kCreatures;
    return false;
}

bool SessionRoster::OwnersPopulated(const world::ActiveRegionLedger&) const {
    return true;
}

void SessionRoster::CollectIds(std::set<std::uint64_t>&) const {}
void SessionRoster::MoveTo(luminumbra::ai::CreatureSnapshot&) {}

} // namespace Luminumbra::Persistence
