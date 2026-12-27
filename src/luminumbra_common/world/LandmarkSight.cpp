#include "LandmarkSight.h"

#include "../body/BodyMotion.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

namespace Luminumbra::World::LandmarkSight {

Face FaceAt(const Grid& grid, std::size_t i) {
    const auto side = grid.side;
    const auto mm = [](float v) {
        return std::llround(static_cast<double>(v) * 1000.0);
    };
    const float here = grid.cells[i].height;
    float dx = 0, dz = 0;
    if (i % side != 0) {
        dx = std::max(dx, std::abs(grid.cells[i - 1].height - here));
    }
    if (i % side + 1 < side) {
        dx = std::max(dx, std::abs(grid.cells[i + 1].height - here));
    }
    if (i >= side) {
        dz = std::max(dz, std::abs(grid.cells[i - side].height - here));
    }
    if (i + side < side * side) {
        dz = std::max(dz, std::abs(grid.cells[i + side].height - here));
    }
    const auto normal = ::luminumbra::body::NormalQ15({mm(dx), mm(grid.step), mm(dz)});
    return {::luminumbra::body::WalkableTerrain(normal),
            glm::degrees(std::atan2(std::hypot(dx, dz), grid.step))};
}

void Walk(const Grid& grid,
          const std::vector<unsigned char>& walkable,
          std::size_t from,
          float limit,
          std::vector<float>& distance,
          std::vector<std::size_t>& touched) {
    using Entry = std::pair<float, std::size_t>;
    std::vector<Entry> heap;
    const auto push = [&](std::size_t i, float d) {
        if (d < distance[i] && d <= limit) {
            if (distance[i] == kUnreached) {
                touched.push_back(i);
            }
            distance[i] = d;
            heap.emplace_back(d, i);
            std::push_heap(heap.begin(), heap.end(), std::greater<>());
        }
    };
    push(from, 0.0f);
    const auto side = static_cast<std::ptrdiff_t>(grid.side);
    while (!heap.empty()) {
        std::pop_heap(heap.begin(), heap.end(), std::greater<>());
        const auto [d, i] = heap.back();
        heap.pop_back();
        if (d > distance[i]) {
            continue;
        }
        const auto x = static_cast<std::ptrdiff_t>(i % grid.side);
        const auto z = static_cast<std::ptrdiff_t>(i / grid.side);
        for (std::ptrdiff_t dz = -1; dz <= 1; ++dz) {
            for (std::ptrdiff_t dx = -1; dx <= 1; ++dx) {
                const auto nx = x + dx, nz = z + dz;
                if ((dx == 0 && dz == 0) || nx < 0 || nz < 0 || nx >= side || nz >= side) {
                    continue;
                }
                const auto j = static_cast<std::size_t>(nz * side + nx);
                // A diagonal step needs both cells it passes between: a player does not squeeze
                // through the corner of two walls. Everything reached is then also in the
                // 4-connected component that the survey's `trapped` test measures.
                if (dx != 0 && dz != 0 &&
                    !(walkable[static_cast<std::size_t>(z * side + nx)] &&
                      walkable[static_cast<std::size_t>(nz * side + x)])) {
                    continue;
                }
                if (walkable[j]) {
                    push(j, d + grid.step * (dx != 0 && dz != 0 ? 1.41421356f : 1.0f));
                }
            }
        }
    }
}

float StraightReach(const Grid& grid, std::size_t from, const std::vector<std::size_t>& touched) {
    const auto origin = grid.point(from);
    float farthest = 0;
    for (const auto i : touched) {
        const auto p = grid.point(i);
        farthest = std::max(farthest, std::hypot(p.x - origin.x, p.z - origin.z));
    }
    return farthest;
}

std::vector<std::size_t> Summits(const Grid& grid, std::size_t limit) {
    std::vector<u8> seen(grid.cells.size());
    std::vector<std::size_t> queue;
    std::vector<std::size_t> peaks;
    const auto side = grid.side;
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (seen[i]) {
            continue;
        }
        const float height = grid.cells[i].height;
        queue.clear();
        queue.push_back(i);
        seen[i] = 1;
        bool peak = true;
        for (std::size_t j = 0; j < queue.size(); ++j) {
            const auto x = queue[j] % side;
            const auto z = queue[j] / side;
            for (auto row = z == 0 ? 0 : z - 1; row <= std::min(z + 1, side - 1); ++row) {
                for (auto col = x == 0 ? 0 : x - 1; col <= std::min(x + 1, side - 1); ++col) {
                    const auto next = row * side + col;
                    if (grid.cells[next].height > height) {
                        peak = false;
                    } else if (!seen[next] && grid.cells[next].height == height) {
                        seen[next] = 1;
                        queue.push_back(next);
                    }
                }
            }
        }
        if (peak) {
            peaks.push_back(i);
        }
    }
    std::stable_sort(peaks.begin(), peaks.end(), [&](std::size_t a, std::size_t b) {
        return grid.cells[a].height > grid.cells[b].height;
    });
    if (peaks.size() > limit) {
        peaks.resize(limit);
    }
    return peaks;
}

