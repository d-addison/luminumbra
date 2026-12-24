#pragma once

// A one-metre copy of the terrain around the listener, for sound only.
//
// The game's owner thread builds it brick by brick from terrain chunks. A built
// grid never changes, so workers can trace it while the owner prepares the next.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::Audio {

// One terrain chunk. A cell is 0 when open, otherwise a MaterialType id.
struct AcousticBrick {
    static constexpr int kSide = 16;
    static constexpr std::size_t kCells = std::size_t{kSide} * kSide * kSide;
    std::array<std::uint8_t, kCells> cells{};
    bool empty = true; // Every cell is open; lets rays skip the brick.

    [[nodiscard]] static constexpr std::size_t Index(int x, int y, int z) {
        return static_cast<std::size_t>(x + kSide * (y + kSide * z));
    }
};

struct AcousticHit {
    float distance = 0.0f;
    glm::vec3 normal{0.0f};
    std::uint8_t material = 0;
};

class AcousticGrid {
public:
    static constexpr int kBricksPerSide = 5;
    static constexpr int kSide = kBricksPerSide * AcousticBrick::kSide; // 80 m
    static constexpr std::size_t kBricks =
        std::size_t{kBricksPerSide} * kBricksPerSide * kBricksPerSide;
    static constexpr std::size_t kCells = std::size_t{kSide} * kSide * kSide;

    glm::ivec3 origin{0}; // World cell of the lowest corner.
    // Null bricks are not loaded yet and count as open.
    std::array<std::shared_ptr<const AcousticBrick>, kBricks> bricks{};
    std::uint64_t revision = 0;

    [[nodiscard]] static constexpr bool Contains(const glm::ivec3& local) {
        return local.x >= 0 && local.y >= 0 && local.z >= 0 && local.x < kSide && local.y < kSide &&
               local.z < kSide;
    }
    [[nodiscard]] static constexpr std::size_t CellIndex(const glm::ivec3& local) {
        return static_cast<std::size_t>(local.x + kSide * (local.y + kSide * local.z));
    }
    // Material at a cell counted from `origin`. Open outside the grid.
    [[nodiscard]] std::uint8_t At(const glm::ivec3& local) const;
    [[nodiscard]] glm::ivec3 LocalCell(const glm::vec3& world) const;

    // First solid cell along a unit direction. A ray that starts inside solid
    // ground first leaves it. Cost is bounded by the grid size.
    [[nodiscard]] std::optional<AcousticHit>
    Raycast(const glm::vec3& from, const glm::vec3& direction, float max_distance) const;

    // Metres of solid ground between two points, summed by material id.
    // Ids above the table share its last entry.
    static constexpr std::size_t kMaterials = 8;
    [[nodiscard]] std::array<float, kMaterials> SolidLength(const glm::vec3& from,
                                                            const glm::vec3& to) const;

    // The nearest open cell within two cells, for sounds that sit on the ground.
    [[nodiscard]] std::optional<glm::ivec3> OpenCellNear(const glm::vec3& world) const;
};

// Where the grid gets its terrain. Owner thread only.
class IAcousticTerrain {
public:
    virtual ~IAcousticTerrain() = default;
    // Changes when the terrain belongs to another world. The grid then forgets every brick.
    [[nodiscard]] virtual std::uint64_t World() const {
        return 0;
    }
    // Changes whenever the brick's cells may have changed. Empty: not loaded.
    [[nodiscard]] virtual std::optional<std::uint64_t> Revision(const glm::ivec3& brick) = 0;
    // False leaves the previous cells in place, to be tried again.
    [[nodiscard]] virtual bool Fill(const glm::ivec3& brick,
                                    std::array<std::uint8_t, AcousticBrick::kCells>& cells) = 0;
};

// Keeps the grid centred on the listener. Every update checks each brick's
// revision and rebuilds at most `max_fills`, nearest first, so one dig is copied
// in the update that sees it and a long walk is spread over several.
class AcousticGridBuilder {
public:
    static constexpr std::size_t kDefaultFills = 4;

    // Returns a new grid when anything changed, otherwise null.
    [[nodiscard]] std::shared_ptr<const AcousticGrid> Update(const glm::vec3& listener,
                                                             IAcousticTerrain& terrain,
                                                             std::size_t max_fills = kDefaultFills);
    [[nodiscard]] std::size_t last_fills() const {
        return last_fills_;
    }

private:
    struct Slot {
        glm::ivec3 brick{0};
        std::uint64_t revision = 0;
        std::shared_ptr<const AcousticBrick> cells;
    };
    std::array<Slot, AcousticGrid::kBricks> slots_{};
    glm::ivec3 centre_{0};
    bool placed_ = false;
    std::uint64_t world_ = 0;
    std::uint64_t revision_ = 0;
    std::size_t last_fills_ = 0;
};

// Converts one chunk's 17x17x17 corner densities (negative is solid) to cells.
// Authored materials win; other ground is soil down to three metres below
// `heights` (17x17 surface heights, may be empty) and stone further down.
[[nodiscard]] bool AcousticCellsFromDensity(std::span<const float> density,
                                            std::span<const std::uint8_t> materials,
                                            std::span<const float> heights,
                                            int brick_y,
                                            std::array<std::uint8_t, AcousticBrick::kCells>& cells);

} // namespace Luminumbra::Client::Audio
