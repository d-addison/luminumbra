#include "animation/ActionPose.h"

#include "animation/BodyRootPath.h"
#include "body/BodySweep.h"

#include <algorithm>

namespace luminumbra::body {
namespace {
RootPath Bake(GroundAction action) {
    RootPath path;
    RootPathError error;
    const std::vector<RootKnot> knots = action == GroundAction::Dolphin
                                            ? std::vector<RootKnot>{{0, {}},
                                                                    {4, {0, 270, 800}},
                                                                    {8, {0, 360, 1600}},
                                                                    {12, {0, 270, 2400}},
                                                                    {16, {0, 0, 3200}}}
                                            : std::vector<RootKnot>{{0, {}}, {12, {0, 0, 1920}}};
    if (!RootPathFromKnots(static_cast<std::uint16_t>(action), false, knots, path, error))
        return {};
    return path;
}
} // namespace

const RootPath& DivePath(GroundAction action) {
    static const RootPath dive = Bake(GroundAction::Dive);
    static const RootPath dolphin = Bake(GroundAction::Dolphin);
    return action == GroundAction::Dolphin ? dolphin : dive;
}

std::uint16_t ActionDuration(GroundAction action) {
    switch (action) {
        case GroundAction::Slide:
            return 15;
        case GroundAction::Dive:
            return 12;
        case GroundAction::Dolphin:
            return 16;
        case GroundAction::Stumble:
            return 9;
        case GroundAction::Downed:
            return 12; // earliest clearance check
        case GroundAction::None:
            return 0;
    }
    return 0;
}

ActionPose SampleActionPose(GroundAction action, std::uint16_t elapsed, bool resist_light) {
    if (action == GroundAction::Downed)
        return {90 * 256, 20 * 256, kRigUnit, false};
    if (elapsed >= ActionDuration(action))
        return {};
    if (Diving(action)) {
        const int pitch = std::min<int>(elapsed + 1, 4) * 20 * 256;
        const bool resist = resist_light && elapsed >= 2 && elapsed < 5;
        return {pitch, 15 * 256, resist ? kRigUnit / 2 : kRigUnit, false};
    }
    if (action == GroundAction::Slide)
        return {-25 * 256, 90 * 256, kRigUnit, false};
    const int amount = static_cast<int>(RoundDiv(30 * 256 * (9 - elapsed), 9));
    return {amount, amount, kRigUnit, false};
}

} // namespace luminumbra::body
