// A lit hearth in front of a capture camera, for photographs without a player.
#include "../support/GameSessionTestWorld.h"
#include "../support/OptionalValue.h"
#include "luminumbra_client/app/HearthCapture.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/Hearths.h"

#include <gtest/gtest.h>

#include <cmath>
#include <glm/trigonometric.hpp>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Client::App;
using Luminumbra::Components::FuelBedState;
using Luminumbra::TestSupport::Value;
using Luminumbra::world::GameSession;
using Luminumbra::world::Hearths;
using Weather = HearthCaptureOptions::Weather;

constexpr glm::vec3 kEye{10.0f, 40.0f, -4.0f};
constexpr glm::vec3 kDownEast{0.6f, -0.8f, 0.0f};
constexpr float kGround = 33.5f;

std::optional<HearthCaptureOptions>
Parse(std::vector<std::string> arguments, std::string& error, int frames = 4) {
    arguments.insert(arguments.begin(), "client");
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return ParseHearthCapture(static_cast<int>(argv.size()), argv.data(), frames, error);
}

class HearthCaptureTest : public ::testing::Test {
protected:
    void SetUp() override {
        jobs.startup(1);
    }
    void Open(const HearthCaptureOptions& options) {
        capture.Configure(options);
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
        std::string error;
        ASSERT_TRUE(session.RegisterPlayModules(error)) << error;
        ASSERT_TRUE(capture.PinWeather(session));
        ASSERT_TRUE(session.CreateTransientWorld("Capture", "4242", "default"))
            << session.GetWorldOpenError();
    }
    void Update(std::optional<float> ground = kGround) {
        capture.Update(session, kEye, kDownEast, [ground](int, int) { return ground; });
    }
    void Seconds(int seconds) {
        for (int tick = 0; tick < seconds * 30; ++tick)
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    }
    FuelBedState State() const {
        const auto fires = session.PlacedHearths();
        return fires.size() == 1 ? Hearths::Rules().StateOf(fires[0].bed) : FuelBedState::Count;
    }

    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    GameSession session;
    HearthCapture capture;
};

TEST(HearthCaptureOptionsTest, ReadsEveryFlagAndRefusesTheRest) {
    std::string error;
    const auto off = Value(Parse({"--timelapse-fire"}, error));
    EXPECT_EQ(error, "");
    EXPECT_FALSE(off.enabled);

    const auto plain = Value(Parse({"--timelapse-hearth"}, error));
    EXPECT_EQ(error, "");
    EXPECT_TRUE(plain.enabled);
    EXPECT_FALSE(plain.sheltered);
    EXPECT_FLOAT_EQ(plain.distance, 3.0f);
    EXPECT_EQ(plain.weather, Weather::Clear);

    const auto all = Value(Parse({"--timelapse-hearth",
                                  "--timelapse-hearth-shelter",
                                  "--timelapse-hearth-distance=12",
                                  "--timelapse-hearth-rain",
                                  "heavy"},
                                 error));
    EXPECT_EQ(error, "");
    EXPECT_TRUE(all.sheltered);
    EXPECT_FLOAT_EQ(all.distance, 12.0f);
    EXPECT_EQ(all.weather, Weather::HeavyRain);

    EXPECT_FALSE(Parse({"--timelapse-hearth"}, error, 0)) << "no timelapse";
    for (const auto& refused : std::vector<std::vector<std::string>>{
             {"--timelapse-hearth-shelter"},
             {"--timelapse-hearth-rain", "light"},
             {"--timelapse-hearth", "--timelapse-hearth-rain", "snow"},
             {"--timelapse-hearth", "--timelapse-hearth-distance", "0.5"},
             {"--timelapse-hearth", "--timelapse-hearth-distance", "31"},
             {"--timelapse-hearth", "--timelapse-hearth-distance", "near"}}) {
        error.clear();
        EXPECT_FALSE(Parse(refused, error)) << refused.back();
        EXPECT_FALSE(error.empty()) << refused.back();
    }
}

TEST(HearthCaptureOptionsTest, TheDefaultViewLooksAtTheFire) {
    HearthCapture capture;
    capture.Configure({.enabled = true, .distance = 3.0f});
    const glm::vec3 spawn{5.0f, 20.0f, 7.0f};
    const auto pose = capture.DefaultPose(spawn);
    EXPECT_FLOAT_EQ(pose.yaw, -90.0f);
    // The view ray meets the fire, a little above the ground, three metres ahead.
    const float height = pose.position.y + 3.0f * std::tan(glm::radians(pose.pitch));
    EXPECT_GT(height, spawn.y);
    EXPECT_LT(height, spawn.y + 0.6f);
}

