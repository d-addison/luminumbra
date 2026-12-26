#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

// Square, power-of-two RGBA plates. Normal RGB encodes a signed direction. Alpha can
// carry height and must never weight the direction or participate in normalization.
enum class MaterialMap {
    Normal,
    Surface
};

inline std::vector<std::uint8_t>
reduce_material(std::span<const std::uint8_t> pixels, std::uint32_t side, MaterialMap map) {
    const auto half = side / 2;
    std::vector<std::uint8_t> reduced(std::size_t{4} * half * half);
    for (std::uint32_t y = 0; y < half; ++y) {
        for (std::uint32_t x = 0; x < half; ++x) {
            const auto src = 8u * (y * side + x);
            const auto dst = 4u * (y * half + x);
            std::array<int, 4> sum{};
            for (std::uint32_t c = 0; c < 4; ++c) {
                const auto at = src + c;
                sum[c] =
                    pixels[at] + pixels[at + 4] + pixels[at + 4 * side] + pixels[at + 4 * side + 4];
                if (map == MaterialMap::Surface || c == 3) {
                    reduced[dst + c] = static_cast<std::uint8_t>((sum[c] + 2) / 4);
                }
            }
            if (map == MaterialMap::Normal) {
                // Sum of the four decoded vectors, scaled by 127.5.
                int squared = 0;
                for (std::size_t c = 0; c < 3; ++c) {
                    sum[c] -= 510;
                    squared += sum[c] * sum[c];
                }
                // Opposite directions can cancel to within a quantization step.
                if (squared <= 12) {
                    reduced[dst] = reduced[dst + 1] = 128;
                    reduced[dst + 2] = 255;
                    continue;
                }
                const float scale = 127.5f / std::sqrt(static_cast<float>(squared));
                for (std::uint32_t c = 0; c < 3; ++c) {
                    const auto code = std::lround(127.5f + scale * static_cast<float>(sum[c]));
                    reduced[dst + c] = static_cast<std::uint8_t>(std::clamp(code, 0L, 255L));
                }
            }
        }
    }
    return reduced;
}

// Upload from the requested level without staging the larger levels on the device.
template<class Write>
bool material_levels(std::span<const std::uint8_t> pixels,
                     std::uint32_t side,
                     MaterialMap map,
                     unsigned first,
                     Write write) {
    if (!std::has_single_bit(side) || first >= static_cast<unsigned>(std::bit_width(side)) ||
        pixels.size() != std::size_t{4} * side * side) {
        return false;
    }
    std::vector<std::uint8_t> reduced;
    for (unsigned level = 0;; ++level) {
        if (level >= first && !write(level - first, side, pixels)) {
            return false;
        }
        if (side == 1) {
            return true;
        }
        reduced = reduce_material(pixels, side, map);
        pixels = reduced;
        side /= 2;
    }
}

} // namespace Luminumbra::Rendering::Rhi
