#pragma once

// CPU reference for the Hi-Z depth pyramid. res/shaders/hiz_pyramid.comp is the
// GPU implementation; the unit tests compare the two bit for bit, so every rule
// below is also a requirement on the shader. Pure C++, no GL.
//
// Depth convention (confirmed in Camera.h ReversedZPerspective and the main-view
// state in RenderPipeline::startup and GBufferPass): reversed-Z with
// GL_ZERO_TO_ONE clip control, glClearDepth(0.0) and glDepthFunc(GL_GREATER).
// The near plane maps to 1.0 and the far plane (and cleared sky) maps to 0.0, so
// a SMALLER stored value is FARTHER from the camera. A pyramid texel must hold a
// depth that no covered pixel is farther than, so that an occluder test against
// it can never reject geometry that is actually visible. That is the farthest
// covered depth, which in this convention is the MINIMUM.
//
// Mip-0 sizing rule: level 0 has exactly the size of the depth buffer. There is
// no rounding to a power of two and no resampling, so level 0 is a bit-exact
// copy. Level n+1 has max(1, floor(extent / 2)) texels per axis (equivalently
// max(1, extent >> level) from level 0) and the chain ends when the larger axis
// reaches one texel.
//
// Odd edges: destination texel (x, y) covers source texels
// [2x, 2x + 1] on each axis, except the last destination column or row, which
// extends to the last source column or row. An odd source extent therefore folds
// its extra column or row into the last destination texel (a 3-wide footprint)
// and no source texel is ever dropped. A consumer converts a pixel to a level
// texel with min(pixel >> level, extent - 1); the last texel on an axis covers
// slightly more than 2^level pixels, which only makes the test more conservative.
//
// NaN depth is not supported: the GLSL min() result for NaN is unspecified.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Hiz {

struct Extent {
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    friend bool operator==(const Extent& lhs, const Extent& rhs) {
        return lhs.width == rhs.width && lhs.height == rhs.height;
    }
};

// The one reduction operator. Reversed-Z: farthest is the smallest value.
inline float ReduceFarthest(float lhs, float rhs) {
    return rhs < lhs ? rhs : lhs;
}

// Number of levels in the chain; zero for an empty source.
inline std::uint32_t LevelCount(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) {
        return 0;
    }
    const std::uint32_t largest = std::max(width, height);
    std::uint32_t levels = 1;
    for (std::uint32_t size = largest; size > 1; size >>= 1) {
        ++levels;
    }
    return levels;
}

inline Extent LevelExtent(std::uint32_t width, std::uint32_t height, std::uint32_t level) {
    if (width == 0 || height == 0) {
        return {};
    }
    // Shifting by 32 or more is undefined; the chain is far shorter than that.
    const std::uint32_t shift = std::min<std::uint32_t>(level, 31);
    return {std::max<std::uint32_t>(1, width >> shift),
            std::max<std::uint32_t>(1, height >> shift)};
}

// Inclusive last source index covered by destination index dst along one axis.
// The last destination index runs to the end of the source so that an odd extent
// folds in its extra row or column.
inline std::uint32_t
FootprintLast(std::uint32_t dst, std::uint32_t dst_extent, std::uint32_t src_extent) {
    return dst + 1 == dst_extent ? src_extent - 1 : 2 * dst + 1;
}

struct Pyramid {
    std::vector<Extent> extents;
    std::vector<std::vector<float>> levels; // Row-major, levels[n].size() == w * h.
};

// Row-major texel index with the widening done explicitly.
inline std::size_t TexelIndex(std::uint32_t x, std::uint32_t y, std::uint32_t width) {
    return static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
           static_cast<std::size_t>(x);
}

// Builds the full chain from a row-major width * height depth image. Returns an
// empty pyramid when the size is zero or does not match the data.
inline Pyramid
BuildReference(const std::vector<float>& depth, std::uint32_t width, std::uint32_t height) {
    Pyramid pyramid;
    if (width == 0 || height == 0 ||
        depth.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
        return pyramid;
    }
    const std::uint32_t count = LevelCount(width, height);
    pyramid.extents.reserve(count);
    pyramid.levels.reserve(count);
    pyramid.extents.push_back({width, height});
    pyramid.levels.push_back(depth);
    for (std::uint32_t level = 1; level < count; ++level) {
        const Extent source = pyramid.extents.back();
        const Extent target = LevelExtent(width, height, level);
        const std::vector<float>& source_texels = pyramid.levels.back();
        std::vector<float> texels(TexelIndex(0, target.height, target.width));
        for (std::uint32_t y = 0; y < target.height; ++y) {
            const std::uint32_t y_last = FootprintLast(y, target.height, source.height);
            for (std::uint32_t x = 0; x < target.width; ++x) {
                const std::uint32_t x_last = FootprintLast(x, target.width, source.width);
                float farthest = source_texels[TexelIndex(2 * x, 2 * y, source.width)];
                for (std::uint32_t sy = 2 * y; sy <= y_last; ++sy) {
                    for (std::uint32_t sx = 2 * x; sx <= x_last; ++sx) {
                        farthest = ReduceFarthest(farthest,
                                                  source_texels[TexelIndex(sx, sy, source.width)]);
                    }
                }
                texels[TexelIndex(x, y, target.width)] = farthest;
            }
        }
        pyramid.extents.push_back(target);
        pyramid.levels.push_back(std::move(texels));
    }
    return pyramid;
}

} // namespace Luminumbra::Rendering::Hiz
