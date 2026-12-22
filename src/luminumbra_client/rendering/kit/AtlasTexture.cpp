#include "KitTexture.h"

#include <transcoder/basisu_transcoder.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace Luminumbra::Kit {
namespace {
using Pixel = std::array<std::uint8_t, 4>;
using Block = std::array<Pixel, 16>;
static_assert(sizeof(Pixel) == 4);

// BC7 mode 5 has independent colour and alpha selectors. The binary
// silhouette survives exactly, including blocks with a single covered texel.
// Fit the RGB line along the channel with greatest range using integer math.
void EncodeBlock(const Block& pixels, std::uint8_t* output) {
    basist::bc7_optimization_results block{};
    block.m_mode = 5;
    std::size_t axis = 0;
    int range = -1;
    int minimum = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        const auto [lo, hi] = std::minmax_element(
            pixels.begin(), pixels.end(), [c](const Pixel& a, const Pixel& b) {
                return a[c] < b[c];
            });
        const int span = (*hi)[c] - (*lo)[c];
        if (span > range) {
            range = span;
            minimum = (*lo)[c];
            axis = c;
            for (std::size_t k = 0; k < 3; ++k) {
                block.m_low[0].m_c[k] = static_cast<std::uint8_t>((*lo)[k] >> 1);
                block.m_high[0].m_c[k] = static_cast<std::uint8_t>((*hi)[k] >> 1);
            }
        }
    }
    const auto [low, high] = std::minmax_element(
        pixels.begin(), pixels.end(), [](const Pixel& a, const Pixel& b) { return a[3] < b[3]; });
    block.m_low[0].m_c[3] = (*low)[3];
    block.m_high[0].m_c[3] = (*high)[3];
    const int alphaRange = (*high)[3] - (*low)[3];
    const auto selector = [](int delta, int span) {
        return static_cast<std::uint8_t>(span ? (3 * delta + span / 2) / span : 0);
    };
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        block.m_selectors[i] = selector(pixels[i][axis] - minimum, range);
        block.m_alpha_selectors[i] = selector(pixels[i][3] - (*low)[3], alphaRange);
    }
    basist::encode_bc7_block(output, &block);
}

Rendering::StaticMip EncodeLevel(const std::vector<Pixel>& pixels, unsigned side) {
    Rendering::StaticMip level{side, side, {}};
    const unsigned across = (side + 3) / 4;
    level.rgba8.resize(16u * across * across);
    for (unsigned y = 0; y < across; ++y) {
        for (unsigned x = 0; x < across; ++x) {
            Block block;
            if (side >= 4) {
                for (unsigned row = 0; row < 4; ++row)
                    std::memcpy(block.data() + row * 4,
                                pixels.data() + (4 * y + row) * side + 4 * x,
                                4 * sizeof(Pixel));
            } else {
                for (unsigned i = 0; i < 16; ++i) {
                    const auto u = std::min(i % 4, side - 1);
                    const auto v = std::min(i / 4, side - 1);
                    block[i] = pixels[v * side + u];
                }
            }
            auto* out = level.rgba8.data() + 16 * (y * across + x);
            constexpr Block empty{};
            if (std::memcmp(block.data(), empty.data(), 16 * sizeof(Pixel)) == 0)
                out[0] = 1u << 5; // Mode 5 with all endpoints and selectors zero.
            else
                EncodeBlock(block, out);
        }
    }
    return level;
}
} // namespace

Rendering::StaticTexture EncodeAtlas(std::span<const std::uint8_t> rgba,
                                     unsigned width,
                                     unsigned side) {
    if (!width || width > side || side > 2048 || !std::has_single_bit(side) ||
        rgba.size() != width * width * 4)
        throw std::invalid_argument("invalid atlas extent");
    Rendering::StaticTexture texture;
    texture.storage = Rendering::StaticStorage::Bc7;
    std::vector<Pixel> pixels(side * side);
    for (unsigned y = 0; y < width; ++y)
        std::memcpy(pixels.data() + y * side, rgba.data() + 4 * y * width, 4 * width);

    // Both images are premultiplied by coverage. Filter before quantization,
    // reusing the front of the previous level for the next smaller image.
    while (true) {
        texture.mips.push_back(EncodeLevel(pixels, side));
        if (side == 1)
            return texture;
        const auto half = side / 2;
        for (unsigned y = 0; y < half; ++y) {
            for (unsigned x = 0; x < half; ++x) {
                const auto src = 2 * (y * side + x);
                for (unsigned c = 0; c < 4; ++c) {
                    const int sum = pixels[src][c] + pixels[src + 1][c] +
                                    pixels[src + side][c] + pixels[src + side + 1][c];
                    pixels[y * half + x][c] = static_cast<std::uint8_t>((sum + 2) / 4);
                }
            }
        }
        side = half;
    }
}
} // namespace Luminumbra::Kit
