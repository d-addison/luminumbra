#include "ThrownHits.h"

#include "body/BodySweep.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::game {
namespace {
using Point = std::array<std::int64_t, 3>;

// Every ground item weighs the same until the catalogue describes them.
constexpr std::uint32_t kItemMassG = 1000;
constexpr std::int64_t kStepMm = 50;
constexpr std::int64_t kHarmlessMmS = 3000; // a drop from the hand is slower at the ground

// `at` counts in parts of a millimetre, `scale` of them for each.
bool Touches(const CombatTarget& target,
             const Point& at,
             std::int64_t radius_mm,
             std::int64_t scale = 1) {
    const std::int64_t round = std::max<std::int64_t>(target.radius_mm, 1);
    const auto low = target.feet_mm[1] + round;
    const auto high = std::max(low, target.feet_mm[1] + target.height_mm - round);
    const auto reach = (round + radius_mm) * scale;
    const Point gap{at[0] - target.feet_mm[0] * scale,
                    at[1] - std::clamp(at[1], low * scale, high * scale),
                    at[2] - target.feet_mm[2] * scale};
    if (std::ranges::any_of(gap, [&](auto part) { return std::abs(part) > reach; }))
        return false;
    return gap[0] * gap[0] + gap[1] * gap[1] + gap[2] * gap[2] <= reach * reach;
}

// The part of the last step after which the item touched the target. A capsule is convex, so
// there is one such place between a point outside and a point inside.
constexpr std::int64_t kParts = 1024;
constexpr std::int64_t kFine = 256;

std::int64_t EntryPart(const CombatTarget& target,
                       const Point& from_mm,
                       const Point& to_mm,
                       std::int64_t step,
                       std::int64_t steps,
                       std::int64_t radius_mm) {
    std::int64_t outside = -1;
    std::int64_t inside = kParts;
    while (inside - outside > 1) {
        const auto part = outside + (inside - outside) / 2;
        Point at{};
        for (std::size_t axis = 0; axis < 3; ++axis)
            at[axis] =
                from_mm[axis] * kFine +
                body::RoundDiv((to_mm[axis] - from_mm[axis]) * kFine * ((step - 1) * kParts + part),
                               steps * kParts);
        (Touches(target, at, radius_mm, kFine) ? inside : outside) = part;
    }
    return inside;
}
} // namespace

std::optional<StruckTarget> FirstStruck(std::span<const CombatTarget> targets,
                                        const Point& from_mm,
                                        const Point& to_mm,
                                        std::int64_t radius_mm) {
    if (targets.empty())
        return std::nullopt;
    std::int64_t longest = 0;
    for (std::size_t axis = 0; axis < 3; ++axis)
        longest = std::max(longest, std::abs(to_mm[axis] - from_mm[axis]));
    const auto steps = std::max<std::int64_t>(1, (longest + kStepMm - 1) / kStepMm);
    for (std::int64_t step = 1; step <= steps; ++step) {
        Point at{};
        for (std::size_t axis = 0; axis < 3; ++axis)
            at[axis] = from_mm[axis] + body::RoundDiv((to_mm[axis] - from_mm[axis]) * step, steps);
        const CombatTarget* first = nullptr;
        std::int64_t entry = 0;
        for (const auto& target : targets) {
            if (!Touches(target, at, radius_mm))
                continue;
            const auto part = EntryPart(target, from_mm, to_mm, step, steps, radius_mm);
            // Only an exact tie goes by the number.
            if (!first || part < entry || (part == entry && target.id < first->id)) {
                first = &target;
                entry = part;
            }
        }
        if (first)
            return StruckTarget{*first, at};
    }
    return std::nullopt;
}

bool ThrownImpact(const StruckTarget& struck,
                  const std::array<std::int32_t, 3>& velocity_mm_s,
                  body::BodyImpact& out) {
    const std::array<std::int64_t, 3> v{velocity_mm_s[0], velocity_mm_s[1], velocity_mm_s[2]};
    const auto speed = static_cast<std::int64_t>(
        body::ISqrt(static_cast<std::uint64_t>(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])));
    if (speed <= kHarmlessMmS || (v[0] == 0 && v[2] == 0))
        return false;
    body::RoleContact contact;
    contact.layer = body::ContactLayer::Hurt;
    contact.item = body::ItemRegion::Blunt;
    contact.closing_mm_s = static_cast<std::int32_t>(speed);
    contact.hit.point_mm = struck.at_mm;
    contact.hit.target.body = {body::BodyKind::Creature, struck.target.id, 1};
    // The target is pushed the way the item flew.
    for (std::size_t axis = 0; axis < 3; ++axis)
        contact.hit.normal[axis] =
            static_cast<std::int16_t>(body::RoundDiv(-v[axis] * body::kQ15One, speed));
    if (!LiveEffects{}.Evaluate({contact,
                                 body::Defense::Open,
                                 kItemMassG,
                                 std::max<std::uint32_t>(struck.target.mass_g, 1)},
                                out))
        return false;
    out.id.target = contact.hit.target.body;
    return true;
}

} // namespace luminumbra::game
