#include "body/BodySoundEvents.h"

#include "animation/ActionPose.h"
#include "body/Buoyancy.h"
#include "body/TraversalAdmission.h"

#include <algorithm>
#include <cmath>

namespace luminumbra::body {
namespace {

// A one-tick support gap on a stair falls at about 330 mm/s. It is a step.
constexpr std::int32_t kLandMmS = 500;
constexpr std::int32_t kTakeoffMmS = 2500;
// Hardest shipped braking loses 1200 mm/s in a tick.
constexpr std::int64_t kImpactMmS = 2500;
constexpr std::uint64_t kStrokeTicks = 30;
constexpr std::int64_t kStrokeMmS = 300;

std::int64_t FlatSpeed(const BodyState& state) {
    const auto x = static_cast<double>(state.velocity_mm_s[0]);
    const auto z = static_cast<double>(state.velocity_mm_s[2]);
    return std::llround(std::sqrt(x * x + z * z));
}

} // namespace

BodySoundAction SoundAction(const BodyState& state) {
    for (const auto& slice : state.modules) {
        if (slice.version != kTraversalSchema || slice.bytes.size() != kTraversalBytes)
            continue;
        switch (static_cast<Traversal>(slice.bytes.front())) {
            case Traversal::Vault:
                return BodySoundAction::Vault;
            case Traversal::Mantle:
                return BodySoundAction::Mantle;
            case Traversal::Ladder:
                return BodySoundAction::Ladder;
            case Traversal::Climb:
                return BodySoundAction::Climb;
            default:
                break;
        }
    }
    switch (ActiveGroundAction(state)) {
        case GroundAction::None:
            return BodySoundAction::None;
        case GroundAction::Slide:
            return BodySoundAction::Slide;
        case GroundAction::Dive:
            return BodySoundAction::Dive;
        case GroundAction::Dolphin:
            return BodySoundAction::Dolphin;
        case GroundAction::Stumble:
            return BodySoundAction::Stumble;
        case GroundAction::Downed:
            return BodySoundAction::Downed;
    }
    return BodySoundAction::Unknown;
}

void CollectBodySounds(const BodyState& previous,
                       const BodyState& current,
                       std::vector<BodySoundEvent>& out) {
    if (previous.key != current.key || previous.session_epoch != current.session_epoch ||
        current.tick != previous.tick + 1)
        return;
    const auto before = SoundAction(previous);
    const auto now = SoundAction(current);
    const auto speed = FlatSpeed(current);
    const auto emit = [&](BodySoundKind kind, std::uint8_t detail, std::int64_t strength) {
        BodySoundEvent event;
        event.id = {current.key, current.session_epoch, current.tick, kind, detail};
        event.position_mm = current.position_mm;
        event.speed_mm_s = static_cast<std::uint32_t>(std::max<std::int64_t>(0, strength));
        event.gait = current.gait;
        event.posture = current.posture;
        event.medium = current.medium;
        event.action = kind == BodySoundKind::ActionEnd ? before : now;
        out.push_back(event);
    };

    const auto swim = static_cast<std::uint8_t>(SurfaceMode::Swim);
    const bool swimming = current.medium == swim;
    const bool was_supported = previous.support.kind != SupportKind::None;
    const bool supported = current.support.kind != SupportKind::None && !swimming;

    const bool restarted =
        now != BodySoundAction::None && current.action_start_tick != previous.action_start_tick;
    if (before != BodySoundAction::None && (before != now || restarted))
        emit(BodySoundKind::ActionEnd, static_cast<std::uint8_t>(before), speed);
    if (now != BodySoundAction::None && (before != now || restarted))
        emit(BodySoundKind::ActionStart, static_cast<std::uint8_t>(now), speed);
    if (previous.medium != current.medium)
        emit(BodySoundKind::Medium, current.medium, std::abs(previous.velocity_mm_s[1]));
    if (previous.posture != current.posture)
        emit(BodySoundKind::Stance, current.posture, speed);

    const bool landed = !was_supported && supported && previous.velocity_mm_s[1] <= -kLandMmS;
    if (landed)
        emit(BodySoundKind::Land, 0, -static_cast<std::int64_t>(previous.velocity_mm_s[1]));
    if (was_supported && current.support.kind == SupportKind::None && !swimming &&
        current.velocity_mm_s[1] >= kTakeoffMmS)
        emit(BodySoundKind::Jump, 0, current.velocity_mm_s[1]);

    const auto lost = FlatSpeed(previous) - speed;
    if (before == now && lost >= kImpactMmS)
        emit(BodySoundKind::Impact, 0, lost);

    // One stride is a full turn of the phase, with a foot contact at each half.
    // A landing is already the contact of its tick.
    const auto advance = static_cast<std::uint16_t>(current.gait_phase - previous.gait_phase);
    const auto foot = static_cast<std::uint8_t>(current.gait_phase >> 15);
    if (supported && was_supported && !landed && now == BodySoundAction::None && advance > 0 &&
        advance < 32768 && foot != previous.gait_phase >> 15)
        emit(BodySoundKind::Footstep, foot, speed);
    if (swimming && previous.medium == swim && current.tick % kStrokeTicks == 0 &&
        speed >= kStrokeMmS)
        emit(BodySoundKind::Stroke, 0, speed);
}

std::string_view BodySoundCue(const BodySoundEvent& event) {
    const bool wade = event.medium == static_cast<std::uint8_t>(SurfaceMode::Wade);
    switch (event.id.kind) {
        case BodySoundKind::Footstep: {
            // Idle covers the last contact of a stop.
            constexpr std::array<std::string_view, kBodySoundGaits> dry{
                "step.walk", "step.walk", "step.sprint", "step.crouch", "step.crawl", "step.limp"};
            constexpr std::array<std::string_view, kBodySoundGaits> wet{"step.wade",
                                                                        "step.wade",
                                                                        "step.wade_fast",
                                                                        "step.wade",
                                                                        "step.wade_crawl",
                                                                        "step.wade"};
            if (event.gait >= kBodySoundGaits)
                return {};
            return wade ? wet[event.gait] : dry[event.gait];
        }
        case BodySoundKind::Jump:
            return wade ? "jump.wade" : "jump.takeoff";
        case BodySoundKind::Land:
            if (wade)
                return "land.wade";
            return event.speed_mm_s >= 8000 ? "land.hard" : "land.soft";
        case BodySoundKind::Impact:
            return "body.impact";
        case BodySoundKind::Stance: {
            constexpr std::array<std::string_view, kBodySoundPostures> rows{
                "stance.stand", "stance.crouch", "stance.prone"};
            return event.id.detail < rows.size() ? rows[event.id.detail] : std::string_view{};
        }
        case BodySoundKind::Medium: {
            constexpr std::array<std::string_view, kBodySoundMediums> rows{
                "water.exit", "water.wade_enter", "water.swim_enter", "water.leave_surface"};
            return event.id.detail < rows.size() ? rows[event.id.detail] : std::string_view{};
        }
        case BodySoundKind::Stroke:
            return "water.stroke";
        case BodySoundKind::ActionStart:
        case BodySoundKind::ActionEnd: {
            constexpr auto count = static_cast<std::size_t>(BodySoundAction::Unknown);
            constexpr std::array<std::string_view, count> start{"",
                                                                "slide.start",
                                                                "dive.start",
                                                                "dolphin.start",
                                                                "stumble.start",
                                                                "downed.start",
                                                                "vault.start",
                                                                "mantle.start",
                                                                "ladder.start",
                                                                "climb.start"};
            constexpr std::array<std::string_view, count> end{"",
                                                              "slide.end",
                                                              "dive.end",
                                                              "dolphin.end",
                                                              "stumble.end",
                                                              "downed.end",
                                                              "vault.end",
                                                              "mantle.end",
                                                              "ladder.end",
                                                              "climb.end"};
            const auto action = static_cast<std::size_t>(event.action);
            if (action >= count)
                return {};
            return event.id.kind == BodySoundKind::ActionStart ? start[action] : end[action];
        }
        case BodySoundKind::Count:
            break;
    }
    return {};
}

} // namespace luminumbra::body
