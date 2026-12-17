#pragma once

#include "body/AimAssist.h"
#include "body/HeldMotion.h"

namespace luminumbra::body {

inline constexpr std::uint16_t kAimSchema = 1;
inline constexpr std::uint16_t kAimBytes = 55;
inline constexpr int kKickScale = 65536;

// Angles use BodyIntent units. The game provides immutable item tuning.
struct AimTuning {
    std::uint8_t raise_ticks = 6;
    std::uint8_t lower_ticks = 4;
    int turn_ppm = 700000;
    int correction_ppm = 250000;
    int retention_ppm = 500000;
    int reference_mass_g = 2000;
    int lag_limit = 3 * 256;
    int lowered_sway = 154;
    int raised_sway = 51;
    std::uint16_t period_ticks = 90;
    int kick_pitch = 256;
    int kick_yaw = 64;
    int decay_ppm = 750000;
};

struct AimItem {
    AimItem(const AimItem&) = delete;
    AimItem& operator=(const AimItem&) = delete;
    std::uint32_t type = 0;
    GripSpec grip;
    Vec3i contact_mm;
    Vec3i sight_mm;
    AimAngles sight_axis;
    AimTuning tuning;
    std::string profile_digest;
    std::string digest;

private:
    AimItem() = default;
    friend std::shared_ptr<const AimItem> CompileAimItem(const BodyProfile&,
                                                         const RigGeometry&,
                                                         std::uint32_t,
                                                         const GripSpec&,
                                                         std::uint16_t,
                                                         const AimTuning&);
};

[[nodiscard]] std::shared_ptr<const AimItem> CompileAimItem(const BodyProfile& profile,
                                                            const RigGeometry& rig,
                                                            std::uint32_t type,
                                                            const GripSpec& grip,
                                                            std::uint16_t sight,
                                                            const AimTuning& tuning);

// One schema-1 ads slice. The presentation adapter reads the published sight
// directly. Neither a visual pose nor a camera is a source of handling data.
struct AimState {
    std::uint16_t phase = 0;    // exact numerator over raise_ticks * lower_ticks
    std::uint16_t fraction = 0; // eased, 0..65535
    std::int16_t lag = 0;
    std::int16_t velocity = 0;
    std::int32_t kick_pitch_q16 = 0;
    std::int32_t kick_yaw_q16 = 0;
    std::uint32_t last_event = 0;
    std::array<std::int16_t, 3> sight_offset_mm{}; // world axes relative to feet
    AimAngles angles;
    BodyKey selected;
    AimAngles correction;
    friend bool operator==(const AimState&, const AimState&) = default;
};

[[nodiscard]] const ResolvedFeature* AimFeature(const BodyProfile& profile);
[[nodiscard]] bool ReadAim(const BodyProfile& profile, const BodyState& state, AimState& out);

struct AimRequest {
    BodyKey owner;
    bool opt_in = false;
    // Game confirmations for this tick, scoped to the resolved owner's epoch.
    // Only a matching newly started handling.use can produce a response.
    std::span<const std::uint32_t> confirmations{};
};

struct AimInputs {
    const AimItem& item;
    std::uint64_t seed;
    std::span<const AimRequest> requests{};
    bool server = false;
    bool mode = false;
    std::span<const AimTarget> targets{};
};

struct AimSample {
    BodyKey owner;
    std::uint64_t tick = 0;
    AimState state;
    std::int32_t turn_cap = 0;
    std::int32_t sway = 0;
    AimRay ray;
    std::uint16_t obstruction = 0;
    AssistResult assist;
    WorkCounter confirmations;
    std::uint32_t event = 0; // zero unless a confirmation was accepted
    friend bool operator==(const AimSample&, const AimSample&) = default;
};

// Bound to one StepCarriers invocation. Nothing escapes scratch before Publish.
class AimPass {
public:
    AimPass(const BodyProfile& profile, const AimInputs& inputs)
        : profile_(profile)
        , inputs_(inputs) {}

    [[nodiscard]] SweepFault Decide(const DecideInput&, const CarryObject*, BipedModules&);
    [[nodiscard]] SweepFault
    Resolve(BodyState&, HandState&, const CarryObject*, const CandidateSet&, CustodyTrace&);
    std::vector<AimSample> samples;

private:
    struct Pending {
        TickInput look;
        std::int16_t old_rate = 0;
        std::uint32_t use = 0;
        bool opt_in = false;
    };
    std::vector<Pending> pending_;
    const BodyProfile& profile_;
    const AimInputs& inputs_;
};
} // namespace luminumbra::body
