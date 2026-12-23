#pragma once

#include "luminumbra/core/Types.h"

#include <array>
#include <string>

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Server {

// The centre node belongs to both chunks. Read both copies, plus two interior
// nodes on each side, in increasing world X order.
struct TerrainEditSamples {
    std::array<float, 6> sdf{};
    std::array<u8, 6> materials{};
    bool operator==(const TerrainEditSamples&) const = default;
};

struct TerrainEditCheckpoint {
    std::string world_hash;
    std::string terrain;
    TerrainEditSamples samples;
};

struct TerrainEditRoster {
    IVec3 center{};
    TerrainEditCheckpoint initial;
    TerrainEditCheckpoint dig;
    TerrainEditCheckpoint fill;
    TerrainEditCheckpoint material;

    [[nodiscard]] TerrainEditSamples Observe(world::GameSession& session,
                                             bool require_edit = true) const;
};

} // namespace Luminumbra::Server
