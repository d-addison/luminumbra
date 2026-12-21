#pragma once

#include "MeshLod.h"

#include <glm/vec3.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <map>

namespace Luminumbra::Rendering {

struct ClusterProxy {
    StaticDraw draw;
    float max_deviation_m = 0;

    // Canonical little-endian bake, independent of resource handles and scene revisions.
    std::vector<std::uint8_t> Bytes() const;
};

// CPU-only import of validated, placed static primitives. Refuse a budget that would
// discard a member, so the caller can keep submitting the original parts.
std::optional<ClusterProxy> BuildClusterProxy(std::span<const StaticDraw* const> parts,
                                              std::size_t triangleBudget);

class ClusterLod {
public:
    explicit ClusterLod(std::size_t triangleBudget = Authoring::kLod4MaxTriangles)
        : budget(triangleBudget) {}

    // Immutable snapshots are the change notification, including replacement of an
    // intact part by its fracture geometry under the same instance ID.
    void Import(std::shared_ptr<const StaticDrawSnapshot> placed);
    bool HasParts() const {
        return source && !source->draws.empty();
    }
    std::shared_ptr<const StaticDrawSnapshot> Select(const LodView& view, glm::vec3 eye);

private:
    struct Cell {
        std::vector<std::size_t> members;
        std::optional<ClusterProxy> proxy;
        int history = -1;
    };
    std::size_t budget;
    std::map<std::array<double, 3>, Cell> cells;
    std::shared_ptr<const StaticDrawSnapshot> source, selected;
};

} // namespace Luminumbra::Rendering
