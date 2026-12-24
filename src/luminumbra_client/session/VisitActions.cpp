#include "VisitActions.h"

#include "luminumbra_common/foliage/SpeciesId.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace Luminumbra::Client {
namespace {
using Kind = world::SessionActionKind;
using Result = world::SessionActionResult;

constexpr float kDigAhead = 5.0f; // as in a world of one's own
constexpr float kFarmAhead = 3.0f;
constexpr float kPickUpAhead = 3.0f;
constexpr float kPickUpBeside = 0.6f; // from the line of sight
constexpr float kThrowAhead = 6.0f;
constexpr float kStrikeAhead = 1.5f;

// The item that the player looks at, or a place at arm's length.
Vec3 PickUpAim(const world::GroundObjectStore& items, const Vec3& eye, const Vec3& front) {
    Vec3 aim = eye + front * (kPickUpAhead - 0.5f);
    float best = kPickUpBeside;
    const auto visit = [&](const world::GroundObject& item) {
        const Vec3 at(static_cast<float>(item.x_mm) * 0.001f,
                      static_cast<float>(item.y_mm) * 0.001f,
                      static_cast<float>(item.z_mm) * 0.001f);
        const float along = std::clamp(glm::dot(at - eye, front), 0.0f, kPickUpAhead);
        const float beside = glm::distance(eye + front * along, at);
        if (beside < best) {
            best = beside;
            aim = at;
        }
    };
    const auto centre = world::SessionActionAim(eye);
    if (!centre)
        return aim;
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
    return aim;
}

const char* Refusal(Kind kind, Result result) {
    switch (result) {
        case Result::Done:
            break;
        case Result::TooFar:
            return "That is too far away.";
        case Result::TooSoon:
            return "Too quick. Try again.";
        case Result::Unavailable:
            return "That does not work here.";
        case Result::Occupied:
            return "Somebody stands there.";
        case Result::NothingThere:
            if (kind == Kind::PickUp)
                return "There is nothing to pick up.";
            return kind == Kind::Strike ? "Nobody is within reach." : "No plant is within reach.";
        case Result::HandsFull:
            return "You cannot carry more.";
        case Result::NothingHeld:
            return "You carry nothing.";
        case Result::NoSeeds:
            return "You have no seeds left.";
        case Result::NotRipe:
            return "It is not ripe yet.";
        case Result::TooHeavy:
            return "That is too heavy to move.";
        case Result::Taken:
            return "Somebody else has it.";
        case Result::Unsupported:
            return "This world does not allow that.";
    }
    return "The host refused that.";
}
} // namespace

std::optional<VisitRequest> AimVisitAction(Kind kind,
                                           const Systems::SHIELD_WorldSystem& terrain,
                                           const world::GroundObjectStore& items,
                                           const Vec3& eye,
                                           const Vec3& front,
                                           std::string_view species,
                                           const world::SessionHands* hands) {
    if (!(glm::length(front) > 0.001f))
        return std::nullopt;
    const Vec3 ahead = glm::normalize(front);
    VisitRequest request{.aim = eye};
    switch (kind) {
        case Kind::Dig:
        case Kind::Fill:
            request.aim = eye + ahead * kDigAhead;
            break;
        case Kind::Plant:
            request.subject = luminumbra::foliage::SpeciesId16(std::string(species));
            [[fallthrough]];
        case Kind::Water:
        case Kind::Fertilize:
        case Kind::Harvest: {
            const float level = std::sqrt(ahead.x * ahead.x + ahead.z * ahead.z);
            if (level > 0.001f)
                request.aim += Vec3(ahead.x, 0.0f, ahead.z) * (kFarmAhead / level);
            request.aim.y = terrain.GetTerrainHeightAt(request.aim.x, request.aim.z);
            break;
        }
        case Kind::PickUp:
            request.aim = PickUpAim(items, eye, ahead);
            break;
        case Kind::Throw:
            request.aim = eye + ahead * kThrowAhead;
            request.aim.y =
                std::max(request.aim.y, terrain.GetTerrainHeightAt(request.aim.x, request.aim.z));
            break;
        case Kind::Strike:
            request.aim = eye + ahead * kStrikeAhead;
            break;
        case Kind::Equip: {
            const std::size_t count = hands ? hands->items.size() : 0;
            for (std::size_t i = 1; i <= count; ++i) {
                const auto place = (hands->in_hand + i) % count;
                if (!hands->items[place] || place == hands->in_hand)
                    continue;
                request.subject = static_cast<std::uint32_t>(place);
                return request;
            }
            return std::nullopt;
        }
    }
    return request;
}

std::string VisitActionText(Kind kind, Result result, const world::SessionHands& hands) {
    if (result != Result::Done)
        return Refusal(kind, result);
    const auto carried =
        std::ranges::count_if(hands.items, [](const auto& item) { return item.has_value(); });
    switch (kind) {
        case Kind::PickUp:
            return "Picked up. You carry " + std::to_string(carried) + " of " +
                   std::to_string(hands.items.size()) + ".";
        case Kind::Throw:
            return "Thrown. You carry " + std::to_string(carried) + " of " +
                   std::to_string(hands.items.size()) + ".";
        case Kind::Equip:
            return "Item " + std::to_string(hands.in_hand + 1) + " in hand.";
        default:
            return {};
    }
}

} // namespace Luminumbra::Client
