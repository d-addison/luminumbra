#pragma once

// Root-led action paths (luminumbra.body_root_path.v1).
//
// Physics leads ordinary travel. Only root-led actions (mantle, vault, dive, stumble, melee lunge)
// may move the body along an authored path. The reviewed path is a list of integer knots, so the
// authority tick curve never depends on a clip: a clip is checked against the knots at import
// (clip-free parity), its root translation and yaw are removed from the visual track, and the
// runtime advances the baked curve one fixed tick at a time.
//
// Path space is the body frame at the action start: millimetres along model +X (left), +Y (up)
// and +Z (forward), yaw in 1/256 degree about +Y. Cumulative values are rounded once per tick and
// each step is the difference of two rounded cumulative values, so no motion is lost to rounding.
// A loop repeats its steps; its seam adds nothing and skips nothing.
//
// The runtime proposes the nominal step plus a bounded warp toward the admitted target: at most
// 20% of the nominal step length and 5 degrees of yaw per tick. The warp is computed from what was
// proposed, never from what was achieved, so blocked distance is dropped and never repaid.
//
// Neutral engine code: no client, renderer or gameplay header is included. The standalone asset
// processor compiles this file directly.

#include "SkinnedMeshFormat.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {

inline constexpr std::string_view kRootPathSchema = "luminumbra.body_root_path.v1";
inline constexpr std::string_view kRootSourceSchema = "luminumbra.body_root_source.v1";
inline constexpr uint32_t kRootTicksPerSecond = 30;
inline constexpr uint32_t kMaxRootPathTicks = 900; // 30 s at the fixed tick
inline constexpr int64_t kMaxRootPathMm = 100'000; // 100 m from the action start
inline constexpr int64_t kRootYawUnitsPerDegree = 256;
inline constexpr int64_t kMaxRootPathYaw = 4 * 360 * kRootYawUnitsPerDegree;
inline constexpr int64_t kRootWarpLengthPercent = 20;
inline constexpr int64_t kRootWarpYawUnits = 5 * kRootYawUnitsPerDegree;
inline constexpr size_t kMaxRootPaths = 16;
inline constexpr int64_t kRootParityTolerance = 1; // mm or yaw units at any tick

struct RootPathError {
    std::string rule;
    std::string message;
};

// One tick of motion in path space.
struct RootStep {
    int32_t x = 0, y = 0, z = 0, yaw = 0;
    friend bool operator==(const RootStep&, const RootStep&) = default;
};

// A cumulative displacement in path space.
struct RootPoint {
    int64_t x = 0, y = 0, z = 0, yaw = 0;
    friend bool operator==(const RootPoint&, const RootPoint&) = default;
};

struct RootKnot {
    uint32_t tick = 0;
    RootPoint at;
    friend bool operator==(const RootKnot&, const RootKnot&) = default;
};

struct RootPath {
    uint16_t actionPath = 0; // rig action path ID (> 0)
    bool loop = false;
    std::vector<RootStep> steps; // one per tick of one cycle
    friend bool operator==(const RootPath&, const RootPath&) = default;
};

// Cumulative displacement after `ticks` ticks; a loop is unrolled cycle by cycle.
RootPoint RootPathPoint(const RootPath& path, uint64_t ticks);

// Procedural path: piecewise-linear integer interpolation between cumulative knots, rounding half
// away from zero. The first knot is tick 0 at the origin; a loop must end at its start heading.
bool RootPathFromKnots(uint16_t actionPath,
                       bool loop,
                       const std::vector<RootKnot>& knots,
                       RootPath& out,
                       RootPathError& error);

// Sample one clip cycle at the fixed tick. The clip may animate the root joint's translation and
// rotation (step or linear keys) but no ancestor of it, and its duration is a whole number of
// ticks. Translation is taken through the bind transform of the root's ancestors into model space;
// yaw is the twist about model +Y of the root's rotation relative to time zero, unwrapped tick by
// tick. Leaves `out.actionPath` at zero.
bool ExtractRootPath(const animation::AnimClipAsset& clip,
                     const std::vector<animation::Lms2Joint>& joints,
                     uint32_t rootJoint,
                     bool loop,
                     RootPath& out,
                     RootPathError& error);

// Remove the consumed root translation and yaw from the visual track: every translation key holds
// the time-zero value and every rotation key loses its model +Y twist relative to time zero.
bool StripRootMotion(animation::AnimClipAsset& clip,
                     const std::vector<animation::Lms2Joint>& joints,
                     uint32_t rootJoint,
                     RootPathError& error);

// Same tick count and loop flag, and every cumulative value within `tolerance`.
bool CompareRootPaths(const RootPath& reviewed,
                      const RootPath& extracted,
                      int64_t tolerance,
                      RootPathError& error);

// Runtime progress through one action. `proposed` and `nominal` drive the warp; `achieved` and
// `blocked` record what physics allowed and are never fed back into a proposal.
struct RootCursor {
    uint32_t tick = 0;   // ticks proposed in the current cycle
    uint32_t cycles = 0; // completed loop cycles
    RootPoint nominal;   // nominal steps proposed in the current cycle
    RootPoint proposed;  // sum of proposals over the action
    RootPoint achieved;  // sum of settled displacement
    RootPoint blocked;   // proposed minus achieved; dropped, never repaid
    bool pending = false;
    RootStep last;
};

// Propose the next tick. With a target (one-shot paths only) the remaining correction is spread
// over the remaining ticks and clamped to the warp limits.
bool ProposeRootStep(const RootPath& path,
                     RootCursor& cursor,
                     const RootPoint* target,
                     RootStep& out,
                     RootPathError& error);

// Record the displacement physics achieved for the pending proposal.
bool SettleRootStep(RootCursor& cursor, const RootStep& achieved, RootPathError& error);

// True when `proposed` differs from `nominal` by at most 20% of its length and 5 degrees of yaw.
bool RootWarpWithinLimits(const RootStep& nominal, const RootStep& proposed);

// A baked path as published beside a rig generation. `clip` names the visual clip whose root
// motion was removed (empty for a procedural-only path) and `clipSha256` digests its LANM bytes.
struct BakedRootPath {
    RootPath path;
    std::string clip;
    std::string clipSha256;
    std::string authoritySha256; // rig companion authority digest
    friend bool operator==(const BakedRootPath&, const BakedRootPath&) = default;
};

std::string EncodeBakedRootPath(const BakedRootPath& baked);
// Strict readback: canonical bytes only, every field and range checked.
bool ReadBakedRootPath(std::string_view bytes, BakedRootPath& out, RootPathError& error);

// Authored source beside a rigged asset: which clips are root-led and their reviewed knots.
struct RootPathSourceEntry {
    uint16_t actionPath = 0;
    std::string clip; // empty: procedural only
    bool loop = false;
    std::vector<RootKnot> knots;
};

// Strict parse: no duplicate or unknown keys, action paths unique and declared by the rig, clip
// names unique.
bool ParseRootPathSource(std::string_view json,
                         const std::vector<uint16_t>& rigActionPaths,
                         std::vector<RootPathSourceEntry>& out,
                         RootPathError& error);

} // namespace luminumbra::body
