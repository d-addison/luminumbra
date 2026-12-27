#pragma once

// What else in the scenery stops a body: the trunks of standing trees, the boulders that no
// kit replaces, and the trunks of grown plants. The shapes start from the same sites and
// recipes as the drawing, so host, guests and picture agree. RockField keeps the kit rocks;
// a column here joins both, and everything that asks for rocks gets these solids too.

#include "RockField.h"
#include "TreeTrunks.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::World {

namespace detail {
// Zero means a tracker needs a rebuild, including when the shared counter wraps.
inline std::uint64_t NextGrownRevision(std::atomic<std::uint64_t>& counter) noexcept {
    auto next = ++counter;
    while (next == 0)
        next = ++counter;
    return next;
}
} // namespace detail

inline constexpr std::size_t kBoulderKinds = 8;
inline constexpr std::size_t kBoulderPoints = 12;
// The corners of the drawn boulder `kind`, before its site scales it. The mesh uses them too.
[[nodiscard]] std::array<glm::vec3, kBoulderPoints> BoulderPoints(std::size_t kind);

// The kit parts that a session collides with. Null where no kit is installed.
struct SolidShapes {
    RockShapes rocks;
    RockShapes trunks; // of the kit's trees, in kit order; null means the built-in trees
};
[[nodiscard]] SolidShapes InstalledSolidShapes(const std::filesystem::path& root);
// What peers compare. Without kit trees it is RockShapesDigest(rocks), as saves know it.
[[nodiscard]] std::uint64_t SolidKitDigest(std::uint64_t rocks, std::uint64_t trunks);

// The trunk of one planted, grown plant. It stands upright.
struct GrownTrunk {
    std::uint64_t id = 0;
    glm::vec3 base{0.0f};
    float radius = 0;
    float height = 0;

    [[nodiscard]] bool valid() const;
    bool operator==(const GrownTrunk&) const = default;
};

// One publication, including both sides of a move and any promotion across the column limit.
// A reader that missed a revision must rebuild from the current scene.
struct GrownChange {
    std::uint64_t previous = 0;
    std::vector<std::pair<int, int>> columns;
    std::vector<::luminumbra::body::RockBox> bounds;

    // Compare the visible grown poses of one column, in their published order.
    void Compare(int x,
                 int z,
                 std::span<const ::luminumbra::body::RockPose> before,
                 std::span<const ::luminumbra::body::RockPose> after);
};

class SceneSolids {
public:
    // Beyond the kit rocks, which have their own limit.
    static constexpr std::size_t kMaxSceneryPerColumn = 32;
    static constexpr std::size_t kMaxGrownPerColumn = 32;

    // A tree or a boulder. `pose.shape` indexes shapes(), and `pose.origin` is in world metres.
    using Stands = std::function<std::vector<::luminumbra::body::RockPose>(int cell_x, int cell_z)>;

    // `stands` gives one 128 m scatter cell and must be a pure function of the world.
    SceneSolids(const SolidShapes& kit, Stands stands);

    // The trees come first, then the boulders.
    [[nodiscard]] static std::uint32_t TreeShape(std::size_t tree) {
        return static_cast<std::uint32_t>(tree);
    }
    [[nodiscard]] static std::uint32_t BoulderShape(std::size_t trees, std::size_t kind) {
        return static_cast<std::uint32_t>(trees + kind);
    }

    // Owner thread only. `rocks` are the kit rocks of the same column, or null. Null when
    // nothing solid stands there. Kit rocks keep their places in front.
    [[nodiscard]] ::luminumbra::body::ColumnRocksPtr
    column(int x, int z, const ::luminumbra::body::ColumnRocksPtr& rocks) const;

    // Replaces the grown plants. Only the columns that change get a new digest, which is what
    // makes physics rebuild them.
    void SetGrown(const std::vector<GrownTrunk>& trunks);
    // The same for some of them. `gone` lists trunks as they were set. Returns how many
    // columns changed. Visits only those columns and leaves the old state intact on failure.
    std::size_t ChangeGrown(std::span<const GrownTrunk> gone, std::span<const GrownTrunk> come);
    // Never 0. A new one after every change, and no two objects ever share one.
    [[nodiscard]] std::uint64_t grown_revision() const {
        return m_grown_revision;
    }
    [[nodiscard]] const GrownChange& grown_change() const {
        return m_grown_change;
    }
    // The bounds of every change after `revision`, appended to `bounds`, for a reader that
    // missed publications. False when the recent history no longer reaches back to it.
    [[nodiscard]] bool GrownBoundsSince(std::uint64_t revision,
                                        std::vector<::luminumbra::body::RockBox>& bounds) const;

    [[nodiscard]] bool has_grown(int x, int z) const {
        return m_grown_columns.contains({x, z});
    }

    // 0 without kit trees.
    [[nodiscard]] std::uint64_t trunk_kit_digest() const {
        return m_kit_trunks;
    }

private:
    [[nodiscard]] const std::vector<::luminumbra::body::RockPose>& scenery(int x, int z) const;

    using Key = std::pair<int, int>;
    using Columns = std::map<Key, std::vector<::luminumbra::body::RockPose>>;
    std::size_t PublishGrown(Columns& staged);
    [[nodiscard]] ::luminumbra::body::RockPose GrownPose(const GrownTrunk& trunk, Key column) const;
    std::shared_ptr<const std::vector<::luminumbra::body::RockShape>> m_shapes;
    std::uint32_t m_first = 0; // kit rocks come before the shapes of this class
    std::uint32_t m_grown_shape = 0;
    std::uint64_t m_digest = 0;
    std::uint64_t m_kit_trunks = 0;
    Stands m_stands;
    std::uint64_t m_grown_revision = 0;
    GrownChange m_grown_change;
    // The changes before m_grown_change, oldest overwritten first. Moves never throw.
    static constexpr std::size_t kGrownHistory = 16;
    std::array<GrownChange, kGrownHistory> m_grown_history;
    std::size_t m_grown_history_next = 0;
    std::size_t m_grown_history_count = 0;
    // Ascending ID in each column, with pose values breaking ties.
    Columns m_grown_columns;
    mutable std::map<Key, std::vector<::luminumbra::body::RockPose>> m_scenery;
    mutable std::map<Key, bool> m_cells;
    mutable std::map<Key, ::luminumbra::body::ColumnRocksPtr> m_columns;
};

using SceneSolidSource =
    std::function<std::shared_ptr<SceneSolids>(const Systems::SHIELD_WorldSystem&)>;
// Builds the solids of a world from the sites that the client draws.
[[nodiscard]] SceneSolidSource WorldSceneSolids(SolidShapes kit);

} // namespace Luminumbra::World
