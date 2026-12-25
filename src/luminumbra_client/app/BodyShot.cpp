#include "BodyShot.h"

#include "luminumbra_client/app/LocalBodySession.h"
#include "luminumbra_client/core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_client/player/InputActions.h"
#include "luminumbra_client/rendering/Camera.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <glm/geometric.hpp>

namespace Luminumbra::Client::App {
using namespace ScenarioHarness;
namespace {

constexpr float kMaxSpeed = 8.0f;
// A press that the body has not answered after this many frames is refused for good, because a
// second press would turn a slow change round.
constexpr int kStanceWaitFrames = 240;
// A view that has not come closer for this many frames is where the body's own limits stop it.
constexpr int kViewStallFrames = 90;
constexpr float kLookGain = 5.0f;
constexpr double kLookStepMax = 100.0;
constexpr float kPitchTolerance = 0.6f;
constexpr float kYawTolerance = 1.0f;
// Filled spheres make the wall, the corner and the ceiling: wide enough to overlap, so the
// face is flat to a few centimetres.
constexpr float kBallRadius = 1.2f;
constexpr float kBallStep = 1.0f;
// A wall is laid closer, so its face is smooth and wide enough that a body that walks at it is
// stopped by it and not led round its end.
constexpr float kWallStep = 0.6f;
constexpr int kWallHalf = 8;

std::optional<float> Number(const std::string& text) {
    float value = 0.0f;
    const char* end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, value);
    if (text.empty() || error != std::errc{} || stop != end || !std::isfinite(value))
        return std::nullopt;
    return value;
}

float Wrap180(float degrees) {
    degrees = std::fmod(degrees, 360.0f);
    if (degrees > 180.0f)
        degrees -= 360.0f;
    if (degrees < -180.0f)
        degrees += 360.0f;
    return degrees;
}

// Whether anything solid stands within the halting distance, at knee height, ahead of a body
// that looks along `yaw`. A voxel wall's face is lumpy, so its normal is not asked: a body that
// is pressed on a slope of it is led along it, which a shot at a wall must not be.
bool WallBefore(const Systems::PhysicsSystem* physics,
                const std::array<std::int64_t, 3>& position_mm,
                float yaw_degrees) {
    if (!physics)
        return false;
    const float yaw = glm::radians(yaw_degrees);
    const glm::vec3 from(static_cast<float>(position_mm[0]) * 0.001f,
                         static_cast<float>(position_mm[1]) * 0.001f + 0.4f,
                         static_cast<float>(position_mm[2]) * 0.001f);
    const glm::vec3 to = from + glm::vec3(std::cos(yaw), 0.0f, std::sin(yaw)) * kHaltAtWallMetres;
    const auto hit = physics->audio_raycast(from, to);
    return hit.hit && !hit.dynamic_body;
}

glm::vec3 FlatAhead(const glm::vec3& ahead) {
    const glm::vec3 flat(ahead.x, 0.0f, ahead.z);
    return glm::length(flat) > 0.01f ? glm::normalize(flat) : glm::vec3(0.0f, 0.0f, -1.0f);
}

glm::vec3 RightOf(const glm::vec3& flat) {
    return {-flat.z, 0.0f, flat.x};
}

struct Raw {
    bool has = false;
    std::string text = {};
};

} // namespace

