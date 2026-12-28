#pragma once

// A body that walks, crouches or crawls for a camera, so its view and its figure can be
// photographed in the real world and the real renderer without a person at the keys. QA only:
// nothing here runs unless --timelapse-body is given.
//
// The script is not a replay. It presses the same stance and moves the same stick that a pad
// does, and the body, its camera clamp, its step sounds and its figure answer as they do in play.

#include "luminumbra_client/game/CharacterPack.h"
#include "luminumbra_client/input/GamepadInput.h"
#include "luminumbra_common/game/RaceBodies.h"

#include <array>
#include <cstdint>
#include <glm/vec3.hpp>
#include <optional>
#include <string>

namespace Luminumbra::Rendering {
class Camera;
}
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

class LocalBodySession;

struct BodyShotOptions {
    enum class Stance : std::uint8_t {
        Stand,
        Crouch,
        Crawl
    };
    enum class View : std::uint8_t {
        First,
        Outside
    };
    enum class Place : std::uint8_t {
        Open,
        Wall,
        Corner,
        Ceiling
    };
    bool enabled = false;
    std::string race; // an id of the race table
    Stance stance = Stance::Stand;
    float speed = 0.0f; // metres per second along the view; 0 stands still
    View view = View::First;
    float pitch = 0.0f;    // degrees, up is positive
    float yaw = 0.0f;      // degrees turned to the right from the way the body starts
    float distance = 3.0f; // metres from the body, for the outside view
    float angle = 90.0f;   // degrees around the body from its front; 90 is its right side
    Place place = Place::Open;
    // Metres from the feet to the wall or the corner's walls, or from the feet to the underside
    // of the ceiling.
    float gap = 0.7f;
};

// Reads --timelapse-body and the options that go with it (-stance, -speed, -view, -pitch,
// -yaw, -distance, -angle, -place, -gap). No value, with the reason in error, for a request that is
// refused. The race is checked against the table by the caller, which owns the table.
[[nodiscard]] std::optional<BodyShotOptions>
ParseBodyShot(int argc, char* argv[], int timelapse_frames, std::string& error);

// What the script can read of the body, once a frame.
struct BodyShotReading {
    std::uint8_t posture = 0;
    float pitch = 0.0f; // degrees of the view
    float yaw = 0.0f;   // degrees of the view
};

struct BodyShotCommand {
    Input::GamepadFrame frame;
    double look_dx = 0.0; // as a mouse: right is positive
    double look_dy = 0.0; // as a mouse: up is positive
};

// Decides the input of one frame: the stance a press at a time, the view by closing the
// remaining angle, and the stick once both are there and the place is ready.
class BodyShotDriver {
public:
    // `speeds_mm_s` is the race's four top speeds: walk, sprint, crouch, crawl.
    BodyShotDriver(const BodyShotOptions& options, const std::array<std::int32_t, 4>& speeds_mm_s);

    // `ready` is false while the place is not built, so the body stays where it is. `halt` holds
    // a body that has walked up to a wall: the game slides a body along a wall it walks at, and
    // the shot wants it standing at the wall.
    [[nodiscard]] BodyShotCommand
    Step(const BodyShotReading& reading, bool ready, bool halt = false);

    [[nodiscard]] bool StanceReached() const {
        return stance_reached_;
    }
    [[nodiscard]] bool ViewReached() const {
        return view_reached_;
    }
    // A press that the body never answered, for example under a ceiling that blocks the stance.
    [[nodiscard]] bool StanceRefused() const {
        return stance_refused_;
    }
    [[nodiscard]] bool Moving() const {
        return moving_;
    }
    // Everything asked for has held for a short while.
    [[nodiscard]] bool Settled() const {
        return steady_ >= kSteadyFrames;
    }
    static constexpr int kSteadyFrames = 30;
    // The stick length and whether Sprint is held, for the speed asked for in the stance asked for.
    struct Pace {
        float stick = 0.0f;
        bool sprint = false;
    };
    [[nodiscard]] Pace PaceFor() const;

private:
    BodyShotOptions options_;
    std::array<std::int32_t, 4> speeds_ = {};
    std::optional<float> start_yaw_ = std::nullopt;
    std::uint8_t last_posture_ = 0;
    int waiting_ = -1; // frames since a press, or -1 when none is waiting
    bool stance_reached_ = false;
    bool stance_refused_ = false;
    bool view_reached_ = false;
    bool moving_ = false;
    float best_remaining_ = 1.0e9f;
    int stalled_ = 0;
    int steady_ = 0;
};

// The wall, the corner or the ceiling, built from filled terrain spheres in front of a body that
// stands at `feet` (metres) and faces `ahead`. True once built; false while the terrain there is
// not ready, in which case it can be tried again.
[[nodiscard]] bool BuildBodyShotPlace(world::GameSession& session,
                                      const BodyShotOptions& options,
                                      const glm::vec3& feet,
                                      const glm::vec3& ahead);

// Where the outside camera stands and what it looks at, `pivot` metres above the feet.
struct BodyShotOutsidePose {
    glm::vec3 position{0.0f};
    glm::vec3 target{0.0f};
};
[[nodiscard]] BodyShotOutsidePose OutsidePose(const BodyShotOptions& options,
                                              const glm::vec3& feet,
                                              const glm::vec3& ahead,
                                              float pivot);

// Frames before the place is dug, for the ground's water to have been admitted.
inline constexpr int kPlaceAfterFrames = 240;
// A body that walks at a wall stops this far from it (metres, measured from its middle).
inline constexpr float kHaltAtWallMetres = 0.55f;

// What main_client holds: the options, the driver and the state of the place.
class BodyShot {
public:
    void Configure(const BodyShotOptions& options) {
        options_ = options;
        driver_.reset();
        built_ = false;
        frames_ = 0;
    }
    [[nodiscard]] bool enabled() const {
        return options_.enabled;
    }
    [[nodiscard]] const BodyShotOptions& options() const {
        return options_;
    }
    // Which figure draws the body: the one with a head for the outside view.
    [[nodiscard]] CharacterRole Role() const {
        return options_.view == BodyShotOptions::View::Outside ? CharacterRole::Visitor
                                                               : CharacterRole::Player;
    }
    // Once a frame, in place of the pad: reads the camera, builds the place when the body
    // stands, and sends the frame to the player's host.
    void Drive(LocalBodySession& player,
               world::GameSession& session,
               const Rendering::Camera& camera,
               const std::array<std::int32_t, 4>& speeds_mm_s,
               double seconds);
    // After the player's own Present: puts an outside camera round the body.
    void Frame(const LocalBodySession& player,
               Rendering::Camera& camera,
               const luminumbra::game::RaceBody& race);
    // Whether the shot is as asked: the stance and the view are there, the place is built and the
    // pace has held for a while. Captures wait for it, and give up after a long time.
    [[nodiscard]] bool Settled();
    [[nodiscard]] const BodyShotDriver* driver() const {
        return driver_ ? &*driver_ : nullptr;
    }
    [[nodiscard]] bool built() const {
        return built_;
    }

private:
    BodyShotOptions options_;
    std::optional<BodyShotDriver> driver_;
    bool built_ = false;
    int logged_ = 0;
    int waited_ = 0;
    int frames_ = 0;
    // The view angles of the body, kept before an outside camera replaces them.
    std::optional<std::array<float, 2>> seen_; // pitch, yaw
};

} // namespace Luminumbra::Client::App
