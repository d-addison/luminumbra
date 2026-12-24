#pragma once

#include "luminumbra_common/world/FarVolumeMesher.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/vec3.hpp>
#include <limits>
#include <type_traits>

namespace Luminumbra::Rendering {

// Render-only lattice, independent of tile bounds. Maximum absolute error in metres
// for V1..V5: XZ = 1/128, 1/64, 1/32, 1/16, 1/8 (spacing/512);
// Y = 1/32, 1/16, 1/8, 1/4, 1/2 (spacing/128). Borders remain exact.
struct FarTileVertex {
    std::uint16_t position[3]{};
    std::int8_t normal[2]{};
    std::uint32_t material = 0;
    bool operator==(const FarTileVertex&) const = default;
};
static_assert(std::is_standard_layout_v<FarTileVertex>);
static_assert(std::is_trivially_copyable_v<FarTileVertex>);
static_assert(sizeof(FarTileVertex) == 12);
static_assert(alignof(FarTileVertex) == 4);
static_assert(offsetof(FarTileVertex, position) == 0);
static_assert(offsetof(FarTileVertex, normal) == 6);
static_assert(offsetof(FarTileVertex, material) == 8);

// D3D12 needs each vertex attribute to start on a 32-bit word and has no
// three-component 16-bit format. If either rule is broken, a layered GL driver reads
// back and converts the vertex and index pools for every draw. Both attributes
// therefore fetch whole words: the shader ignores position.w, and the octahedral
// normal arrives in the Z and W of four signed bytes that start at position Z.
inline constexpr std::size_t kFarTileNormalAttributeOffset = 4;
static_assert(kFarTileNormalAttributeOffset % 4 == 0);
static_assert(offsetof(FarTileVertex, normal) == kFarTileNormalAttributeOffset + 2);

inline constexpr double kFarTileHorizontalDivisor = 32768.0;
inline constexpr double kFarTileVerticalDivisor = 8192.0;

inline glm::vec3 DecodeFarTilePosition(const FarTileVertex& vertex, double edge) noexcept {
    return {float(vertex.position[0] * (edge / kFarTileHorizontalDivisor)),
            float(vertex.position[1] * (edge / kFarTileVerticalDivisor)),
            float(vertex.position[2] * (edge / kFarTileHorizontalDivisor))};
}
inline glm::vec3 DecodeFarTileNormal(const FarTileVertex& vertex) noexcept {
    float x = float(vertex.normal[0]) / 127.0f;
    float z = float(vertex.normal[1]) / 127.0f;
    const float y = 1.0f - std::abs(x) - std::abs(z);
    if (y < 0) {
        const float original_x = x;
        x = (1.0f - std::abs(z)) * (x < 0 ? -1.0f : 1.0f);
        z = (1.0f - std::abs(original_x)) * (z < 0 ? -1.0f : 1.0f);
    }
    const float length = std::sqrt(x * x + y * y + z * z);
    return {x / length, y / length, z / length};
}

// Origins must be on this same world lattice, including independently chosen Y spans.
inline bool FarTileOriginOnLattice(const World::FarVolumePosition& origin, double edge) noexcept {
    if (!std::isfinite(edge) || edge <= 0)
        return false;
    return std::fmod(double(origin.x), edge / kFarTileHorizontalDivisor) == 0 &&
           std::fmod(double(origin.y), edge / kFarTileVerticalDivisor) == 0 &&
           std::fmod(double(origin.z), edge / kFarTileHorizontalDivisor) == 0;
}

// Accepts non-negative source doubles, never previously narrowed local floats.
// On a shared X/Z face only Y can have different local offsets. The mesher
// interpolates the same ordered binary32 density pair. A vertical crossing
// within 1/256 sample of a rounding boundary (odd/128) has density ratio
// <= 255, hence a fraction with denominator < 2^32. A non-tie is at least
// 2^-39 sample from the boundary, wider than binary64 error over the <1024
// samples in a U16 span. Exact ties and whole-brick shifts are binary exact.
// U16 Y covers just under eight edges (V1: 4095.9375 m), including the
// development span extent of 2048 m. Refusals leave the destination unchanged.
inline bool EncodeFarTileVertex(const World::FarVolumeVector& position,
                                const World::FarVolumeVector& normal,
                                std::uint32_t material,
                                double edge,
                                FarTileVertex& output) noexcept {
    if (!std::isfinite(edge) || edge <= 0)
        return false;
    FarTileVertex candidate;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const double step =
            edge / (axis == 1 ? kFarTileVerticalDivisor : kFarTileHorizontalDivisor);
        if (step == 0 || !std::isfinite(position[axis]) || position[axis] < 0 ||
            position[axis] > 65535.0 * step)
            return false;
        // Adding 0.5 first would round the double just below 0.5 up to 1.
        const double quantised = std::round(position[axis] / step);
        candidate.position[axis] = static_cast<std::uint16_t>(quantised);
        if (!std::isfinite(normal[axis]) ||
            std::abs(normal[axis]) > std::numeric_limits<float>::max())
            return false;
    }
    const double length = std::abs(normal[0]) + std::abs(normal[1]) + std::abs(normal[2]);
    if (length == 0)
        return false;
    double x = normal[0] / length, z = normal[2] / length;
    if (normal[1] < 0) {
        const double original_x = x;
        x = (1.0 - std::abs(z)) * (x < 0 ? -1.0 : 1.0);
        z = (1.0 - std::abs(original_x)) * (z < 0 ? -1.0 : 1.0);
    }
    // std::round specifies half away from zero independently of the rounding mode.
    candidate.normal[0] =
        static_cast<std::int8_t>(std::clamp(std::round(x * 127.0), -127.0, 127.0));
    candidate.normal[1] =
        static_cast<std::int8_t>(std::clamp(std::round(z * 127.0), -127.0, 127.0));
    candidate.material = material;
    output = candidate;
    return true;
}
} // namespace Luminumbra::Rendering