std::optional<BodyShotOptions>
ParseBodyShot(int argc, char* argv[], int timelapse_frames, std::string& error) {
    using Options = BodyShotOptions;
    Options options;
    options.enabled = HasCommandLineOption(argc, argv, "--timelapse-body");
    const Raw stance{HasCommandLineOption(argc, argv, "--timelapse-body-stance"),
                     GetCommandLineOption(argc, argv, "--timelapse-body-stance", "")};
    const Raw speed{HasCommandLineOption(argc, argv, "--timelapse-body-speed"),
                    GetCommandLineOption(argc, argv, "--timelapse-body-speed", "")};
    const Raw view{HasCommandLineOption(argc, argv, "--timelapse-body-view"),
                   GetCommandLineOption(argc, argv, "--timelapse-body-view", "")};
    const Raw pitch{HasCommandLineOption(argc, argv, "--timelapse-body-pitch"),
                    GetCommandLineOption(argc, argv, "--timelapse-body-pitch", "")};
    const Raw yaw{HasCommandLineOption(argc, argv, "--timelapse-body-yaw"),
                  GetCommandLineOption(argc, argv, "--timelapse-body-yaw", "")};
    const Raw distance{HasCommandLineOption(argc, argv, "--timelapse-body-distance"),
                       GetCommandLineOption(argc, argv, "--timelapse-body-distance", "")};
    const Raw angle{HasCommandLineOption(argc, argv, "--timelapse-body-angle"),
                    GetCommandLineOption(argc, argv, "--timelapse-body-angle", "")};
    const Raw place{HasCommandLineOption(argc, argv, "--timelapse-body-place"),
                    GetCommandLineOption(argc, argv, "--timelapse-body-place", "")};
    const Raw gap{HasCommandLineOption(argc, argv, "--timelapse-body-gap"),
                  GetCommandLineOption(argc, argv, "--timelapse-body-gap", "")};
    if (!options.enabled) {
        if (!stance.has && !speed.has && !view.has && !pitch.has && !yaw.has && !distance.has &&
            !angle.has && !place.has && !gap.has)
            return options;
        error = "--timelapse-body options require --timelapse-body";
        return std::nullopt;
    }
    options.race = GetCommandLineOption(argc, argv, "--timelapse-body", "");
    if (options.race.empty()) {
        error = "--timelapse-body needs the id of a race";
        return std::nullopt;
    }
    if (timelapse_frames <= 0) {
        error = "--timelapse-body requires --timelapse-frames";
        return std::nullopt;
    }
    if (HasCommandLineFlag(argc, argv, "--timelapse-hearth") ||
        HasCommandLineOption(argc, argv, "--cam-pos")) {
        error = "--timelapse-body places its own camera, so it excludes --timelapse-hearth and "
                "--cam-pos";
        return std::nullopt;
    }
    if (stance.has) {
        if (stance.text == "stand")
            options.stance = Options::Stance::Stand;
        else if (stance.text == "crouch")
            options.stance = Options::Stance::Crouch;
        else if (stance.text == "crawl")
            options.stance = Options::Stance::Crawl;
        else {
            error = "--timelapse-body-stance accepts stand, crouch or crawl";
            return std::nullopt;
        }
    }
    if (view.has) {
        if (view.text == "first")
            options.view = Options::View::First;
        else if (view.text == "outside")
            options.view = Options::View::Outside;
        else {
            error = "--timelapse-body-view accepts first or outside";
            return std::nullopt;
        }
    }
    if (place.has) {
        if (place.text == "open")
            options.place = Options::Place::Open;
        else if (place.text == "wall")
            options.place = Options::Place::Wall;
        else if (place.text == "corner")
            options.place = Options::Place::Corner;
        else if (place.text == "ceiling")
            options.place = Options::Place::Ceiling;
        else {
            error = "--timelapse-body-place accepts open, wall, corner or ceiling";
            return std::nullopt;
        }
    }
    struct Field {
        const Raw& raw;
        const char* name;
        float& value;
        float low;
        float high;
        const char* range;
    };
    for (const Field& item : {Field{speed, "--timelapse-body-speed", options.speed, 0.0f,
                                        kMaxSpeed, "0 to 8 metres per second"},
                                Field{pitch, "--timelapse-body-pitch", options.pitch, -89.0f,
                                        89.0f, "-89 to 89 degrees"},
                                Field{yaw, "--timelapse-body-yaw", options.yaw, -180.0f,
                                        180.0f, "-180 to 180 degrees"},
                                Field{distance, "--timelapse-body-distance", options.distance,
                                        1.0f, 10.0f, "1 to 10 metres"},
                                Field{angle, "--timelapse-body-angle", options.angle, -180.0f,
                                        180.0f, "-180 to 180 degrees"},
                                Field{gap, "--timelapse-body-gap", options.gap, 0.3f, 3.0f,
                                        "0.3 to 3 metres"}}) {
        if (!item.raw.has)
            continue;
        const auto number = Number(item.raw.text);
        if (!number || *number < item.low || *number > item.high) {
            error = std::string(item.name) + " accepts " + item.range;
            return std::nullopt;
        }
        item.value = *number;
    }
    if (options.place == Options::Place::Open && gap.has) {
        error = "--timelapse-body-gap needs --timelapse-body-place wall, corner or ceiling";
        return std::nullopt;
    }
    return options;
}

