#include "HearthCapture.h"

#include "luminumbra_client/core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include <cmath>
#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>
#include <stdexcept>
#include <string_view>

namespace Luminumbra::Client::App {
using namespace ScenarioHarness;
namespace {

// Named like this so that the version scan learns that it takes a value.
constexpr std::string_view flag = "--timelapse-hearth-distance";
constexpr float kMinDistance = 1.0f;
constexpr float kMaxDistance = 30.0f;
constexpr float kEyeHeight = 1.6f;
constexpr float kFlameHeight = 0.3f;

} // namespace

std::optional<HearthCaptureOptions>
ParseHearthCapture(int argc, char* argv[], int timelapse_frames, std::string& error) {
    using Weather = HearthCaptureOptions::Weather;
    HearthCaptureOptions options;
    options.enabled = HasCommandLineFlag(argc, argv, "--timelapse-hearth");
    options.sheltered = HasCommandLineFlag(argc, argv, "--timelapse-hearth-shelter");
    const bool has_distance = HasCommandLineOption(argc, argv, std::string(flag));
    const bool has_rain = HasCommandLineOption(argc, argv, "--timelapse-hearth-rain");
    if (!options.enabled) {
        if (!options.sheltered && !has_distance && !has_rain)
            return options;
        error = "--timelapse-hearth options require --timelapse-hearth";
        return std::nullopt;
    }
    if (timelapse_frames <= 0) {
        error = "--timelapse-hearth requires --timelapse-frames";
        return std::nullopt;
    }
    if (has_distance) {
        try {
            options.distance =
                ParseCommandLineFloatOption(argc, argv, std::string(flag)).value_or(0);
        } catch (const std::invalid_argument& invalid) {
            error = invalid.what();
            return std::nullopt;
        }
        if (options.distance < kMinDistance || options.distance > kMaxDistance) {
            error = "--timelapse-hearth-distance accepts 1 to 30 metres";
            return std::nullopt;
        }
    }
    if (has_rain) {
        const auto rain = GetCommandLineOption(argc, argv, "--timelapse-hearth-rain", "");
        if (rain != "light" && rain != "heavy") {
            error = "--timelapse-hearth-rain accepts light or heavy";
            return std::nullopt;
        }
        options.weather = rain == "light" ? Weather::LightRain : Weather::HeavyRain;
    }
    return options;
}

bool HearthCapture::PinWeather(world::GameSession& session) const {
    using Weather = HearthCaptureOptions::Weather;
    if (!options_.enabled)
        return true;
    Systems::WeatherSchedule::Phase phase;
    if (options_.weather != Weather::Clear) {
        phase.category = Systems::WeatherCategory::Rain;
        phase.precipitation = options_.weather == Weather::LightRain ? 19660 : 65535; // 0.3, 1
    }
    Systems::WeatherSchedule schedule;
    schedule.phases.push_back(phase);
    return session.SetWeatherSchedule(schedule);
}

HearthCapture::Pose HearthCapture::DefaultPose(const glm::vec3& spawn) const {
    const float drop = kEyeHeight - kFlameHeight;
    return {.position = spawn + glm::vec3(0.0f, kEyeHeight, 0.0f),
            .yaw = -90.0f,
            .pitch = -glm::degrees(std::atan2(drop, options_.distance))};
}

void HearthCapture::Update(world::GameSession& session,
                           const glm::vec3& eye,
                           const glm::vec3& front) {
    const auto* world = session.GetWorldSystem();
    if (world)
        Update(session, eye, front, [world](int x, int z) {
            return world->LoadedSurfaceHeightAt(x, z);
        });
}

void HearthCapture::Update(world::GameSession& session,
                           const glm::vec3& eye,
                           const glm::vec3& front,
                           const Ground& ground) {
    if (!options_.enabled || placed_ || refused_)
        return;
    glm::vec3 ahead(front.x, 0.0f, front.z);
    ahead = glm::length(ahead) > 0.01f ? glm::normalize(ahead) : glm::vec3(0.0f, 0.0f, -1.0f);
    glm::vec3 at = eye + options_.distance * ahead;
    const auto height =
        ground(static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.z)));
    if (!height)
        return;
    at.y = *height;
    std::string error;
    placed_ =
        session.PlaceLitHearth(at, options_.sheltered ? 0u : 1000u, kHearthCaptureLogs, error);
    refused_ = !placed_;
    if (placed_)
        LUMINUMBRA_CORE_INFO("Capture hearth lit at {:.2f} {:.2f} {:.2f}", at.x, at.y, at.z);
    else
        LUMINUMBRA_CORE_ERROR("Capture hearth refused: {}", error);
}

} // namespace Luminumbra::Client::App
