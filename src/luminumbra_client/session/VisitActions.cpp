#include "VisitActions.h"

#include "ItemInSight.h"
#include "luminumbra_common/foliage/SpeciesId.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client {
namespace {
using Kind = world::SessionActionKind;
using Result = world::SessionActionResult;

constexpr float kDigAhead = 5.0f; // as in a world of one's own
constexpr float kFarmAhead = 3.0f;
constexpr float kThrowAhead = 6.0f;

// The item that the player looks at, or a place at arm's length.
Vec3 PickUpAim(const world::GroundObjectStore& items, const Vec3& eye, const Vec3& front) {
    if (const auto item = ItemInSight(items, eye, front))
        return Vec3(static_cast<float>(item->x_mm) * 0.001f,
                    static_cast<float>(item->y_mm) * 0.001f,
                    static_cast<float>(item->z_mm) * 0.001f);
    return eye + front * (kPickUpAhead - 0.5f);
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
            if (kind == Kind::TakeOut)
                return "Somebody took it.";
            if (kind == Kind::TakeToPack || kind == Kind::TakeAll)
                return "There is nothing left to take.";
            if (kind == Kind::PutFromPack || kind == Kind::HoldFromPack ||
                kind == Kind::ArrangePack || kind == Kind::EatFromPack)
                return "It is no longer in your pack.";
            if (kind == Kind::OpenContainer || kind == Kind::CloseContainer || kind == Kind::PutIn)
                return "It is gone.";
            return "No plant is within reach.";
        case Result::HandsFull:
            return "You cannot carry more.";
        case Result::NothingHeld:
            return "You carry nothing.";
        case Result::NotFood:
            return "That is not food.";
        case Result::Spoiled:
            return "That food has spoiled.";
        case Result::NotHungry:
            return "You are not hungry.";
        case Result::NoSeeds:
            return "You have no seeds left.";
        case Result::NotRipe:
            return "It is not ripe yet.";
        case Result::TooHeavy:
            return "That is too heavy to move.";
        case Result::Taken:
            return "Somebody else has it.";
        case Result::NotOpen:
            return "It is not open.";
        case Result::NoRoom:
            if (kind == Kind::TakeToPack || kind == Kind::TakeAll || kind == Kind::StowInPack ||
                kind == Kind::ArrangePack)
                return "Your pack is full.";
            return "There is no room for it.";
        case Result::NotAccepted:
            return "That does not go in there.";
        case Result::Unsupported:
            return "This world does not allow that.";
        case Result::Down:
            return "You cannot do that now.";
        case Result::Missing:
            return kind == Kind::RepairItem ? "You carry nothing to mend it with."
                                            : "You do not carry what that needs.";
        case Result::NeedsTool:
            return "You need a tool for that.";
        case Result::NeedsFire:
            return "That is made at a fire.";
        case Result::Whole:
            return "It needs no repair.";
        case Result::Stale:
            return "That is no longer the one you chose.";
        case Result::NotUsable:
            return "That cannot be used for this.";
        case Result::NoSocket:
            return "That tool has no place for a cell.";
        case Result::NoMaterial:
            return "You carry nothing to repair it with.";
        case Result::Contested:
            return "Wait until your hands are done.";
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
        case Kind::Eat: // from the own hand
            break;
        case Kind::Strike:
            return std::nullopt;    // the body swings
        case Kind::ChooseDeathCost: // VisitClient::ChooseDeathCost
        case Kind::Watch:           // VisitClient::Watch
        case Kind::TendFire:        // VisitClient::TendFire knows the hearth
        case Kind::OpenContainer:   // VisitClient::UseContainer knows the container
        case Kind::CloseContainer:
        case Kind::TakeOut:
        case Kind::PutIn:
        case Kind::TakeToPack:
        case Kind::PutFromPack:
        case Kind::TakeAll:
        case Kind::StowInPack: // and the pack screen what is in the pack
        case Kind::HoldFromPack:
        case Kind::ArrangePack:
        case Kind::EatFromPack:
        case Kind::MakeItem: // and the pack screen what to make
        case Kind::RepairItem:
        case Kind::InstallCell:
        case Kind::EjectCell:
        case Kind::SwapCell:
        case Kind::SwapToolCells:
        case Kind::RepairCell:
        case Kind::CrankCell:
            return std::nullopt;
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
