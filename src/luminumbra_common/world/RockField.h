#pragma once

// Authoritative kit rocks. A host and its clients build the same field from the same
// installed kit and the same scatter, so a rock blocks where it is drawn. A world
// without a field has no rock collision, and its hashes and saves do not change.

#include "../body/RockSolids.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::World {

using RockShapes = std::shared_ptr<const std::vector<::luminumbra::body::RockShape>>;

// The collision proxies of every part that the packs' kit.json files list as rocks, in
// list order. The packs must be verified already. Null when no pack has rocks. Throws
// std::invalid_argument or std::runtime_error when a pack does not match its contract.
[[nodiscard]] RockShapes LoadRockShapes(std::span<const std::filesystem::path> packs);

// Identifies a set of shapes, in order. 0 without shapes, and never 0 with some.
[[nodiscard]] std::uint64_t RockShapesDigest(const RockShapes& shapes);

// Which kit rock, if any, stands on a scattered terrain point. Drawing and collision both
// use this. One point in four gets a kit rock.
struct RockChoice {
    std::uint64_t id = 0;
    std::uint32_t shape = 0;
    double yaw = 0;
    double scale = 1;
    double sink = 0; // the part origin lies this far below the point
};
[[nodiscard]] std::uint64_t RockId(const glm::vec3& surface);
[[nodiscard]] std::optional<RockChoice>
ChooseRock(const glm::vec3& surface, std::span<const ::luminumbra::body::RockShape> shapes);

class RockField {
public:
    static constexpr std::size_t kMaxPerColumn = 32;

    // Terrain points of the scattered rocks in a 16 m column. Points of other columns
    // are ignored, so a scatter with larger cells may return a whole cell. Must be a
    // pure function of the world.
    using Sites = std::function<std::vector<glm::vec3>(int column_x, int column_z)>;

    RockField(RockShapes shapes, Sites sites);

    // Owner thread only. Null when no rock stands in the column.
    [[nodiscard]] ::luminumbra::body::ColumnRocksPtr column(int x, int z) const;
    // Peers must agree on this before they share a simulation.
    [[nodiscard]] std::uint64_t shapes_digest() const {
        return m_digest;
    }

private:
    RockShapes m_shapes;
    Sites m_sites;
    std::uint64_t m_digest = 0;
    mutable std::map<std::pair<int, int>, ::luminumbra::body::ColumnRocksPtr> m_columns;
};

} // namespace Luminumbra::World
