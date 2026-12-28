#pragma once

// Integer motion of one full body for one 30 Hz tick.
//
// IntegrateAndConstrain turns the body's velocity into a displacement with a
// signed remainder kept per axis, carries the body with a moving support by
// its local anchor, then resolves the displacement through at most
// kSweepPassBudget sweeps: each hit clips the inward part of the remaining
// displacement and velocity and keeps the tangent. A grounded body that meets
// a wall it cannot walk on tries a step with three clear casts (up, across,
// down) and a walkable landing no higher than the profile's step; a capsule
// left on the step's edge stands on it. Steep surfaces block horizontal
// motion and are never climbed by pushing into them. A posture
// change that grows the shape set is accepted only if the larger set fits
// where the body ends; otherwise it is refused as a whole.
//
// A controller that reports its wish (MotionRequest::limit_slide) gets a second
// limit on a wall it cannot walk on. The wish is clipped by the same contacts
// as the velocity, and the speed along the wall is capped at the wish's share
// of the travel direction. The controller turns a clipped velocity toward the
// wish by at most its turn cap and then rescales it to full speed, so without
// the cap every approach steeper than the cap slid at about cos(cap) of the
// walking speed. Shallow approaches (velocity equal to the wish), open ground,
// walkable ground, solids that push, bodies and bodies without a wish are
// unchanged. Within the limit, a previous contact normal that the clipped
// motion violates by no more than kSlideToleranceMm is not folded into a
// crease: two almost parallel facets of a lumpy wall would otherwise zero the
// slide for good.
//
// A turn (MotionRequest::delta_yaw) is not dropped by a contact. The part that
// came before the first contact is kept; the rest is granted after the
// translation, by a pure-rotation cast and a clearance check at the end pose:
// the body may keep or reduce its overlap with the world and with its peers'
// end paths, never grow it. The granted yaw is the whole remainder or the
// first of four halvings that passes, else none. Open-field turns are exact.
//
// Every failure (a budget, an overflowing sum, a refused candidate set) stops
// the body at the last certified position and names the reason; nothing is
// truncated silently. The last certified position is certified only at the
// time of the window it was found in: it is NOT proven free at the end of the
// tick against solids that move, or against neighbours. StepBodies proves the
// end pose before it lets a faulted body publish (see BodyStep.h, Isolation).
// The pass, cast, probe and candidate budgets belong to the body's whole tick:
// the pair phase's re-integrations spend what the first integration left, and
// the contacts a result lists are those of its last integration. On SDF
// terrain the default profile matches the character controller's 50 degree
// slope and 0.7 m step.

#include "BodyState.h"
#include "BodySweep.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace luminumbra::body {

// Standard biped capabilities: step to 0.35 m and walk slopes to 45 degrees
// inclusive.
inline constexpr std::int32_t kStepUpMm = 350;
inline constexpr std::int32_t kLayerStepMm = 700;
// 9.81 m/s^2 for one 30 Hz tick, in mm/s, rounded.
inline constexpr std::int32_t kGravityPerTickMmS = 327;
// The landing probe looks this far past the step contact along the motion.
inline constexpr std::int64_t kStepProbeLeadMm = 20;
// A repeated touch on a surface already clipped this tick that approaches by
// no more than this over the cast is sliding contact, not a new hit.
inline constexpr std::int64_t kSlideToleranceMm = kContactGapMm;
// A steep support contact is an edge the body stands on when a walkable
// surface lies within this height of the contact point.
inline constexpr std::int64_t kPerchToleranceMm = kContactGapMm + kDistanceSlackMm;

struct MotionProfile {
    std::int32_t step_up_mm = kStepUpMm;
    std::int32_t snap_down_mm = kStepUpMm; // ground following while supported
    std::int32_t gravity_per_tick_mm_s = kGravityPerTickMmS;
};

struct MotionRequest {
    std::int32_t delta_yaw = 0;               // own turn this tick, yaw units
    const SweepShapeSet* expand_to = nullptr; // a posture change to test at the end pose
    // The controller's wish (x, z in mm/s). With `limit_slide` set, a contact
    // with a wall also clips this wish, and the body's horizontal speed after
    // the clip may not exceed what the clipped wish gives along its travel.
    bool limit_slide = false;
    std::array<std::int32_t, 2> wish_mm_s{};
};

struct MotionResult {
    SweepFault fault = SweepFault::None;
    std::uint8_t passes = 0;
    std::uint8_t step_casts = 0; // casts spent on accepted and refused steps
    bool stepped = false;
    bool grounded = false;
    bool expanded = false;          // expand_to fits at the end pose
    bool expansion_refused = false; // expand_to overlaps; the old shapes stay
    std::vector<SweepHit> contacts; // the hit that ended each pass, in order
};

// A surface is walkable when its upward normal is within 45 degrees of +Y,
// inclusive: ny >= 0 and ny^2 >= nx^2 + nz^2 on the Q15 normal.
[[nodiscard]] bool Walkable(const std::array<std::int16_t, 3>& normal);

// Layered terrain uses the standing controller's inclusive 50 degree limit.
[[nodiscard]] bool WalkableTerrain(const std::array<std::int16_t, 3>& normal);
[[nodiscard]] bool WalkableContact(const SweepTarget& target,
                                   const std::array<std::int16_t, 3>& normal);

// FNV-1a over every field of a target: the SupportFrame::support_id.
[[nodiscard]] std::uint64_t TargetDigest(const SweepTarget& target);

// Advances `state` by one tick against `candidates` (posed over the tick).
// state.velocity_mm_s is the wanted velocity; it comes back clipped. On a
// fault the state holds the last certified position and the fault is returned
// (also in result.fault). A faulted candidate set moves nothing.
[[nodiscard]] SweepFault IntegrateAndConstrain(BodyState& state,
                                               const SweepShapeSet& shapes,
                                               const MotionRequest& request,
                                               const CandidateSet& candidates,
                                               const MotionProfile& profile,
                                               WorkBudget& budget,
                                               MotionResult& result);

} // namespace luminumbra::body
