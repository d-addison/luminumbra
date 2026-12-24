#include "AcousticGrid.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Client::Audio {
namespace {

constexpr int kSide = AcousticBrick::kSide;
constexpr std::uint8_t kStone = 1; // MaterialType::Stone
constexpr std::uint8_t kSoil = 2;  // MaterialType::Soil

int FloorDiv(int value, int by) {
    return value >= 0 ? value / by : -((by - 1 - value) / by);
}

std::size_t BrickIndex(const glm::ivec3& local) {
    constexpr int n = AcousticGrid::kBricksPerSide;
    return static_cast<std::size_t>(local.x + n * (local.y + n * local.z));
}

// Visits the cells a segment crosses, in order. Visit returns false to stop.
// Arguments: cell, distance where the segment enters it, axis crossed (-1 for the
// first cell), distance where it leaves.
template<typename Visit>
void Walk(const AcousticGrid& grid,
          const glm::vec3& from,
          const glm::vec3& direction,
          float max_distance,
          Visit&& visit) {
    constexpr float kFar = std::numeric_limits<float>::infinity();
    const glm::vec3 start = from - glm::vec3(grid.origin);
    glm::ivec3 cell = glm::ivec3(glm::floor(start));
    glm::ivec3 step{0};
    glm::vec3 next{kFar};
    glm::vec3 delta{kFar};
    for (int axis = 0; axis < 3; ++axis) {
        const float d = direction[axis];
        if (std::abs(d) < 1e-9f)
            continue;
        step[axis] = d > 0.0f ? 1 : -1;
        delta[axis] = std::abs(1.0f / d);
        const float edge = static_cast<float>(cell[axis] + (d > 0.0f ? 1 : 0));
        next[axis] = (edge - start[axis]) / d;
    }
    float entered = 0.0f;
    int crossed = -1;
    // Three crossings per cell of width is the most a ray can make in the grid.
    for (int count = 0; count < 3 * AcousticGrid::kSide + 3; ++count) {
        if (!AcousticGrid::Contains(cell))
            return;
        const int axis = next.x <= next.y ? (next.x <= next.z ? 0 : 2) : (next.y <= next.z ? 1 : 2);
        const float leaves = std::min(next[axis], max_distance);
        if (!visit(cell, entered, crossed, leaves) || next[axis] >= max_distance)
            return;
        entered = next[axis];
        crossed = axis;
        cell[axis] += step[axis];
        next[axis] += delta[axis];
    }
}

} // namespace

std::uint8_t AcousticGrid::At(const glm::ivec3& local) const {
    if (!Contains(local))
        return 0;
    const auto& brick = bricks[BrickIndex(local / AcousticBrick::kSide)];
    if (!brick || brick->empty)
        return 0;
    const glm::ivec3 inner = local % AcousticBrick::kSide;
    return brick->cells[AcousticBrick::Index(inner.x, inner.y, inner.z)];
}

glm::ivec3 AcousticGrid::LocalCell(const glm::vec3& world) const {
    return glm::ivec3(glm::floor(world - glm::vec3(origin)));
}

std::optional<AcousticHit>
AcousticGrid::Raycast(const glm::vec3& from, const glm::vec3& direction, float max_distance) const {
    std::optional<AcousticHit> hit;
    bool buried = true;
    Walk(*this,
         from,
         direction,
         max_distance,
         [&](const glm::ivec3& cell, float at, int axis, float) {
             const std::uint8_t material = At(cell);
             if (material == 0) {
                 buried = false;
                 return true;
             }
             if (buried)
                 return true;
             AcousticHit found{at, glm::vec3(0.0f), material};
             found.normal[axis] = direction[axis] > 0.0f ? -1.0f : 1.0f;
             hit = found;
             return false;
         });
    return hit;
}

std::array<float, AcousticGrid::kMaterials> AcousticGrid::SolidLength(const glm::vec3& from,
                                                                      const glm::vec3& to) const {
    std::array<float, kMaterials> lengths{};
    const glm::vec3 offset = to - from;
    const float distance = glm::length(offset);
    if (distance < 1e-4f)
        return lengths;
    Walk(*this,
         from,
         offset / distance,
         distance,
         [&](const glm::ivec3& cell, float enters, int, float leaves) {
             if (const std::uint8_t material = At(cell))
                 lengths[std::min<std::size_t>(material, kMaterials - 1)] +=
                     std::max(leaves - enters, 0.0f);
             return true;
         });
    return lengths;
}

std::optional<glm::ivec3> AcousticGrid::OpenCellNear(const glm::vec3& world) const {
    const glm::ivec3 cell = LocalCell(world);
    if (!Contains(cell))
        return std::nullopt;
    if (At(cell) == 0)
        return cell;
    const glm::vec3 centre = world - glm::vec3(origin) - 0.5f;
    std::optional<glm::ivec3> best;
    float nearest = std::numeric_limits<float>::infinity();
    // Straight up is tried first, so a footstep never lands in the cave below it.
    for (int up = 1; up <= 2; ++up)
        if (const glm::ivec3 above = cell + glm::ivec3(0, up, 0); Contains(above) && At(above) == 0)
            return above;
    for (int z = -2; z <= 2; ++z)
        for (int y = -2; y <= 2; ++y)
            for (int x = -2; x <= 2; ++x) {
                const glm::ivec3 other = cell + glm::ivec3(x, y, z);
                if (!Contains(other) || At(other) != 0)
                    continue;
                const glm::vec3 offset = glm::vec3(other) - centre;
                if (const float d = glm::dot(offset, offset); d < nearest) {
                    nearest = d;
                    best = other;
                }
            }
    return best;
}

