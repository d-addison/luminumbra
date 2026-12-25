#pragma once

// The one place where the engine asks its host product for content it does not own.
// The composed game defines these functions in SessionSpecies.cpp; an engine-only
// host links EngineOnlySession.cpp instead, which refuses to adopt such content.
// Selection happens at link time, so there is no registration or start-up order.

#include "TerrainPresetLoader.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace luminumbra::ai {
class CreatureSpeciesRegistry;
}

namespace Luminumbra::World {

struct SessionSpeciesLoad {
    std::shared_ptr<const luminumbra::ai::CreatureSpeciesRegistry> table;
    std::vector<std::string> messages;
    // The world must be refused; messages say why.
    bool failed = false;
};

// Parses the species directory through the caller's manifest reader, so the session
// keeps the exact bytes its identity was built from. A null directory means the data
// root has none, which is a valid world without species.
[[nodiscard]] SessionSpeciesLoad LoadSessionSpecies(const std::filesystem::path* directory,
                                                    const WorldgenFileReader& read_file,
                                                    const WorldgenFileStatusReader& read_status);

} // namespace Luminumbra::World
