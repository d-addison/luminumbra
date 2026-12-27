#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

// Ground colour and height around the viewer, one texel per metre, so a prop
// can take on the soil it stands in. The window wraps as the viewer walks:
// only cells that enter it are sampled, and world cell (x, z) always lives in
// texel (x mod side, z mod side).
class GroundPatch {
public:
    // Leave space for subcell camera motion, bilinear filtering and the prop
    // normal's two neighbouring samples. Both settings share one allocation.
    static constexpr int side = 96;
    static constexpr int basic_side = 64;
    static constexpr float reach = side * .5f - 4.f;
    static constexpr float basic_reach = basic_side * .5f - 4.f;
    static constexpr int new_cells_per_frame = 256;
    // Known cells are also revisited, so digging and building show up.
    static constexpr int revisits_per_frame = 32;
    // Far below any prop: an unsampled cell never tints anything.
    static constexpr float unknown = -1.0e6f;

    GroundPatch()
        : texels_(cell_count, glm::vec4(0, 0, 0, unknown))
        , cells_(cell_count, glm::ivec2(std::numeric_limits<int>::min())) {}

    // Match the standing-water threshold and dry-bank continuation used by
    // the water mesh. A drained cell reports its bed as its level. Only use
    // the generated lake, river or SEA_LEVEL before the simulation takes ownership.
    template<class Water>
    [[nodiscard]] static float
    BankLevel(const Water& world, glm::vec2 point, float height, glm::vec2 spacing) {
        const auto live = world.ResidentWaterAt(point.x, point.y);
        if (!live)
            return world.WaterLevelAt(point.x, point.y);
        constexpr std::int64_t visible_depth_mm = 50;
        if (live->level_mm - live->bed_mm > visible_depth_mm)
            return static_cast<float>(live->level_mm) * .001f;

        // Continue the closest sheet onto a dry lip, never across a drop.
        float level = unknown;
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dz == 0)
                    continue;
                const auto p = point + glm::vec2(dx, dz) * spacing;
                const auto next = world.ResidentWaterAt(p.x, p.y);
                if (!next || next->level_mm - next->bed_mm <= visible_depth_mm)
                    continue;
                const float surface = static_cast<float>(next->level_mm) * .001f;
                if (height >= surface - .25f &&
                    std::abs(surface - height) < std::abs(level - height))
                    level = surface;
            }
        }
        return level;
    }

    // The patch is RGBA32F. Keep RGB and the filtered prop height, reserving
    // the lowest byte of height for signed water depth in 1/64 m steps. Zero
    // means dry. The terrain shader gathers before filtering and evaluates the
    // wet band at the actual fragment height. Below 128 m the error in prop
    // height stays under 2 mm. Avoid subnormal values at exactly sea level.
    [[nodiscard]] static float BankHeight(float height, float level) {
        if (!std::isfinite(height) || height == unknown)
            return unknown;
        const float depth = std::isfinite(level) && level != unknown ? level - height : unknown;
        const auto water =
            static_cast<std::uint32_t>(std::clamp(std::round(depth * 64.f) + 48.f, 0.f, 255.f));
        if (std::abs(height) < std::numeric_limits<float>::min())
            height = std::numeric_limits<float>::min();
        const auto bits = std::bit_cast<std::uint32_t>(height);
        return std::bit_cast<float>((bits & ~255u) | water);
    }

    // Returns true when the texture needs an upload. Samples give linear
    // albedo in RGB and terrain height in alpha.
    template<class Sample>
    bool Follow(glm::vec2 viewer, Sample sample, bool detailed = true) {
        if (!std::isfinite(viewer.x) || !std::isfinite(viewer.y))
            return false;
        const int width = detailed ? side : basic_side;
        if (width != width_) {
            Invalidate();
            width_ = width;
        }
        bool changed = invalidated_;
        invalidated_ = false;
        const glm::ivec2 centre(glm::floor(viewer));
        const glm::ivec2 first = centre - width / 2;
        const auto visit = [&](glm::ivec2 cell, bool revisit) {
            const auto slot = Slot(cell);
            if ((cells_[slot] == cell) != revisit)
                return false;
            glm::vec4 value =
                sample(static_cast<float>(cell.x) + .5f, static_cast<float>(cell.y) + .5f);
            if (!std::isfinite(value.x + value.y + value.z + value.w))
                value = glm::vec4(0, 0, 0, unknown);
            changed |= texels_[slot] != value;
            cells_[slot] = cell;
            texels_[slot] = value;
            return true;
        };
        if (settled_ && centre == centre_) {
            for (int count = 0; count < revisits_per_frame; ++count) {
                visit(first + glm::ivec2(cursor_ % width, cursor_ / width), true);
                cursor_ = (cursor_ + 1) % (width * width);
            }
            return changed;
        }
        // Fill the ground underfoot first, even after a teleport. A cell that
        // left the window must not lend its colour or wetness to the new place.
        int sampled = 0;
        const auto fill = [&](int x, int z) {
            const auto cell = centre + glm::ivec2(x, z);
            if (sampled < new_cells_per_frame) {
                sampled += visit(cell, false) ? 1 : 0;
                return;
            }
            const auto slot = Slot(cell);
            if (cells_[slot] != cell && texels_[slot].w != unknown) {
                texels_[slot] = glm::vec4(0, 0, 0, unknown);
                cells_[slot] = glm::ivec2(std::numeric_limits<int>::min());
                changed = true;
            }
        };
        // Expand in square rings. The first 256 samples cover 16 by 16 m.
        for (int radius = 1; radius <= width / 2; ++radius) {
            for (int i = -radius; i < radius - 1; ++i) {
                fill(i, -radius);
                fill(radius - 1, i);
                fill(-1 - i, radius - 1);
                fill(-radius, -1 - i);
            }
        }
        centre_ = centre;
        settled_ = sampled < new_cells_per_frame;
        return changed;
    }

    void Invalidate() {
        std::ranges::fill(texels_, glm::vec4(0, 0, 0, unknown));
        std::ranges::fill(cells_, glm::ivec2(std::numeric_limits<int>::min()));
        cursor_ = 0;
        settled_ = false;
        invalidated_ = true;
    }

    [[nodiscard]] std::span<const glm::vec4> Texels() const {
        return texels_;
    }

private:
    static std::size_t Slot(glm::ivec2 cell) {
        const auto texel = ((cell % side) + side) % side;
        return static_cast<std::size_t>(texel.y * side + texel.x);
    }
    // Allocate once, keeping the enlarged window off the render thread's stack.
    static constexpr std::size_t cell_count = static_cast<std::size_t>(side) * side;
    std::vector<glm::vec4> texels_;
    std::vector<glm::ivec2> cells_;
    int cursor_ = 0;
    int width_ = side;
    glm::ivec2 centre_{0};
    bool settled_ = false;
    bool invalidated_ = true;
};

// Instanced props share one draw, so they share one skirt height.
inline constexpr float kInstancedContactBand = .32f;

// Skirt height in metres. Large props bed in deeper than small ones.
[[nodiscard]] inline float ContactBand(float prop_height) {
    return std::isfinite(prop_height) ? std::clamp(.08f * prop_height, .04f, .45f) : 0.f;
}
} // namespace Luminumbra::Rendering
