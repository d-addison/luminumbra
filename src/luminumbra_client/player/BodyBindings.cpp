#include "player/BodyBindings.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client {
namespace {
namespace body = luminumbra::body;

// In the right-handed rig, forward (+Z) cross up (+Y) is right (-X).
// Positive yaw about +Y also turns +Z towards +X. Convert right-positive
// controls here so motion, posture, gaze and the camera share the rig frame.
constexpr int kBodyRightX = -1;

constexpr std::int8_t AxisIndex(body::BodyAxis axis) {
    return static_cast<std::int8_t>(axis);
}

BodyActionMeaning AxisMeaning(body::BodyAxis axis, std::int8_t sign) {
    BodyActionMeaning meaning;
    meaning.axis = AxisIndex(axis);
    meaning.axis_sign = sign;
    return meaning;
}

BodyActionMeaning HeldMeaning(std::uint64_t bit) {
    BodyActionMeaning meaning;
    meaning.held_bit = bit;
    return meaning;
}

BodyActionMeaning
VerbMeaning(std::uint8_t verb_namespace, std::uint8_t verb, std::uint64_t held_bit = 0) {
    BodyActionMeaning meaning;
    meaning.verb_namespace = verb_namespace;
    meaning.verb = verb;
    meaning.held_bit = held_bit;
    return meaning;
}

BodyActionMeaning PaceMeaning(std::int8_t step) {
    BodyActionMeaning meaning;
    meaning.pace_step = step;
    return meaning;
}

double Finite(float value) {
    return std::isfinite(value) ? static_cast<double>(value) : 0.0;
}
} // namespace

BodyActionMeaning BodyMeaning(InputAction action) {
    using body::BodyAxis;
    namespace v = body::verbs;
    switch (action) {
        case InputAction::MoveForward:
            return AxisMeaning(BodyAxis::Forward, 1);
        case InputAction::MoveBack:
            return AxisMeaning(BodyAxis::Forward, -1);
        case InputAction::MoveLeft:
            return AxisMeaning(BodyAxis::Strafe, -1);
        case InputAction::MoveRight:
            return AxisMeaning(BodyAxis::Strafe, 1);
        case InputAction::NoclipUp:
            return AxisMeaning(BodyAxis::Vertical, 1);
        case InputAction::NoclipDown:
            return AxisMeaning(BodyAxis::Vertical, -1);
        case InputAction::LeanLeft:
            return AxisMeaning(BodyAxis::Lean, -1);
        case InputAction::LeanRight:
            return AxisMeaning(BodyAxis::Lean, 1);
        case InputAction::BankLeft:
            return AxisMeaning(BodyAxis::Bank, -1);
        case InputAction::BankRight:
            return AxisMeaning(BodyAxis::Bank, 1);
        case InputAction::StanceTrimUp:
            return AxisMeaning(BodyAxis::StanceTrim, 1);
        case InputAction::StanceTrimDown:
            return AxisMeaning(BodyAxis::StanceTrim, -1);
        case InputAction::Sprint:
            return HeldMeaning(body::kHeldSprint);
        case InputAction::FreeLook:
            return HeldMeaning(body::kHeldFreeLook);
        case InputAction::Aim:
            return HeldMeaning(body::kHeldAim);
        case InputAction::PaceDown:
            return PaceMeaning(-1);
        case InputAction::PaceUp:
            return PaceMeaning(1);
        case InputAction::Jump:
            return VerbMeaning(v::kCore, v::kJump);
        case InputAction::Crouch:
            return VerbMeaning(v::kCore, v::kStanceStep);
        case InputAction::Traverse:
            return VerbMeaning(v::kCore, v::kTraverse);
        case InputAction::Dismount:
            return VerbMeaning(v::kCore, v::kDismount);
        case InputAction::Cancel:
            return VerbMeaning(v::kCore, v::kCancel);
        case InputAction::Use:
            return VerbMeaning(v::kHandling, v::kUse);
        case InputAction::Melee:
            return VerbMeaning(v::kHandling, v::kMelee);
        case InputAction::Guard:
            return VerbMeaning(v::kHandling, v::kGuard, body::kHeldGuard);
        case InputAction::Throw:
            return VerbMeaning(v::kHandling, v::kThrow);
        case InputAction::Reload:
            return VerbMeaning(v::kHandling, v::kReload);
        case InputAction::Grab:
            return VerbMeaning(v::kHandling, v::kGrab, body::kHeldGrab);
        case InputAction::Mount:
            return VerbMeaning(v::kHandling, v::kMount);
        default:
            // ToggleNoclip, free camera and farming stay with their local or game owners.
            return {};
    }
}

