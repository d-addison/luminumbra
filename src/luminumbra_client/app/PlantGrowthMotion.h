#pragma once

// How a plant changes stage on screen. A stage change is growth: each point of
// the incoming model starts where the outgoing model drew its nearest point and
// settles into place in order of its growth value. Nothing dissolves.
//
// This header is the reference for res/shaders/plant_grow.comp. The compute
// kernel and Pose() below must agree. At progress 1 every point is exactly the
// root-relative position times the scale plus the root, which is what the
// plant_scale kernel writes, so the end of a change is not a jump.

#include <glm/glm.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Client::App::GrowthMotion {

// Each point moves during this share of the change. The remainder staggers
// the starts, so points with a low order finish while the last ones still move.
inline constexpr float kSpan = 0.5f;
// Largest model the planner matches point by point. A larger one grows from
// its root and carries no start stream.
inline constexpr std::size_t kMaxMatchedPoints = 65536;
inline constexpr std::uint32_t kNoStream = 0xFFFFFFFFu;

[[nodiscard]] inline float Reveal(float progress, float order) {
    const float t = std::clamp((progress - order * (1.f - kSpan)) / kSpan, 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

// `start` is a root-relative offset in the units of `local` (before the scale).
[[nodiscard]] inline glm::vec3 Pose(const glm::vec3& local,
                                    const glm::vec3& start,
                                    float order,
                                    float progress,
                                    const glm::vec3& root,
                                    float scale) {
    const float t = Reveal(progress, order);
    return (local + start * (1.f - t)) * scale + root;
}

// A plant without a start stream grows out of its root.
[[nodiscard]] inline glm::vec3 CollapsedStart(const glm::vec3& local) {
    return -local;
}

// 0 at the lowest point, 1 at the highest. A flat model has order 0 everywhere.
[[nodiscard]] inline std::vector<float> HeightOrder(std::span<const glm::vec3> local) {
    std::vector<float> order(local.size(), 0.f);
    if (local.empty())
        return order;
    float low = std::numeric_limits<float>::max(), high = std::numeric_limits<float>::lowest();
    for (const auto& p : local) {
        low = std::min(low, p.y);
        high = std::max(high, p.y);
    }
    if (!(high > low))
        return order;
    for (std::size_t i = 0; i < local.size(); ++i)
        order[i] = std::clamp((local[i].y - low) / (high - low), 0.f, 1.f);
    return order;
}

// IEEE half precision, rounding to nearest even. Values beyond the range
// saturate. Only finite input is expected.
[[nodiscard]] inline std::uint16_t ToHalf(float value) {
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const auto sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000u);
    const std::int32_t exponent = static_cast<std::int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent >= 31)
        return static_cast<std::uint16_t>(sign | 0x7BFFu); // saturate at the largest finite half
    if (exponent <= 0) {
        if (exponent < -10)
            return sign;
        mantissa |= 0x800000u;
        const auto shift = static_cast<std::uint32_t>(14 - exponent);
        auto half = mantissa >> shift;
        const auto rest = mantissa & ((1u << shift) - 1u);
        const auto middle = 1u << (shift - 1);
        if (rest > middle || (rest == middle && (half & 1u)))
            ++half;
        return static_cast<std::uint16_t>(sign | half);
    }
    auto half = (static_cast<std::uint32_t>(exponent) << 10) | (mantissa >> 13);
    const auto rest = mantissa & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (half & 1u)))
        ++half; // a carry into the exponent is the correct next value
    if (half >= 0x7C00u)
        half = 0x7BFFu;
    return static_cast<std::uint16_t>(sign | half);
}

[[nodiscard]] inline float FromHalf(std::uint16_t half) {
    const float sign = (half & 0x8000u) ? -1.f : 1.f;
    const int exponent = (half >> 10) & 0x1F;
    const int mantissa = half & 0x3FF;
    if (exponent == 0)
        return sign * std::ldexp(static_cast<float>(mantissa), -24);
    if (exponent == 31)
        return sign * 65504.f;
    return sign * std::ldexp(static_cast<float>(mantissa | 0x400), exponent - 25);
}

// One start place is 8 bytes: three halves and one spare half that stays zero.
// The two 32-bit words match unpackHalf2x16 in the kernel (low half first).
struct StartPoint {
    std::uint32_t xy = 0;
    std::uint32_t zw = 0;
};
static_assert(sizeof(StartPoint) == 8);

[[nodiscard]] inline StartPoint PackStart(const glm::vec3& offset) {
    return {static_cast<std::uint32_t>(ToHalf(offset.x)) |
                (static_cast<std::uint32_t>(ToHalf(offset.y)) << 16),
            static_cast<std::uint32_t>(ToHalf(offset.z))};
}

[[nodiscard]] inline glm::vec3 UnpackStart(const StartPoint& packed) {
    return {FromHalf(static_cast<std::uint16_t>(packed.xy & 0xFFFFu)),
            FromHalf(static_cast<std::uint16_t>(packed.xy >> 16)),
            FromHalf(static_cast<std::uint16_t>(packed.zw & 0xFFFFu))};
}