BodyShotDriver::BodyShotDriver(const BodyShotOptions& options,
                               const std::array<std::int32_t, 4>& speeds_mm_s)
    : options_(options), speeds_(speeds_mm_s) {}

BodyShotDriver::Pace BodyShotDriver::PaceFor() const {
    Pace pace;
    const float wanted = options_.speed * 1000.0f;
    const auto posture = static_cast<std::size_t>(options_.stance);
    if (posture == 0) {
        const auto walk = static_cast<float>(std::max(speeds_[0], 1));
        const auto sprint = static_cast<float>(std::max(speeds_[1], 1));
        pace.sprint = wanted > walk;
        pace.stick = std::clamp(pace.sprint ? wanted / sprint : wanted / walk, 0.0f, 1.0f);
    } else {
        pace.stick =
            std::clamp(wanted / static_cast<float>(std::max(speeds_[posture + 1], 1)), 0.0f, 1.0f);
    }
    return pace;
}

BodyShotCommand BodyShotDriver::Step(const BodyShotReading& reading, bool ready, bool halt) {
    BodyShotCommand command;
    command.frame.connected = true;
    if (!start_yaw_)
        start_yaw_ = reading.yaw;

    const auto target = static_cast<std::uint8_t>(options_.stance);
    stance_reached_ = reading.posture == target;
    if (stance_reached_) {
        waiting_ = -1;
    } else if (!stance_refused_) {
        if (waiting_ >= 0 && reading.posture != last_posture_)
            waiting_ = -1; // the body answered; the next step is a new press
        else if (waiting_ >= 0) {
            ++waiting_;
            if (waiting_ > kStanceWaitFrames)
                stance_refused_ = true;
        }
        if (waiting_ < 0 && !stance_refused_) {
            const auto crouch = static_cast<std::size_t>(InputAction::Crouch);
            command.frame.pressed.set(crouch);
            command.frame.held.set(crouch);
            waiting_ = 0;
        }
    }
    last_posture_ = reading.posture;

    const float pitch_error = options_.pitch - reading.pitch;
    const float yaw_error = Wrap180(*start_yaw_ + options_.yaw - reading.yaw);
    const float remaining = std::abs(pitch_error) + std::abs(yaw_error);
    if (!view_reached_) {
        if (remaining + 0.05f < best_remaining_) {
            best_remaining_ = remaining;
            stalled_ = 0;
        } else {
            ++stalled_;
        }
    }
    view_reached_ = (std::abs(pitch_error) <= kPitchTolerance &&
                     std::abs(yaw_error) <= kYawTolerance) ||
                    stalled_ > kViewStallFrames;
    if (std::abs(yaw_error) > kYawTolerance * 0.5f)
        command.look_dx = std::clamp(static_cast<double>(yaw_error * kLookGain), -kLookStepMax,
                                     kLookStepMax);
    if (std::abs(pitch_error) > kPitchTolerance * 0.5f)
        command.look_dy = std::clamp(static_cast<double>(pitch_error * kLookGain), -kLookStepMax,
                                     kLookStepMax);

    moving_ = ready && !halt && (stance_reached_ || stance_refused_) && view_reached_ &&
              options_.speed > 0.0f;
    steady_ = ready && (stance_reached_ || stance_refused_) && view_reached_ ? steady_ + 1 : 0;
    if (moving_) {
        const Pace pace = PaceFor();
        command.frame.move_y = pace.stick;
        if (pace.sprint)
            command.frame.held.set(static_cast<std::size_t>(InputAction::Sprint));
    }
    return command;
}

