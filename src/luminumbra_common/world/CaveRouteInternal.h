#pragma once

#include "CaveRoute.h"
#include "body/CollisionView.h"

#include <cstdint>
#include <vector>

namespace Luminumbra::World::Caves {

struct Grid {
    int x = 0;
    int z = 0;
    int side = 0;
    std::vector<std::int32_t> bed;
    std::vector<std::int32_t> depth;
    bool operator==(const Grid&) const = default;
};

struct Snapshot {
    IVec3 origin{};
    ::luminumbra::body::PreparedCollisionView view;
    std::shared_ptr<const Systems::SHIELD_WorldSystem> sampler;
    std::vector<Grid> water;
    std::vector<IVec2> edited;
};

CaveRoute Derive(const Snapshot& snapshot);

} // namespace Luminumbra::World::Caves
