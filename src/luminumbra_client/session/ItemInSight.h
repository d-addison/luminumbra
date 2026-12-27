#pragma once

#include "luminumbra_common/world/GroundObjectStore.h"
#include "luminumbra_common/world/SessionAction.h"

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace Luminumbra::Client {

inline constexpr float kPickUpAhead = 3.0f;
inline constexpr float kPickUpBeside = 0.6f; // from the line of sight

// The ground item nearest to the line of sight, within reach of a stoop. The lower id wins a tie.
[[nodiscard]] inline std::optional<world::GroundObject>
ItemInSight(const world::GroundObjectStore& items,
            const Vec3& eye,
            const Vec3& front,
            const std::deque<world::GroundObject>* waiting = nullptr,
            bool ground_available = true) {
    std::optional<world::GroundObject> found;
    float best = kPickUpBeside;
    const auto visit = [&](const world::GroundObject& item) {
        const Vec3 at(static_cast<float>(item.x_mm) * 0.001f,
                      static_cast<float>(item.y_mm) * 0.001f,
                      static_cast<float>(item.z_mm) * 0.001f);
        const float along = std::clamp(glm::dot(at - eye, front), 0.0f, kPickUpAhead);
        const float beside = glm::distance(eye + front * along, at);
        if (beside < best || (found && beside == best && item.id < found->id)) {
            best = beside;
            found = item;
        }
    };
    // Grabs address waiting drops by ID. Only the ground region search needs an aim.
    if (waiting)
        std::ranges::for_each(*waiting, visit);
    // An ineligible ground item must not hide a drop at the same position.
    if (!ground_available)
        return found;
    const auto centre = world::SessionActionAim(eye);
    if (!centre)
        return found;
    constexpr std::int64_t kNear = 4000;
    std::vector<world::RegionKey> seen;
    for (const auto x : {-kNear, kNear}) {
        for (const auto z : {-kNear, kNear}) {
            world::GroundObject probe;
            probe.x_mm = (*centre)[0] + x;
            probe.z_mm = (*centre)[2] + z;
            const auto region = world::GroundObjectStore::region_of(probe);
            if (std::ranges::find(seen, region) != seen.end())
                continue;
            seen.push_back(region);
            items.for_each_in_region(region, visit);
        }
    }
    return found;
}

// The same for a session that exposes its ground items, waiting drops and pickup room.
template<typename Session>
    requires requires(const Session& session) {
        { session.GetGroundObjects() } -> std::convertible_to<const world::GroundObjectStore&>;
        { session.WaitingDrops() } -> std::convertible_to<const std::deque<world::GroundObject>&>;
        { session.GroundPickupRoom() } -> std::convertible_to<std::uint64_t>;
    }
[[nodiscard]] inline std::optional<world::GroundObject>
ItemInSight(const Session& session, const Vec3& eye, const Vec3& front) {
    return ItemInSight(session.GetGroundObjects(),
                       eye,
                       front,
                       &session.WaitingDrops(),
                       session.GroundPickupRoom() != 0);
}

} // namespace Luminumbra::Client