bool BuildBodyShotPlace(world::GameSession& session,
                        const BodyShotOptions& options,
                        const glm::vec3& feet,
                        const glm::vec3& ahead) {
    using Place = BodyShotOptions::Place;
    if (options.place == Place::Open)
        return true;
    auto* world = session.GetWorldSystem();
    if (!world)
        return false;
    const glm::vec3 front = FlatAhead(ahead);
    const glm::vec3 right = RightOf(front);
    std::vector<glm::vec3> balls;
    const auto wall_ahead = [&] {
        for (int k = -kWallHalf; k <= kWallHalf; ++k) {
            const glm::vec3 base =
                feet + front * (options.gap + kBallRadius) + right * (static_cast<float>(k) * kWallStep);
            const float ground = world->GetTerrainHeightAt(base.x, base.z);
            for (int j = 0; j <= 3; ++j)
                balls.emplace_back(base.x, ground - 0.6f + static_cast<float>(j) * kBallStep, base.z);
        }
    };
    const auto wall_right = [&] {
        const int reach = static_cast<int>(std::ceil((options.gap + kBallRadius) / kWallStep)) + 2;
        for (int m = -2; m <= reach; ++m) {
            const glm::vec3 base =
                feet + right * (options.gap + kBallRadius) + front * (static_cast<float>(m) * kWallStep);
            const float ground = world->GetTerrainHeightAt(base.x, base.z);
            for (int j = 0; j <= 3; ++j)
                balls.emplace_back(base.x, ground - 0.6f + static_cast<float>(j) * kBallStep, base.z);
        }
    };
    if (options.place == Place::Wall || options.place == Place::Corner)
        wall_ahead();
    if (options.place == Place::Corner)
        wall_right();
    if (options.place == Place::Ceiling) {
        for (int a = -2; a <= 2; ++a)
            for (int b = -2; b <= 2; ++b) {
                const glm::vec3 base = feet + front * (static_cast<float>(a) * kBallStep) +
                                       right * (static_cast<float>(b) * kBallStep);
                balls.emplace_back(base.x, feet.y + options.gap + kBallRadius, base.z);
            }
    }
    for (const auto& centre : balls)
        if (!world->PrepareTerrainVoxelEdit(centre, kBallRadius))
            return false;
    auto* physics = session.GetPhysicsSystem();
    // The game tells the region ledger of an edit it makes; an edit it was not told of is a
    // fault there, and the ticks stop.
    for (const auto& centre : balls) {
        if (world->EditTerrainVoxel(centre, kBallRadius, true, physics) > 0)
            session.NotifyGroundObjectEdit(centre);
    }
    return true;
}

BodyShotOutsidePose OutsidePose(const BodyShotOptions& options,
                                const glm::vec3& feet,
                                const glm::vec3& ahead,
                                float pivot) {
    const glm::vec3 front = FlatAhead(ahead);
    const glm::vec3 right = RightOf(front);
    const float angle = glm::radians(options.angle);
    BodyShotOutsidePose pose;
    pose.target = feet + glm::vec3(0.0f, pivot, 0.0f);
    pose.position = pose.target +
                    options.distance * (std::cos(angle) * front + std::sin(angle) * right);
    return pose;
}

