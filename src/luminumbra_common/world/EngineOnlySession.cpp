// Engine-only half of SessionContent.h, linked by hosts that carry no game. It never
// reports game content as loaded: a data root that has some is refused, because a
// world identity built without it would be wrong.

#include "SessionContent.h"
#include "WorldgenDependencySnapshot.h"

namespace Luminumbra::World {

SessionSpeciesLoad LoadSessionSpecies(const std::filesystem::path* directory,
                                      const WorldgenFileReader&,
                                      const WorldgenFileStatusReader&) {
    SessionSpeciesLoad load;
    if (directory) {
        load.failed = true;
        load.messages.push_back("this engine-only host cannot load creature species");
    }
    return load;
}

std::optional<std::vector<CapturedSpeciesRow>>
CapturedSpeciesRows(const WorldgenDependencySnapshot&) {
    return std::nullopt;
}

} // namespace Luminumbra::World