bool HasBodyMeaning(InputAction action) {
    const BodyActionMeaning meaning = BodyMeaning(action);
    return meaning.axis >= 0 || meaning.held_bit != 0 || meaning.verb != 0 ||
           meaning.pace_step != 0;
}

const body::VerbSpec* BodyVerbSpec(InputAction action) {
    const BodyActionMeaning meaning = BodyMeaning(action);
    if (meaning.verb == 0)
        return nullptr;
    return body::FindVerbSpec(meaning.verb_namespace, meaning.verb);
}

bool BodyToggleable(InputAction action) {
    if (BodyMeaning(action).held_bit != 0)
        return true;
    const body::VerbSpec* spec = BodyVerbSpec(action);
    return spec && spec->hold;
}

std::int16_t QuantizeBodyAxis(double value) {
    if (!std::isfinite(value))
        return 0;
    const double clamped = std::clamp(value, -1.0, 1.0);
    return static_cast<std::int16_t>(std::lround(clamped * body::kAxisMax));
}

std::uint16_t QuantizeBodyPace(double scale) {
    if (!std::isfinite(scale))
        return 0;
    const double clamped = std::clamp(scale, 0.0, 1.0);
    return static_cast<std::uint16_t>(std::lround(clamped * 65535.0));
}

BodyMotion ComposeBodyMotion(const BodyControlSample& sample, std::size_t pace_level) {
    BodyMotion motion;
    std::array<double, body::kAxisCount> sums{};
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (!sample.active.test(i))
            continue;
        const BodyActionMeaning meaning = BodyMeaning(static_cast<InputAction>(i));
        if (meaning.axis >= 0)
            sums[static_cast<std::size_t>(meaning.axis)] += meaning.axis_sign;
    }
    const auto strafe = static_cast<std::size_t>(body::BodyAxis::Strafe);
    const auto forward = static_cast<std::size_t>(body::BodyAxis::Forward);
    const auto lean = static_cast<std::size_t>(body::BodyAxis::Lean);

    // Keys and the left stick share one wish vector on the unit disc. The direction is
    // normalized; the clamped radius becomes pace, scaled once by the walk level.
    const double x = kBodyRightX * (sums[strafe] + Finite(sample.stick_x));
    const double y = sums[forward] + Finite(sample.stick_y);
    const double length = std::sqrt(x * x + y * y);
    if (length > 0.0) {
        const double radius = std::min(length, 1.0);
        const double level = kBodyPaceLevels[std::min(pace_level, kBodyPaceLevels.size() - 1)];
        motion.axes[strafe] = QuantizeBodyAxis(x / length);
        motion.axes[forward] = QuantizeBodyAxis(y / length);
        motion.pace = QuantizeBodyPace(radius * level);
    }

    sums[lean] = kBodyRightX * (sums[lean] + Finite(sample.lean));
    for (std::size_t axis = 0; axis < body::kAxisCount; ++axis) {
        if (axis == strafe || axis == forward)
            continue;
        motion.axes[axis] = QuantizeBodyAxis(sums[axis]);
    }
    return motion;
}

std::uint64_t ComposeBodyHeld(const BodyActionSet& active) {
    std::uint64_t held = 0;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (active.test(i))
            held |= BodyMeaning(static_cast<InputAction>(i)).held_bit;
    }
    return held;
}

std::uint8_t BodySectorFromMotion(std::int16_t strafe, std::int16_t forward) {
    if (strafe == 0 && forward == 0)
        return 0;
    // tan(22.5 degrees) ~= 4142 / 10000 splits the circle into eight equal sectors.
    constexpr std::int64_t kTanNumerator = 4142;
    constexpr std::int64_t kTanDenominator = 10000;
    const std::int64_t ax = strafe < 0 ? -static_cast<std::int64_t>(strafe) : strafe;
    const std::int64_t ay = forward < 0 ? -static_cast<std::int64_t>(forward) : forward;
    if (ax * kTanDenominator <= ay * kTanNumerator)
        return forward > 0 ? 1 : 5;
    // Sectors count clockwise from forward, independently of the rig axes.
    const bool right = kBodyRightX * strafe > 0;
    if (ay * kTanDenominator <= ax * kTanNumerator)
        return right ? 3 : 7;
    if (forward > 0)
        return right ? 2 : 8;
    return right ? 4 : 6;
}