// For every point of `to`, the index of the closest point of `from`. A tie goes
// to the lower index, so every client reaches the same answer. `from` must not
// be empty.
[[nodiscard]] inline std::vector<std::uint32_t> NearestPoints(std::span<const glm::vec3> from,
                                                              std::span<const glm::vec3> to) {
    std::vector<std::uint32_t> result(to.size(), 0);
    if (from.empty())
        return result;
    glm::vec3 low(std::numeric_limits<float>::max()), high(std::numeric_limits<float>::lowest());
    for (const auto& p : from) {
        low = glm::min(low, p);
        high = glm::max(high, p);
    }
    const glm::vec3 size = high - low;
    const float volume =
        std::max(size.x, 1e-3f) * std::max(size.y, 1e-3f) * std::max(size.z, 1e-3f);
    const float cell = std::max(std::cbrt(volume / static_cast<float>(from.size())) * 2.f, 1e-3f);
    const auto cells = [&](const glm::vec3& p) {
        return glm::ivec3(glm::floor((p - low) / cell));
    };
    const glm::ivec3 extent = cells(high) + 1;
    const auto key = [&](const glm::ivec3& c) {
        return (static_cast<std::uint64_t>(c.x) * static_cast<std::uint64_t>(extent.y) +
                static_cast<std::uint64_t>(c.y)) *
                   static_cast<std::uint64_t>(extent.z) +
               static_cast<std::uint64_t>(c.z);
    };
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
    grid.reserve(from.size());
    for (std::uint32_t i = 0; i < from.size(); ++i)
        grid[key(cells(from[i]))].push_back(i);

    const int rings = std::max({extent.x, extent.y, extent.z});
    for (std::size_t q = 0; q < to.size(); ++q) {
        const glm::ivec3 home = glm::clamp(cells(to[q]), glm::ivec3(0), extent - 1);
        float best = std::numeric_limits<float>::max();
        std::uint32_t pick = 0;
        for (int r = 0; r <= rings; ++r) {
            // Only the part of the ring inside the grid has points.
            const glm::ivec3 lo = glm::max(glm::ivec3(-r), -home);
            const glm::ivec3 hi = glm::min(glm::ivec3(r), extent - 1 - home);
            for (int dx = lo.x; dx <= hi.x; ++dx) {
                for (int dy = lo.y; dy <= hi.y; ++dy) {
                    for (int dz = lo.z; dz <= hi.z; ++dz) {
                        if (std::max({std::abs(dx), std::abs(dy), std::abs(dz)}) != r)
                            continue;
                        const auto found = grid.find(key(home + glm::ivec3(dx, dy, dz)));
                        if (found == grid.end())
                            continue;
                        for (const auto i : found->second) {
                            const float d = glm::dot(from[i] - to[q], from[i] - to[q]);
                            if (d < best || (d == best && i < pick)) {
                                best = d;
                                pick = i;
                            }
                        }
                    }
                }
            }
            // A cell in the next ring is at least r whole cells away.
            if (best <= static_cast<float>(r) * cell * static_cast<float>(r) * cell)
                break;
        }
        result[q] = pick;
    }
    return result;
}

// What the client uploads for one plant that is changing stage.
struct Plan {
    std::vector<float> order;      // one per incoming point
    std::vector<StartPoint> start; // empty: the plant grows out of its root
};

// `outgoing` is the pose on screen, relative to the root. `incoming` is the new
// model relative to the root before the scale. `incomingOrder` may be empty,
// then the height decides. A backward change (an older or earlier stage than
// the one drawn) withers: the point that grew last leaves first.
[[nodiscard]] inline Plan PlanGrowth(std::span<const glm::vec3> outgoing,
                                     std::span<const float> outgoingOrder,
                                     std::span<const glm::vec3> incoming,
                                     std::span<const float> incomingOrder,
                                     bool backward,
                                     float scale) {
    Plan plan;
    plan.order = incomingOrder.size() == incoming.size()
                     ? std::vector<float>(incomingOrder.begin(), incomingOrder.end())
                     : HeightOrder(incoming);
    const bool matched = !outgoing.empty() && !incoming.empty() && scale > 0.f &&
                         outgoing.size() <= kMaxMatchedPoints &&
                         incoming.size() <= kMaxMatchedPoints;
    if (!matched)
        return plan;
    std::vector<glm::vec3> target(incoming.size());
    for (std::size_t i = 0; i < incoming.size(); ++i)
        target[i] = incoming[i] * scale;
    const auto nearest = NearestPoints(outgoing, target);
    plan.start.reserve(incoming.size());
    for (std::size_t i = 0; i < incoming.size(); ++i) {
        plan.start.push_back(PackStart(outgoing[nearest[i]] / scale - incoming[i]));
        if (backward && outgoingOrder.size() == outgoing.size())
            plan.order[i] = 1.f - std::clamp(outgoingOrder[nearest[i]], 0.f, 1.f);
    }
    return plan;
}

} // namespace Luminumbra::Client::App::GrowthMotion
