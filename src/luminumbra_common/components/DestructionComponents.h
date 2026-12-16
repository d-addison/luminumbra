#pragma once

// sim.destruction - opt-in DESTRUCTIBLE objects: the simulation-side state of a
// prop that can crack, break into pre-fractured pieces and settle into rubble.
// Contract and rationale: docs/destruction.md.
//
// LOAD-BEARING RULES (determinism contract):
//   * Everything here is integer / fixed-point sim truth. Positions are
//     millimetres, rotations are quantised int16 quaternions, thresholds are
//     plain integers carried in this component (no dependency on any material
//     registry). Nothing reads wall-clock, std::random or libm transcendentals.
//   * DestructibleComponent is the OPT-IN marker. A registry with no instance
//     does ZERO destruction work, never creates a physics world and contributes
//     nothing to any hash, so the canonical headless roster stays byte-identical.
//   * The component is the whole persisted/replicated truth. Jolt bodies are a
//     derived, rebuildable view (see systems/DestructionSystem.h).

#include <array>
#include <cstdint>

namespace Luminumbra::Components {

// Count budgets. Justification: docs/destruction.md "Caps".
inline constexpr std::uint32_t kMaxFracturePieces = 64;      // fragments per object
inline constexpr std::uint32_t kMaxFractureLinks = 256;      // support links per object
inline constexpr std::uint32_t kMaxCarveSpheres = 4;         // terrain carve spheres per object
inline constexpr std::uint32_t kMaxActiveDebrisBodies = 256; // awake dynamic bodies per region
inline constexpr std::uint32_t kMaxRubbleRecords = 1024;     // frozen rubble pieces per region
inline constexpr std::uint32_t kDebrisLifetimeTicks = 600;   // 20 s at 30 Hz, then freeze in place
inline constexpr std::uint32_t kReleaseWaveTicks = 3;        // ticks between support-loss waves
inline constexpr std::uint32_t kCarveRetryLimit = 8;         // refusals before a carve is given up

// Lifecycle of the whole object. Monotonic: it only moves forward.
enum class DestructionStage : std::uint8_t {
    Intact = 0,  // below the crack threshold; no physics, no cost
    Cracked = 1, // crack-stage chips released; fragment view active
    Broken = 2,  // break threshold crossed; links cut, unsupported pieces falling
    Settled = 3, // nothing left in flight
    Count
};

enum class FragmentState : std::uint8_t {
    Attached = 0, // part of the standing structure (static in the debris world)
    Pending = 1,  // lost support; falls at release_tick
    Free = 2,     // dynamic debris body
    Rubble = 3,   // frozen at a quantised rest pose (static)
    Culled = 4,   // removed by the rubble cap; no body, no pose
    Count
};

enum class CarveState : std::uint8_t {
    None = 0,    // nothing to carve (no spheres, or not broken yet)
    Pending = 1, // break happened; spheres still to be applied
    Applied = 2, // every sphere applied exactly once; never re-applied
    Refused = 3, // given up (no hook, or the terrain path kept refusing)
    Count
};

// One fragment's persisted/replicated record. 40 bytes of sim truth plus a
// runtime-only body handle that is never hashed, saved or sent.
struct FragmentRecord {
    std::uint8_t state = 0; // FragmentState
    std::uint8_t pad[3] = {0, 0, 0};
    std::uint32_t release_tick = 0; // Pending: tick it falls. Free/Rubble: tick it started/settled.
    std::int32_t pos_mm[3] = {0, 0, 0};         // world position, Free/Rubble only
    std::int16_t rot_q[4] = {0, 0, 0, 0};       // quaternion xyzw * 32767, Free/Rubble only
    std::int32_t lin_vel_mm_s[3] = {0, 0, 0};   // Free only
    std::int32_t ang_vel_mrad_s[3] = {0, 0, 0}; // Free only

    // --- runtime only (derived; rebuilt after a restore) ---
    std::uint32_t runtime_body = 0; // debris-world body handle, 0 = none
};

struct DestructibleComponent {
    // Stable identity. Unique per object; sorts every cross-object loop.
    std::uint64_t stable_id = 0;
    // Topology digest of the registered FractureSet this object uses.
    std::uint64_t fracture_digest = 0;

    // World placement: origin in millimetres, yaw in quarter turns (0..3). Quarter
    // turns keep object-to-world exact (no sin/cos in sim truth).
    std::int32_t origin_mm[3] = {0, 0, 0};
    std::uint8_t yaw_quarter = 0;
    // World height of the support plane under the object (mm). Debris that lands
    // here rests; see docs/destruction.md for the terrain-collider gap.
    std::int32_t ground_y_mm = 0;

    // Plain-number health model. Damage accumulates; thresholds are in the same unit.
    std::int32_t damage = 0;
    std::int32_t crack_threshold = 100;
    std::int32_t break_threshold = 200;
    // Radius (mm) of the link cut around the hit point when the object breaks.
    std::int32_t cut_radius_mm = 1200;
    // Initial speed (mm/s) given to a fragment at the hit point; falls off with distance.
    std::int32_t impulse_mm_s = 3000;

    std::uint8_t stage = 0;              // DestructionStage
    std::uint8_t carve_state = 0;        // CarveState
    std::uint8_t carve_applied_mask = 0; // bit per sphere already carved
    std::uint8_t carve_retries = 0;

    // The hit that crossed the latest threshold. Break seed derives from it.
    std::uint32_t stage_tick = 0; // tick of the latest stage change
    std::uint32_t break_tick = 0; // tick the object broke (0 = never)
    std::int32_t hit_mm[3] = {0, 0, 0};
    std::int32_t hit_dir_milli[3] = {0, 1000, 0}; // unit hit direction * 1000

    // Bit i set = support link i of the FractureSet is cut (links are sorted, so the
    // index is stable for a given digest).
    std::uint64_t link_cut[4] = {0, 0, 0, 0};

    std::array<FragmentRecord, kMaxFracturePieces> fragments{};

    // Runtime only: the debris-world view has been built for this object.
    bool bodies_ready = false;
    std::uint32_t runtime_ground = 0;

    DestructionStage stage_value() const {
        return static_cast<DestructionStage>(stage);
    }
    FragmentState fragment_state(std::uint32_t index) const {
        return static_cast<FragmentState>(fragments[index].state);
    }
};

} // namespace Luminumbra::Components