// Look along the profile from the lower of the two approaches. Raise the

// Terrain height at a fractional cell position, bilinear between the four corners. A sight
// line that crosses a slope must not read the nearest cell: on a face that climbs 12 m a
// cell, half a cell of rounding lifts the ground 6 m into the line and a start on the
// slope would never see the summit above it.
float HeightAt(const Grid& grid, float x, float z) {
    const float limit = static_cast<float>(grid.side - 1);
    x = std::clamp(x, 0.0f, limit);
    z = std::clamp(z, 0.0f, limit);
    const auto x0 = std::min(static_cast<std::size_t>(x), grid.side - 2);
    const auto z0 = std::min(static_cast<std::size_t>(z), grid.side - 2);
    const float fx = x - static_cast<float>(x0), fz = z - static_cast<float>(z0);
    const auto at = [&](std::size_t dx, std::size_t dz) {
        return grid.cells[(z0 + dz) * grid.side + x0 + dx].height;
    };
    return glm::mix(glm::mix(at(0, 0), at(1, 0), fx), glm::mix(at(0, 1), at(1, 1), fx), fz);
}

// Nothing between eye and summit rises above the sight line.
bool InSight(const Grid& grid, std::size_t from, std::size_t to) {
    const auto side = grid.side;
    const float x0 = static_cast<float>(from % side), z0 = static_cast<float>(from / side);
    const float x1 = static_cast<float>(to % side), z1 = static_cast<float>(to / side);
    const float eye = grid.cells[from].height + kEyeHeight;
    const float target = grid.cells[to].height;
    const float cells = std::max(std::abs(x1 - x0), std::abs(z1 - z0));
    const int steps = static_cast<int>(cells * 2.0f);
    for (int k = 1; k < steps; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(steps);
        if (HeightAt(grid, x0 + (x1 - x0) * t, z0 + (z1 - z0) * t) >
            eye + (target - eye) * t + 0.5f) {
            return false;
        }
    }
    return true;
}

Landmark BestLandmark(const Grid& grid,
                      const std::vector<std::size_t>& summits,
                      const std::vector<float>& distance,
                      std::size_t from,
                      const Window& window) {
    const auto side = grid.side;
    Landmark best;
    best.path = kUnreached;
    for (const auto summit : summits) {
        const float relief = grid.cells[summit].height - grid.cells[from].height;
        if (relief < window.min_relief_m) {
            continue;
        }
        // A path is never shorter than the straight line, less the foot search.
        const auto along = glm::distance(Vec2(grid.point(from).x, grid.point(from).z),
                                         Vec2(grid.point(summit).x, grid.point(summit).z));
        if (along > window.far_m + 5.0f * grid.step) {
            continue;
        }
        // A summit can be too steep to stand on: reach its foot, within three cells.
        const auto sx = summit % side, sz = summit / side;
        float reach = kUnreached;
        for (auto nz = sz > 3 ? sz - 3 : 0; nz <= std::min(side - 1, sz + 3); ++nz) {
            for (auto nx = sx > 3 ? sx - 3 : 0; nx <= std::min(side - 1, sx + 3); ++nx) {
                reach = std::min(reach, distance[nz * side + nx]);
            }
        }
        ++best.tall;
        best.reached += reach <= window.far_m;
        if (reach < window.near_m || reach > window.far_m) {
            continue;
        }
        ++best.in_window;
        if (!InSight(grid, from, summit)) {
            continue;
        }
        ++best.in_sight;
        if (reach < best.path) {
            best.found = true;
            best.summit = summit;
            best.path = reach;
            best.relief = relief;
        }
    }
    return best;
}

} // namespace Luminumbra::World::LandmarkSight
