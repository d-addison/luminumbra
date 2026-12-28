#include "PropSites.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Luminumbra::World {
namespace {

constexpr std::uint64_t kPropSalt = 0x1505; // names the prop layer in the scatter's streams
constexpr std::int32_t kCellBias = 1 << 23;
constexpr std::uint64_t kCellMask = (1u << 24) - 1;
constexpr unsigned kOrdinalBits = 4, kCellBits = 24;
constexpr unsigned kPieceShift = kOrdinalBits + 2 * kCellBits;
constexpr std::uint64_t kPieceMask = 0xF;
static_assert(kPieceShift + 4 == 56 && kMaxPropPieces <= kPieceMask);

constexpr float kCellShare = 1.0f / 6.0f; // of the cells have props
constexpr float kMaxSlope = 0.35f;
constexpr float kAboveWater = 0.3f;
// The collision ground and the visible ground must agree, or there is an opening.
constexpr float kGroundTolerance = 0.1f;
// Steps from the first prop of a group to the others.
constexpr auto kGroup = std::to_array<std::array<float, 2>>({{0, 0}, {1.5f, 0.3f}, {-0.4f, 1.6f}});

double Height(const ScatterQueries& queries, float x, float z) {
    return static_cast<double>(queries.terrain_height(x, z));
}

} // namespace

std::uint64_t PropId(std::int32_t cell_x, std::int32_t cell_z, unsigned ordinal) {
    const auto packed = [](std::int32_t cell) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(cell) + kCellBias) & kCellMask;
    };
    return kPropIdMarker | (packed(cell_x) << (kOrdinalBits + kCellBits)) |
           (packed(cell_z) << kOrdinalBits) | (ordinal & 0xFu);
}

std::uint64_t PropPieceId(std::uint64_t whole, std::size_t piece) {
    return whole | (static_cast<std::uint64_t>(piece) << kPieceShift);
}

std::size_t PropPieceOf(std::uint64_t id) {
    return static_cast<std::size_t>((id >> kPieceShift) & kPieceMask);
}

std::uint64_t PropWholeOf(std::uint64_t id) {
    return id & ~(kPieceMask << kPieceShift);
}

bool ValidPropId(std::uint64_t id) {
    return (id >> 56) == 1 && PropPieceOf(id) <= kMaxPropPieces && (id & 0xF) < kGroup.size();
}

PropCell PropCellAt(double x, double z) {
    constexpr double kLimit = kCellBias - 1;
    const auto cell = [&](double metres) {
        return static_cast<std::int32_t>(
            std::clamp(std::floor(metres / kPropCellSize), -kLimit, kLimit));
    };
    return {cell(x), cell(z)};
}

PropCell PropCellOf(std::uint64_t id) {
    const auto unpacked = [](std::uint64_t bits) {
        return static_cast<std::int32_t>(bits & kCellMask) - kCellBias;
    };
    return {unpacked(id >> (kOrdinalBits + kCellBits)), unpacked(id >> kOrdinalBits)};
}

glm::dquat PropTilt(const glm::dvec3& normal) {
    return glm::normalize(glm::dquat(1.0 + normal.y, normal.z, 0.0, -normal.x));
}

std::vector<PropSite> PropSites(std::uint64_t seed,
                                const PropCatalog& catalog,
                                const RockSiteRules& rules,
                                const ScatterQueries& queries,
                                PropCell cell) {
    std::vector<PropSite> out;
    if (catalog.kinds.empty())
        return out;
    ScatterSite roll;
    roll.rng = ScatterKey(seed, cell.x, cell.z, kPropSalt);
    if (roll.draw() >= kCellShare)
        return out;
    const auto scope = queries.read_scope ? queries.read_scope() : nullptr;
    const auto count =
        1 + static_cast<std::size_t>(roll.draw() * static_cast<float>(kGroup.size()));
    // Far enough from the border that a group stays in its own cell.
    constexpr float kMargin = 4.0f, kInner = static_cast<float>(kPropCellSize) - 2 * kMargin;
    const float center_x =
        static_cast<float>(cell.x * kPropCellSize) + kMargin + roll.draw() * kInner;
    const float center_z =
        static_cast<float>(cell.z * kPropCellSize) + kMargin + roll.draw() * kInner;
    const float side = roll.draw() < 0.5f ? -1.0f : 1.0f;
    float last_reach = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto pick =
            static_cast<std::size_t>(roll.draw() * static_cast<float>(catalog.kinds.size()));
        const float turn = roll.draw();
        const auto& kind = catalog.kinds[std::min(pick, catalog.kinds.size() - 1)];
        const auto& shape = kind.whole;
        // Large props do not stand in each other.
        if (i > 0 && shape.reach + last_reach > 1.3f)
            continue;
        const float x = center_x + side * kGroup[i][0];
        const float z = center_z + side * kGroup[i][1];
        const auto away = glm::vec2(x, z) - rules.clear_center;
        if (glm::dot(away, away) < rules.clear_radius_m * rules.clear_radius_m)
            continue;
        const float height = queries.terrain_height(x, z);
        if (!std::isfinite(height) || height <= queries.water_level(x, z) + kAboveWater ||
            GradientSlope(queries, x, z) > kMaxSlope)
            continue;
        const auto ground = PropGround(queries, x, height, z);
        if (!ground || !(std::abs(*ground - height) < kGroundTolerance))
            continue;
        constexpr float kProbe = 0.75f;
        const double rise_x =
            (Height(queries, x + kProbe, z) - Height(queries, x - kProbe, z)) / (2.0 * kProbe);
        const double rise_z =
            (Height(queries, x, z + kProbe) - Height(queries, x, z - kProbe)) / (2.0 * kProbe);
        if (!(rise_x * rise_x + rise_z * rise_z <= 0.25))
            continue;
        const auto normal = glm::normalize(glm::dvec3(-rise_x, 1.0, -rise_z));
        // Any turn between a half turn left and right, without trigonometry.
        const double y = 2.0 * turn - 1.0;
        const auto rotation = glm::normalize(
            PropTilt(normal) * glm::dquat(std::sqrt(std::max(0.0, 1.0 - y * y)), 0.0, y, 0.0));
        PropSite site;
        site.id = PropId(cell.x, cell.z, static_cast<unsigned>(i));
        site.kind = kind.key;
        site.rotation = glm::normalize(glm::quat(rotation));
        site.ground = height;
        site.position = glm::dvec3(x, height, z) - normal * static_cast<double>(shape.low.y);
        out.push_back(site);
        last_reach = std::max(last_reach, shape.reach);
    }
    return out;
}

} // namespace Luminumbra::World
