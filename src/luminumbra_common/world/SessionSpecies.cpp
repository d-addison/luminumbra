// Game half of SessionContent.h: the creature species table of the composed game.

#include "../ai/CreatureSpeciesRegistry.h"
#include "SessionContent.h"
#include "WorldgenDependencySnapshot.h"

#include <utility>

namespace Luminumbra::World {

SessionSpeciesLoad LoadSessionSpecies(const std::filesystem::path* directory,
                                      const WorldgenFileReader& read_file,
                                      const WorldgenFileStatusReader& read_status) {
    SessionSpeciesLoad load;
    auto species = std::make_shared<luminumbra::ai::CreatureSpeciesRegistry>();
    if (directory) {
        bool rejected_attack = false;
        species->LoadFromDirectory(
            *directory, load.messages, read_file, &load.failed, read_status, &rejected_attack);
        load.failed = load.failed || rejected_attack;
    }
    load.table = std::move(species);
    return load;
}

std::optional<std::vector<CapturedSpeciesRow>>
CapturedSpeciesRows(const WorldgenDependencySnapshot& snapshot) {
    if (!snapshot.species_table)
        return std::nullopt;
    std::vector<CapturedSpeciesRow> rows;
    rows.reserve(snapshot.species_table->size());
    for (const auto& species : snapshot.species_table->all())
        rows.push_back({species.id, species.species_id()});
    return rows;
}

} // namespace Luminumbra::World
