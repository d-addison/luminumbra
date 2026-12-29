#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>

namespace Luminumbra::Rendering {

// Ground colour and height around the viewer, one texel per metre, so a prop
// can take on the soil it stands in. The window wraps as the viewer walks:
// only cells that enter it are sampled, and world cell (x, z) always lives in
// texel (x mod side, z mod side).
class GroundPatch {
public:
    static constexpr int side = 64;
    static constexpr int new_cells_per_frame = 256;
    // Known cells are also revisited, so digging and building show up.
    static constexpr int revisits_per_frame = 32;
    static constexpr float reach = 28.f; // fade radius, inside the half window
    // Far below any prop: an unsampled cell never tints anything.
    static constexpr float unknown = -1.0e6f;

    // Returns true when a texel changed. `sample(x, z)` gives linear albedo in
    // rgb and terrain height in a.
    template<class Sample>
    bool Follow(glm::vec2 viewer, Sample sample) {
        if (!std::isfinite(viewer.x) || !std::isfinite(viewer.y))
            return false;
        bool changed = false;
        const glm::ivec2 first = glm::ivec2(glm::floor(viewer)) - side / 2;
        const auto visit = [&](int index, bool revisit) {
            const glm::ivec2 texel(index % side, index / side);
            const glm::ivec2 cell = first + Wrap(texel - first);
            const auto slot = static_cast<std::size_t>(index);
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
        // A cell that left the window must not lend its colour to the new place.
        int sampled = 0;
        for (int index = 0; index < side * side; ++index) {
            if (sampled < new_cells_per_frame) {
                sampled += visit(index, false) ? 1 : 0;
                continue;
            }
            const glm::ivec2 texel(index % side, index / side);
            const auto slot = static_cast<std::size_t>(index);
            if (cells_[slot] != first + Wrap(texel - first) && texels_[slot].w != unknown) {
                texels_[slot] = glm::vec4(0, 0, 0, unknown);
                changed = true;
            }
        }
        if (sampled == 0) {
            for (int count = 0; count < revisits_per_frame; ++count) {
                visit(cursor_, true);
                cursor_ = (cursor_ + 1) % (side * side);
            }
        }
        return changed;
    }

    void Invalidate() {
        *this = {};
    }

    [[nodiscard]] std::span<const glm::vec4> Texels() const {
        return texels_;
    }

private:
    static glm::ivec2 Wrap(glm::ivec2 value) {
        return ((value % side) + side) % side;
    }
    template<class T>
    static std::array<T, static_cast<std::size_t>(side) * side> Filled(T value) {
        std::array<T, static_cast<std::size_t>(side) * side> result;
        result.fill(value);
        return result;
    }

    std::array<glm::vec4, static_cast<std::size_t>(side) * side> texels_ =
        Filled(glm::vec4(0, 0, 0, unknown));
    std::array<glm::ivec2, static_cast<std::size_t>(side) * side> cells_ =
        Filled(glm::ivec2(std::numeric_limits<int>::min()));
    int cursor_ = 0;
};

// Instanced props share one draw, so they share one skirt height.
inline constexpr float kInstancedContactBand = .2f;

// Skirt height in metres. Large props bed in deeper than small ones.
[[nodiscard]] inline float ContactBand(float prop_height) {
    return std::isfinite(prop_height) ? std::clamp(.08f * prop_height, .04f, .45f) : 0.f;
}
} // namespace Luminumbra::Rendering