std::shared_ptr<const AcousticGrid> AcousticGridBuilder::Update(const glm::vec3& listener,
                                                                IAcousticTerrain& terrain,
                                                                std::size_t max_fills) {
    constexpr int n = AcousticGrid::kBricksPerSide;
    constexpr int half = n / 2;
    last_fills_ = 0;
    if (!std::isfinite(listener.x + listener.y + listener.z) ||
        glm::any(glm::greaterThan(glm::abs(listener), glm::vec3(1.0e6f))))
        return nullptr;
    const glm::ivec3 cell = glm::ivec3(glm::floor(listener));
    const glm::ivec3 here(
        FloorDiv(cell.x, kSide), FloorDiv(cell.y, kSide), FloorDiv(cell.z, kSide));

    bool changed = false;
    if (const std::uint64_t world = terrain.World(); world != world_) {
        world_ = world;
        placed_ = false;
    }
    // Move only once the listener is a quarter brick past the edge, so standing on a
    // chunk border does not rebuild the grid on every step.
    const glm::vec3 middle = (glm::vec3(centre_) + 0.5f) * static_cast<float>(kSide);
    const float reach = 0.75f * static_cast<float>(kSide);
    if (!placed_ || glm::any(glm::greaterThan(glm::abs(listener - middle), glm::vec3(reach)))) {
        std::array<Slot, AcousticGrid::kBricks> moved{};
        for (std::size_t i = 0; i < moved.size(); ++i) {
            const int index = static_cast<int>(i);
            moved[i].brick = here + glm::ivec3(index % n, index / n % n, index / (n * n)) - half;
            const glm::ivec3 old = moved[i].brick - centre_ + half;
            if (placed_ && glm::all(glm::greaterThanEqual(old, glm::ivec3(0))) &&
                glm::all(glm::lessThan(old, glm::ivec3(n))))
                moved[i] = std::move(slots_[BrickIndex(old)]);
        }
        slots_ = std::move(moved);
        centre_ = here;
        placed_ = true;
        changed = true;
    }

    struct Stale {
        float distance;
        std::size_t slot;
        std::uint64_t revision;
    };
    std::array<Stale, AcousticGrid::kBricks> stale;
    std::size_t count = 0;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        Slot& slot = slots_[i];
        const auto revision = terrain.Revision(slot.brick);
        // An unloaded brick keeps its last cells; the player heard it like that.
        if (!revision || (slot.cells && slot.revision == *revision))
            continue;
        const glm::vec3 offset =
            (glm::vec3(slot.brick) + 0.5f) * static_cast<float>(kSide) - listener;
        stale[count++] = {glm::dot(offset, offset), i, *revision};
    }
    std::sort(
        stale.begin(), stale.begin() + static_cast<std::ptrdiff_t>(count), [](auto& a, auto& b) {
            return a.distance != b.distance ? a.distance < b.distance : a.slot < b.slot;
        });
    for (std::size_t i = 0; i < std::min(count, max_fills); ++i) {
        Slot& slot = slots_[stale[i].slot];
        auto brick = std::make_shared<AcousticBrick>();
        ++last_fills_;
        if (!terrain.Fill(slot.brick, brick->cells))
            continue;
        brick->empty = std::ranges::all_of(brick->cells, [](std::uint8_t id) { return id == 0; });
        slot.revision = stale[i].revision;
        if (slot.cells && slot.cells->cells == brick->cells)
            continue;
        slot.cells = std::move(brick);
        changed = true;
    }
    if (!changed)
        return nullptr;
    auto grid = std::make_shared<AcousticGrid>();
    grid->origin = (centre_ - half) * kSide;
    grid->revision = ++revision_;
    for (std::size_t i = 0; i < slots_.size(); ++i)
        grid->bricks[i] = slots_[i].cells;
    return grid;
}

bool AcousticCellsFromDensity(std::span<const float> density,
                              std::span<const std::uint8_t> materials,
                              std::span<const float> heights,
                              int brick_y,
                              std::array<std::uint8_t, AcousticBrick::kCells>& cells) {
    constexpr int lattice = kSide + 1;
    constexpr std::size_t samples = std::size_t{lattice} * lattice * lattice;
    if (density.size() != samples || (!materials.empty() && materials.size() != samples) ||
        (!heights.empty() && heights.size() != std::size_t{lattice} * lattice))
        return false;
    for (int z = 0; z < kSide; ++z)
        for (int y = 0; y < kSide; ++y)
            for (int x = 0; x < kSide; ++x) {
                float sum = 0.0f;
                std::uint8_t authored = 0;
                for (int corner = 0; corner < 8; ++corner) {
                    const int cx = x + (corner & 1), cy = y + (corner >> 1 & 1),
                              cz = z + (corner >> 2);
                    const auto at = static_cast<std::size_t>(cx + lattice * (cy + lattice * cz));
                    sum += std::clamp(density[at], -1.0f, 1.0f);
                    if (!materials.empty() && density[at] < 0.0f && authored == 0)
                        authored = materials[at];
                }
                std::uint8_t& cell = cells[AcousticBrick::Index(x, y, z)];
                if (!(sum < 0.0f)) {
                    cell = 0;
                } else if (authored != 0) {
                    cell = authored;
                } else {
                    const auto column = static_cast<std::size_t>(x + lattice * z);
                    const float top = static_cast<float>(brick_y * kSide + y + 1);
                    cell = !heights.empty() && top > heights[column] - 3.0f ? kSoil : kStone;
                }
            }
    return true;
}

} // namespace Luminumbra::Client::Audio
