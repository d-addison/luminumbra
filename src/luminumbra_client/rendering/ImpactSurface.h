#pragma once

// Ground and water heights around the camera, for weather that lands on them.
// A wrapping grid keeps its cells while the camera moves. Every update fills
// new cells first and spends the rest of a fixed budget re-reading old ones, so
// digging, filling and rising water show within about half a second.

#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <glm/glm.hpp>
#include <limits>

namespace Luminumbra::Rendering {

class ImpactSurface {
public:
    static constexpr int kSide = 32; // a power of two: cells wrap by masking
    static constexpr int kCellM = 2;
    static constexpr std::size_t kSamplesPerUpdate = 32;

    // Height at a whole-metre corner, or NaN where nothing may land.
    using Sampler = std::function<float(int, int)>;

    void clear() {
        *this = {};
    }
    bool active() const {
        return m_active;
    }

    void follow(const glm::vec3& camera, const Sampler& sample) {
        if (!sample || !(std::abs(camera.x) < kLimitM && std::abs(camera.z) < kLimitM)) {
            return;
        }
        m_active = true;
        const int first_x = cell_of(camera.x) - kSide / 2;
        const int first_z = cell_of(camera.z) - kSide / 2;
        std::size_t budget = kSamplesPerUpdate;
        const auto visit = [&](std::size_t index, bool only_new) {
            // The one cell of the window that wraps to this slot.
            const int slot_x = static_cast<int>(index) & kMask;
            const int slot_z = static_cast<int>(index) / kSide;
            const int x = first_x + ((slot_x - first_x) & kMask);
            const int z = first_z + ((slot_z - first_z) & kMask);
            Cell& cell = m_cells[index];
            if (only_new && cell.known && cell.x == x && cell.z == z) {
                return;
            }
            cell = {.x = x, .z = z, .known = true, .height = sample(x * kCellM, z * kCellM)};
            --budget;
        };
        for (std::size_t i = 0; i < m_cells.size() && budget > 0; ++i) {
            visit(i, true);
        }
        while (budget > 0) {
            visit(m_next, false);
            m_next = (m_next + 1) % m_cells.size();
        }
    }

    // Interpolated height; NaN outside the window and beside unknown cells.
    float height(float world_x, float world_z) const {
        if (!(std::abs(world_x) < kLimitM && std::abs(world_z) < kLimitM)) {
            return kNowhere;
        }
        const int x = cell_of(world_x);
        const int z = cell_of(world_z);
        const float u = world_x / kCellM - static_cast<float>(x);
        const float v = world_z / kCellM - static_cast<float>(z);
        return glm::mix(glm::mix(corner(x, z), corner(x + 1, z), u),
                        glm::mix(corner(x, z + 1), corner(x + 1, z + 1), u),
                        v);
    }

private:
    static constexpr int kMask = kSide - 1;
    static constexpr float kLimitM = 1.0e7f;
    static constexpr float kNowhere = std::numeric_limits<float>::quiet_NaN();
    struct Cell {
        int x = 0;
        int z = 0;
        bool known = false;
        float height = kNowhere;
    };

    static int cell_of(float world) {
        return static_cast<int>(std::floor(world / kCellM));
    }
    float corner(int x, int z) const {
        const Cell& cell = m_cells[static_cast<std::size_t>((z & kMask) * kSide + (x & kMask))];
        return cell.known && cell.x == x && cell.z == z ? cell.height : kNowhere;
    }

    std::array<Cell, kSide * kSide> m_cells{};
    std::size_t m_next = 0;
    bool m_active = false;
};

} // namespace Luminumbra::Rendering
