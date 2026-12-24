#pragma once

#include "body/BodyState.h"

#include <string_view>
#include <vector>

namespace luminumbra::body {

// Sound events are a pure function of two committed neighbour states. Nothing
// here is stored in a state, hashed or read back by the simulation.

enum class BodySoundKind : std::uint8_t {
    Footstep,
    Jump,
    Land,
    Impact,
    Stance,
    Medium,
    Stroke,
    ActionStart,
    ActionEnd,
    Count
};

// Ground actions and traversals share one numbering for sound lookup.
enum class BodySoundAction : std::uint8_t {
    None,
    Slide,
    Dive,
    Dolphin,
    Stumble,
    Downed,
    Vault,
    Mantle,
    Ladder,
    Climb,
    Unknown,
    Count
};

inline constexpr std::uint8_t kBodySoundGaits = 6;    // idle, walk, sprint, crouch, prone, limp
inline constexpr std::uint8_t kBodySoundPostures = 3; // stand, crouch, prone
inline constexpr std::uint8_t kBodySoundMediums = 4;  // SurfaceMode

struct BodySoundId {
    BodyKey key;
    std::uint32_t session_epoch = 0;
    std::uint64_t tick = 0;
    BodySoundKind kind = BodySoundKind::Footstep;
    std::uint8_t detail = 0; // foot, new posture, new medium or action

    friend constexpr bool operator==(const BodySoundId&, const BodySoundId&) = default;
};

struct BodySoundEvent {
    BodySoundId id;
    std::array<std::int64_t, 3> position_mm{};
    std::uint32_t speed_mm_s = 0; // step speed, or the speed lost at a contact
    std::uint8_t gait = 0;
    std::uint8_t posture = 0;
    std::uint8_t medium = 0;
    BodySoundAction action = BodySoundAction::None;

    friend constexpr bool operator==(const BodySoundEvent&, const BodySoundEvent&) = default;
};

[[nodiscard]] BodySoundAction SoundAction(const BodyState& state);

// Appends the events of the tick `current` committed. Appends nothing unless
// the states are consecutive ticks of one body in one session.
void CollectBodySounds(const BodyState& previous,
                       const BodyState& current,
                       std::vector<BodySoundEvent>& out);

// The content name of an event, or empty when no row covers it. Callers add
// the surface material to footstep and landing names.
[[nodiscard]] std::string_view BodySoundCue(const BodySoundEvent& event);

} // namespace luminumbra::body
