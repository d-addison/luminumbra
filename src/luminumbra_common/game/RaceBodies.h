#pragma once

// Body settings of each playable race, read from data/common/game/races.json so that a
// race is data and a missing entry is the body every player had before races existed.
//
// Two groups, with different reach:
//  - View (eye height, how far forward of the body centre the eye sits) moves the camera and
//    the drawn eye. It also decides where an action ray starts, see SettledEye.h, so every
//    machine of a session has to agree on the selectable rows (RaceBodies::SessionDigest).
//  - Build (stance heights, stride, gait speeds) feeds the simulated body through
//    CompileRaceBiped. Peers must compile the same values, so changing one of these in the
//    shipped table is an authority change.

#include "../body/BipedGaits.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {

inline constexpr const char* kRaceBodiesPath = "data/common/game/races.json";

struct RaceBody {
    std::string id = "default";
    // View.
    std::int32_t eye_height_mm = 1700;
    std::int32_t view_forward_mm = 90;
    // Eye height while standing, crouching and prone, in millimetres. All zero means the
    // eye follows the capsule: the standing eye minus what the capsule has sunk.
    std::array<std::int32_t, 3> stance_eye_mm{0, 0, 0};
    // How far forward of the body centre the eye sits standing, crouching and prone, in
    // millimetres. Zero means view_forward_mm.
    std::array<std::int32_t, 3> stance_forward_mm{0, 0, 0};
    // How far ahead of the body centre the wall probe of the own body reaches standing,
    // crouching and prone: past the snout of the race's model in that stance.
    std::array<std::int32_t, 3> wall_reach_mm{700, 700, 700};
    // How much further forward the eye sits when the view tips down, so that it stays clear of the
    // chest: {pitch in whole degrees (0 level, negative looking down), millimetres}, the
    // first entry level and equal to view_forward_mm, pitches falling. What it adds to the
    // level value is added to the stance's forward offset. Empty adds nothing. The action ray
    // reads it too, see SettledEye.h.
    struct ForwardAtPitch {
        std::int32_t pitch_deg = 0;
        std::int32_t forward_mm = 0;
        bool operator==(const ForwardAtPitch&) const = default;
    };
    std::vector<ForwardAtPitch> view_forward_by_pitch;
    // The standing height of the drawn body. Only presentation reads it.
    std::int32_t body_height_mm = 1800;
    // Build: capsule height while standing, crouching and prone.
    std::array<std::int32_t, 3> stance_heights_mm{1800, 1200, 600};
    // One left and one right foot contact per this much full-speed walking.
    std::int32_t stride_mm = body::kDefaultStrideMm;
    // Top speed when walking, sprinting, crouching and crawling.
    std::array<std::int32_t, 4> speeds_mm_s = body::kBalancedSpeedsMmS;
    // Whether a new player can pick this race at the start of a world.
    bool selectable = false;
};

// The eye height for a posture (0 standing, 1 crouching, 2 prone), in millimetres.
[[nodiscard]] std::int32_t StanceEyeMm(const RaceBody& race, std::size_t posture);
// The eye's forward offset for a posture and a camera pitch in degrees (negative looks down), in
// millimetres: the stance's own offset plus what the pitch list adds to its level value,
// interpolated between the listed pitches and held beyond the first and last.
[[nodiscard]] float ViewForwardMm(const RaceBody& race, float pitch_deg, std::size_t posture = 0);
// The same forward distance in whole millimetres from a pitch in 1/256 degree (positive looks
// up), worked out with integers only, so that every machine reaches from the same point.
[[nodiscard]] std::int32_t
SettledForwardMm(const RaceBody& race, std::int32_t pitch_units, std::size_t posture = 0);
// How far the view's centre line runs from the action ray, which starts at the body's eye
// without the forward offset and points the same way, in millimetres.
[[nodiscard]] float ViewRayGapMm(const RaceBody& race, float pitch_deg, std::size_t posture = 0);

// The ray of the wall pull clip for a posture, in metres: its height above the feet (about two
// thirds of the way to the eye, as 1.1 m is for 1.7 m) and its reach ahead of the body centre.
struct WallProbe {
    float height_m = 1.1f;
    float reach_m = 0.7f;
};
[[nodiscard]] WallProbe WallProbeOf(const RaceBody& race, std::size_t posture);

// The body of a player whose race has no entry: today's values.
[[nodiscard]] const RaceBody& DefaultRaceBody();

// Equal in every field except the id, that is, equal as a simulated body and as a view.
[[nodiscard]] bool SameBuild(const RaceBody& a, const RaceBody& b);
[[nodiscard]] bool SameView(const RaceBody& a, const RaceBody& b);

class RaceBodies {
public:
    // Replaces the table. False, with every problem named in `errors`, leaves it unchanged.
    bool Parse(std::string_view text, std::vector<std::string>& errors);
    // A missing file is not an error: the table stays empty and every race is the default.
    bool Read(const std::filesystem::path& root, std::vector<std::string>& errors);

    // The entry of `id`, or the default body when there is none.
    [[nodiscard]] const RaceBody& Find(std::string_view id) const;
    [[nodiscard]] bool Has(std::string_view id) const;
    // The ids that a new player can begin as, in table order.
    [[nodiscard]] std::vector<std::string> Startable() const;
    // What a host gives a player who asks to begin as `requested`: that race when it is
    // startable, otherwise the first startable race. Empty when the table has none, which is
    // also the race of a world without a table. Never refuses, so a newer or older player still
    // joins; it sees the race it was given.
    [[nodiscard]] std::string Admit(std::string_view requested) const;
    [[nodiscard]] const std::vector<RaceBody>& races() const {
        return m_races;
    }
    // A hash of every value of every race in table order, from the parsed values and not the
    // text, so that spacing and notes do not matter. Two machines that read the same
    // table give the same number, on any platform. Zero for an empty table.
    [[nodiscard]] std::uint64_t Digest() const;
    // The same encoding and order, restricted to races that players can use.
    [[nodiscard]] std::uint64_t SessionDigest() const;

private:
    [[nodiscard]] std::uint64_t DigestRows(bool players_only) const;
    std::vector<RaceBody> m_races;
};

// The table of a data root for a session, never null. One that cannot be read leaves it empty
// and names each problem in `errors`, so that every player has the default body.
[[nodiscard]] std::shared_ptr<const RaceBodies> LoadRaceBodies(const std::filesystem::path& root,
                                                               std::vector<std::string>& errors);

} // namespace luminumbra::game