TEST(HearthCaptureOptionsTest, TheCameraStandsAtTheEyeHeightOfTheRaceItWasGiven) {
    const glm::vec3 spawn{5.0f, 20.0f, 7.0f};
    HearthCapture tall;
    tall.Configure({.enabled = true, .distance = 3.0f});
    HearthCapture low;
    low.Configure({.enabled = true, .distance = 3.0f, .eye_height = 1.5f});
    EXPECT_FLOAT_EQ(tall.DefaultPose(spawn).position.y, spawn.y + 1.6f);
    EXPECT_FLOAT_EQ(low.DefaultPose(spawn).position.y, spawn.y + 1.5f);
}

TEST_F(HearthCaptureTest, TheFlagPlacesExactlyOneLitHearthAheadOfTheCamera) {
    ASSERT_NO_FATAL_FAILURE(Open({.enabled = true}));
    Update(std::nullopt);
    EXPECT_FALSE(capture.placed()) << "its ground is not loaded";
    EXPECT_TRUE(session.PlacedHearths().empty());
    for (int frame = 0; frame < 3; ++frame) {
        Update();
        ASSERT_NO_FATAL_FAILURE(Seconds(1));
    }
    EXPECT_TRUE(capture.placed());
    ASSERT_EQ(session.PlacedHearths().size(), 1u);
    EXPECT_EQ(State(), FuelBedState::Burning);
    const auto& hearth = session.PlacedHearths()[0];
    EXPECT_NEAR(hearth.Position().x, kEye.x + 3.0f, 0.01f) << "level, whatever the pitch";
    EXPECT_NEAR(hearth.Position().y, kGround, 0.01f);
    EXPECT_NEAR(hearth.Position().z, kEye.z, 0.01f);
    std::size_t laid = 0;
    for (const auto& slot : hearth.bed.slots)
        laid += slot.log.fuel > 0 ? 1u : 0u;
    EXPECT_EQ(laid + hearth.PileLogs(), kHearthCaptureLogs);
    EXPECT_EQ(laid, hearth.bed.slots.size());
}

TEST_F(HearthCaptureTest, NothingChangesWithoutTheFlag) {
    ASSERT_NO_FATAL_FAILURE(Open({}));
    GameSession plain;
    plain.SetRootPath(root.root_string());
    plain.SetJobSystem(&jobs);
    plain.SetActiveRegionsEnabled(true);
    std::string error;
    ASSERT_TRUE(plain.RegisterPlayModules(error)) << error;
    ASSERT_TRUE(plain.CreateTransientWorld("Capture", "4242", "default"));
    for (int tick = 0; tick < 5; ++tick) {
        Update();
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_EQ(plain.TickSimulation(plain.GetSimulationClock().fixed_dt()), 1u);
    }
    EXPECT_FALSE(capture.placed());
    EXPECT_TRUE(session.PlacedHearths().empty());
    EXPECT_EQ(session.GetWeatherSchedule(), nullptr);
    EXPECT_EQ(session.ComputeRegionalWeatherSubHash(), plain.ComputeRegionalWeatherSubHash());
    EXPECT_EQ(session.GetSimulationScheduleTraceHash(), plain.GetSimulationScheduleTraceHash());
}

TEST_F(HearthCaptureTest, HeavyRainPutsTheFireOut) {
    ASSERT_NO_FATAL_FAILURE(Open({.enabled = true, .weather = Weather::HeavyRain}));
    Update();
    ASSERT_NO_FATAL_FAILURE(Seconds(50));
    EXPECT_EQ(State(), FuelBedState::Burning);
    ASSERT_NO_FATAL_FAILURE(Seconds(45));
    EXPECT_EQ(State(), FuelBedState::Wet);
}

TEST_F(HearthCaptureTest, LightRainLeavesTheFireAlight) {
    ASSERT_NO_FATAL_FAILURE(Open({.enabled = true, .weather = Weather::LightRain}));
    Update();
    ASSERT_NO_FATAL_FAILURE(Seconds(95));
    EXPECT_EQ(State(), FuelBedState::Burning);
    EXPECT_GT(session.PlacedHearths()[0].weather.rain_milli, 0u) << "it does rain on it";
}

TEST_F(HearthCaptureTest, AShelteredFireOutlastsHeavyRain) {
    ASSERT_NO_FATAL_FAILURE(
        Open({.enabled = true, .sheltered = true, .weather = Weather::HeavyRain}));
    Update();
    ASSERT_NO_FATAL_FAILURE(Seconds(95));
    EXPECT_EQ(State(), FuelBedState::Burning);
}

} // namespace