void BodyShot::Drive(LocalBodySession& player,
                     world::GameSession& session,
                     const Rendering::Camera& camera,
                     const std::array<std::int32_t, 4>& speeds_mm_s,
                     double seconds) {
    if (!options_.enabled)
        return;
    if (!driver_)
        driver_.emplace(options_, speeds_mm_s);
    const bool needs_place = options_.place != BodyShotOptions::Place::Open;
    // The outside camera is not where the body looks, so the angles are those it had before.
    const BodyShotReading reading{player.State().posture,
                                  seen_ ? (*seen_)[0] : camera.Pitch,
                                  seen_ ? (*seen_)[1] : camera.Yaw};
    const bool at_wall = built_ && options_.place != BodyShotOptions::Place::Ceiling &&
                         WallBefore(session.GetPhysicsSystem(), player.State().position_mm,
                                    reading.yaw);
    const auto command = driver_->Step(reading, !needs_place || built_, at_wall);
    auto& host = player.Host();
    host.ApplyGamepadFrame(command.frame, seconds);
    if (command.look_dx != 0.0 || command.look_dy != 0.0)
        host.OnLook(command.look_dx, command.look_dy);
    // A place is dug into ground whose water has had time to settle: a chunk edited before
    // the water is admitted for it stops the region scheduler.
    ++frames_;
    if (needs_place && !built_ && frames_ >= kPlaceAfterFrames && player.Grounded() &&
        driver_->StanceReached() && driver_->ViewReached()) {
        const auto& at = player.State().position_mm;
        const glm::vec3 feet(static_cast<float>(at[0]) * 0.001f,
                             static_cast<float>(at[1]) * 0.001f,
                             static_cast<float>(at[2]) * 0.001f);
        const float yaw = glm::radians(reading.yaw);
        built_ = BuildBodyShotPlace(session, options_, feet, {std::cos(yaw), 0.0f, std::sin(yaw)});
        if (built_)
            LUMINUMBRA_CORE_INFO("Body shot: place built at {:.2f} {:.2f} {:.2f}",
                                 feet.x,
                                 feet.y,
                                 feet.z);
    }
    const auto note = [&](int bit, bool on, const char* what) {
        if (on && (logged_ & bit) == 0) {
            logged_ |= bit;
            LUMINUMBRA_CORE_INFO("Body shot: {}", what);
        }
    };
    note(1, driver_->StanceReached(), "stance reached");
    note(2, driver_->ViewReached(), "view reached");
    note(4, driver_->Moving(), "moving");
    note(8, driver_->StanceRefused(), "stance refused by the body");
}

bool BodyShot::Settled() {
    // A shot that never comes out is photographed as it is rather than never.
    constexpr int kGiveUpFrames = 4000;
    if (!driver_)
        return false;
    if (driver_->Settled())
        return true;
    if (++waited_ < kGiveUpFrames)
        return false;
    if ((logged_ & 16) == 0) {
        logged_ |= 16;
        LUMINUMBRA_CORE_ERROR("Body shot: not as asked after {} frames; capturing as it is",
                              kGiveUpFrames);
    }
    return true;
}

void BodyShot::Frame(const LocalBodySession& player,
                     Rendering::Camera& camera,
                     const luminumbra::game::RaceBody& race) {
    if (!options_.enabled)
        return;
    seen_ = {camera.Pitch, camera.Yaw};
    if (options_.view != BodyShotOptions::View::Outside)
        return;
    const auto& at = player.State().position_mm;
    const glm::vec3 feet(static_cast<float>(at[0]) * 0.001f,
                         static_cast<float>(at[1]) * 0.001f,
                         static_cast<float>(at[2]) * 0.001f);
    const float yaw = glm::radians(camera.Yaw);
    // The middle of the body, which is lower when it is bent or lying.
    const auto posture = std::min<std::size_t>(player.State().posture, 2);
    const float pivot = 0.5f * static_cast<float>(race.stance_heights_mm[posture]) * 0.001f;
    const auto pose = OutsidePose(options_, feet, {std::cos(yaw), 0.0f, std::sin(yaw)}, pivot);
    const glm::vec3 look = glm::normalize(pose.target - pose.position);
    camera.Position = pose.position;
    camera.Yaw = glm::degrees(std::atan2(look.z, look.x));
    camera.Pitch = glm::degrees(std::asin(std::clamp(look.y, -1.0f, 1.0f)));
    camera.updateCameraVectors();
}

} // namespace Luminumbra::Client::App