BodyControlSample BodySampleFromGamepad(const Input::GamepadFrame& frame) {
    BodyControlSample sample;
    sample.active = frame.held;
    sample.active.reset(static_cast<std::size_t>(InputAction::LeanLeft));
    sample.active.reset(static_cast<std::size_t>(InputAction::LeanRight));
    sample.stick_x = frame.move_x;
    sample.stick_y = frame.move_y;
    sample.lean = frame.lean;
    return sample;
}

std::optional<body::BodyEdge> MakeBodyEdge(InputAction action,
                                           body::EdgeDirection direction,
                                           const BodyMotion& motion,
                                           const BodyEdgeContext& context) {
    const body::VerbSpec* spec = BodyVerbSpec(action);
    if (!spec)
        return std::nullopt;
    body::BodyEdge edge;
    edge.verb_namespace = spec->verb_namespace;
    edge.verb = spec->verb;
    edge.direction = direction;
    if (direction == body::EdgeDirection::Up)
        return edge;
    const std::uint8_t sector =
        BodySectorFromMotion(motion.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)],
                             motion.axes[static_cast<std::size_t>(body::BodyAxis::Forward)]);
    if (spec->sector == body::Payload::Required)
        edge.sector = sector == 0 ? 1 : sector;
    else if (spec->sector == body::Payload::Optional)
        edge.sector = sector;
    if (spec->target != body::Payload::Forbidden)
        edge.target = context.target;
    if (spec->seat != body::Payload::Forbidden)
        edge.seat = context.seat;
    if (spec->addressed != body::Payload::Forbidden)
        edge.addressed = context.cancel_target;
    return edge;
}

void BodyLookAccumulator::AddMouse(double dx, double dy, double degrees_per_pixel) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(degrees_per_pixel))
        return;
    m_yaw += dx * degrees_per_pixel;
    m_pitch += dy * degrees_per_pixel;
}

void BodyLookAccumulator::AddStick(double x, double y, double degrees_per_second, double seconds) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(degrees_per_second) ||
        !std::isfinite(seconds) || seconds <= 0.0)
        return;
    m_yaw += x * degrees_per_second * seconds;
    m_pitch += y * degrees_per_second * seconds;
}

BodyLookAccumulator::Delta BodyLookAccumulator::Take() {
    const auto take = [](double& degrees) {
        const auto units = static_cast<std::int64_t>(std::llround(degrees * 256.0));
        const std::int16_t clamped = body::ClampLookDelta(units);
        // Keep only the sub-unit remainder; a clamped excess is consumed, not replayed.
        degrees = units == clamped ? degrees - static_cast<double>(units) / 256.0 : 0.0;
        return clamped;
    };
    Delta delta;
    delta.yaw = static_cast<std::int16_t>(kBodyRightX * take(m_yaw));
    delta.pitch = take(m_pitch);
    return delta;
}

void BodyLookAccumulator::Clear() {
    m_yaw = 0.0;
    m_pitch = 0.0;
}

BodyActionSet ActionOwners::Update(InputDevice source,
                                   const DeviceHolds& held,
                                   const BodyActionSet& toggle,
                                   const BodyActionSet& latched) {
    const auto active = (held.All() & ~toggle) | latched;
    auto& current = m_owned[static_cast<std::size_t>(source)];
    current |= active & ~m_previous;
    current &= held.Of(source) | latched;
    m_previous = active;
    BodyActionSet result;
    for (auto& actions : m_owned) {
        actions &= active;
        result |= actions;
    }
    return result;
}

BodyActionSet BodyToggleLatch::Apply(InputDevice source,
                                     const DeviceHolds& held,
                                     const BodyActionSet& pressed,
                                     const BodyActionSet& toggle) {
    auto enabled = toggle;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (enabled.test(i) && !BodyToggleable(static_cast<InputAction>(i)))
            enabled.reset(i);
    }
    m_latched = (m_latched ^ pressed) & enabled;
    return m_owners.Update(source, held, enabled, m_latched);
}

} // namespace Luminumbra::Client
