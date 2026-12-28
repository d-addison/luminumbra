#include "audio/ThunderPropagation.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"

#include <glm/geometric.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace Audio = Luminumbra::Client::Audio;
namespace Systems = Luminumbra::Systems;

std::filesystem::path MaterialPath() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/audio/acoustic_materials.json";
}

const glm::vec3 kListener(0.0f);
const glm::vec3 kStrike(343.0f, 0.0f, 0.0f);

TEST(ThunderPropagation, FlashToBangTracksTravelTimeOnTheDeviceClock) {
    constexpr std::uint32_t rate = 48000;
    constexpr double block = 480.0 / rate;
    for (const float speed : std::array{320.0f, 343.0f, 360.0f}) {
        for (const float distance : std::array{0.0f, 3.8f, 343.0f, 1234.5f, 2999.0f}) {
            const auto cue = Audio::ComputeThunderCue({distance, 0, 0}, kListener, {}, {}, speed);
            const double expected = static_cast<double>(distance) / speed;
            EXPECT_NEAR(cue.delay_seconds, expected, block);
            const double elapsed = expected * 0.25;
            const auto frames = Audio::ThunderDelayFrames(cue.delay_seconds, elapsed, rate);
            EXPECT_NEAR(elapsed + static_cast<double>(frames) / rate, expected, block);
            EXPECT_EQ(Audio::ThunderDelayFrames(cue.delay_seconds, expected + block, rate), 0u);
            EXPECT_EQ(cue.rays_used, 0u);
        }
    }
    const auto diagonal = Audio::ComputeThunderCue({302, 405, 12}, {2, 5, 12}, {}, {});
    EXPECT_NEAR(diagonal.delay_seconds, 500.0 / 343.0, block);
    const auto fallback = Audio::ComputeThunderCue(kStrike, kListener, {}, {}, 0.0f);
    EXPECT_FLOAT_EQ(fallback.delay_seconds, 1.0f);
}

TEST(ThunderPropagation, AirLossAndWetPreDelayChangeSmoothlyWithRange) {
    auto previous = Audio::ComputeThunderCue(kListener, kListener, {}, {});
    EXPECT_FLOAT_EQ(previous.volume_multiplier, 1.0f);
    EXPECT_FLOAT_EQ(previous.pre_delay_seconds, 0.0f);
    for (int metres = 1; metres <= 3000; ++metres) {
        const auto cue =
            Audio::ComputeThunderCue({static_cast<float>(metres), 0, 0}, kListener, {}, {});
        EXPECT_LT(cue.volume_multiplier, previous.volume_multiplier);
        EXPECT_GT(cue.volume_multiplier, 0.0f);
        EXPECT_LT(cue.low_pass_hz, previous.low_pass_hz);
        EXPECT_LT(previous.low_pass_hz - cue.low_pass_hz, 50.0f);
        EXPECT_GT(cue.pre_delay_seconds, previous.pre_delay_seconds);
        EXPECT_LT(cue.pre_delay_seconds - previous.pre_delay_seconds, 0.0002f);
        EXPECT_LT(cue.pre_delay_seconds, 0.08f);
        previous = cue;
    }
    EXPECT_LT(previous.low_pass_hz, 4000.0f);
}

// A planar screen crossing the direct beam. Vary the edge across the listener's aperture.
Audio::ThunderCue Screen(const Audio::AcousticMaterialTable& materials,
                         const std::string& id,
                         bool dynamic_body,
                         float edge = 1.0f) {
    return Audio::ComputeThunderCue(
        kStrike,
        kListener,
        materials,
        [&](const glm::vec3& from, const glm::vec3& to) -> std::optional<Audio::ThunderHit> {
            if (to.x < 100.0f || from.z > edge) {
                return std::nullopt;
            }
            return Audio::ThunderHit{(from + to) * 0.5f, {-1, 0, 0}, id, dynamic_body};
        });
}

TEST(ThunderPropagation, IncreasingCoverageStrictlyReducesLevelWithoutMovingTheBang) {
    const auto materials = Audio::AcousticMaterialTable::LoadFile(MaterialPath());
    auto previous = Screen(materials, "wood", false, -1.0f);
    EXPECT_FLOAT_EQ(previous.occlusion, 0.0f);
    for (const float edge : std::array{-0.2f, 0.2f, 1.0f}) {
        const auto cue = Screen(materials, "wood", false, edge);
        EXPECT_GT(cue.occlusion, previous.occlusion);
        EXPECT_LT(cue.volume_multiplier, previous.volume_multiplier);
        EXPECT_GT(cue.volume_multiplier, 0.0f);
        EXPECT_LT(cue.low_pass_hz, previous.low_pass_hz);
        EXPECT_FLOAT_EQ(cue.delay_seconds, 1.0f);
        EXPECT_EQ(cue.reflection_count, 0u);
        previous = cue;
    }
}

TEST(ThunderPropagation, DynamicClassificationUsesAuthoredIdsAndIndependentBandCoefficients) {
    std::ifstream input(MaterialPath());
    ASSERT_TRUE(input.good());
    auto document = nlohmann::json::parse(input);
    const auto materials = Audio::AcousticMaterialTable::Parse(document.dump());
    const auto dynamic = Screen(materials, "", true);
    EXPECT_EQ(dynamic, Screen(materials, "unknown", true));
    EXPECT_EQ(dynamic, Screen(materials, "dynamic_body", false));
    EXPECT_EQ(Screen(materials, "wood_crate", true), Screen(materials, "wood_crate", false));
    const auto stone = Screen(materials, "stone", false);
    EXPECT_GT(dynamic.volume_multiplier, stone.volume_multiplier);
    EXPECT_GT(dynamic.low_pass_hz, stone.low_pass_hz);

    auto& body = document.at("materials").at("dynamic_body");
    body.at("absorption").at("high") = 0.95;
    const auto damped = Screen(Audio::AcousticMaterialTable::Parse(document.dump()), "", true);
    EXPECT_LT(damped.volume_multiplier, dynamic.volume_multiplier);
    EXPECT_LT(damped.low_pass_hz, dynamic.low_pass_hz);
    body.at("transmission").at("low") = 0.02;
    const auto sealed = Screen(Audio::AcousticMaterialTable::Parse(document.dump()), "", true);
    EXPECT_LT(sealed.volume_multiplier, damped.volume_multiplier);
    EXPECT_FLOAT_EQ(sealed.low_pass_hz, damped.low_pass_hz);
}

TEST(ThunderPropagation, PhysicsSphereUsesDynamicFallbackEvenInTheStoneHeightBand) {
    Systems::PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());
    const auto sphere = physics.create_dynamic_sphere({5, 0, 0}, {0, 0, 0}, 1.0f);
    ASSERT_FALSE(sphere.IsInvalid());
    const auto materials = Audio::AcousticMaterialTable::LoadFile(MaterialPath());
    const auto cue = Audio::ComputeThunderCue(
        kStrike, kListener, materials, Audio::MakeThunderRaycast(&physics));
    const auto expected = Screen(materials, "", true);
    EXPECT_FLOAT_EQ(cue.volume_multiplier, expected.volume_multiplier);
    EXPECT_FLOAT_EQ(cue.low_pass_hz, expected.low_pass_hz);
    physics.destroy_body(sphere);
    physics.shutdown();
}

// A tunnel open toward the strike. Every transverse probe hits a diffuse wall five metres
// away. Baffles can obstruct the return legs while leaving the central beam open.
struct ThunderTunnel {
    std::string wall = "stone";
    bool baffled = false;
    std::size_t calls = 0;

    std::optional<Audio::ThunderHit> Cast(const glm::vec3& from, const glm::vec3& to) {
        ++calls;
        if (glm::length(from) > 1.0f) {
            if (baffled) {
                return Audio::ThunderHit{(from + to) * 0.5f, {-1, 0, 0}, wall};
            }
            return std::nullopt;
        }
        if (to.x > 0.0f) {
            return std::nullopt;
        }
        const auto direction = glm::normalize(to - from);
        return Audio::ThunderHit{from + direction * 5.0f, -direction, wall};
    }
};

TEST(ThunderPropagation, DiffuseReflectionsSpendRealRaysAndRespectBothHardLimits) {
    const auto materials = Audio::AcousticMaterialTable::LoadFile(MaterialPath());
    ThunderTunnel tunnel;
    const auto cast = [&](const glm::vec3& from, const glm::vec3& to) {
        return tunnel.Cast(from, to);
    };
    const auto cue = Audio::ComputeThunderCue(kStrike, kListener, materials, cast);
    ASSERT_GT(cue.reflection_count, 0u);
    ASSERT_EQ(cue.reflection_count, Audio::kMaxThunderReflections);
    EXPECT_EQ(cue.rays_used, tunnel.calls);
    EXPECT_LE(tunnel.calls, Audio::kThunderRayBudget);
    for (const auto& echo : cue.reflections) {
        EXPECT_NEAR(echo.distance, 5.0f + std::hypot(343.0f, 5.0f), 0.001f);
        EXPECT_FLOAT_EQ(echo.delay_seconds, echo.distance / 343.0f + cue.pre_delay_seconds);
        EXPECT_GT(echo.delay_seconds, cue.delay_seconds);
        EXPECT_GT(echo.volume_multiplier, 0.0f);
        EXPECT_LT(echo.volume_multiplier, cue.volume_multiplier);
        EXPECT_LT(echo.low_pass_hz, cue.low_pass_hz);
    }
    tunnel = {.wall = "snow"};
    const auto soft = Audio::ComputeThunderCue(kStrike, kListener, materials, cast);
    ASSERT_EQ(soft.reflection_count, cue.reflection_count);
    EXPECT_LT(soft.reflections.front().volume_multiplier,
              cue.reflections.front().volume_multiplier);
    EXPECT_LT(soft.reflections.front().low_pass_hz, cue.reflections.front().low_pass_hz);

    tunnel = {.baffled = true};
    const auto blocked = Audio::ComputeThunderCue(kStrike, kListener, materials, cast);
    EXPECT_EQ(blocked.rays_used, tunnel.calls);
    EXPECT_EQ(tunnel.calls, Audio::kThunderRayBudget);
    EXPECT_EQ(blocked.reflection_count, 0u);
}

// Fault: a backend plays only the direct clap, or scales a reflection by the strike's strength
// twice, or keeps an arrival the cue has already silenced.
TEST(ThunderPropagation, ArrivalsListTheClapThenItsReflectionsAtTheirOwnLevels) {
    const auto materials = Audio::AcousticMaterialTable::LoadFile(MaterialPath());
    ThunderTunnel tunnel;
    const auto cast = [&](const glm::vec3& from, const glm::vec3& to) {
        return tunnel.Cast(from, to);
    };
    const auto strike = [](float magnitude) {
        Systems::StrikeEvent event;
        event.world_x = kStrike.x;
        event.magnitude = magnitude;
        return event;
    };
    const auto cue = Audio::ComputeStrikeThunder(strike(0.4f), 0.0f, kListener, materials, cast);
    ASSERT_EQ(cue.reflection_count, Audio::kMaxThunderReflections);
    const auto arrivals = Audio::ArrivalsOf(cue);
    ASSERT_EQ(arrivals.count, 1 + Audio::kMaxThunderReflections);
    EXPECT_FALSE(arrivals.items[0].reflection);
    EXPECT_FLOAT_EQ(arrivals.items[0].delay_seconds, cue.delay_seconds);
    EXPECT_FLOAT_EQ(arrivals.items[0].volume_multiplier, cue.volume_multiplier);
    EXPECT_FLOAT_EQ(arrivals.items[0].low_pass_hz, cue.low_pass_hz);
    for (std::size_t i = 0; i < cue.reflection_count; ++i) {
        const auto& echo = arrivals.items[1 + i];
        EXPECT_TRUE(echo.reflection);
        EXPECT_FLOAT_EQ(echo.delay_seconds, cue.reflections[i].delay_seconds);
        EXPECT_FLOAT_EQ(echo.volume_multiplier, cue.reflections[i].volume_multiplier);
        EXPECT_FLOAT_EQ(echo.low_pass_hz, cue.reflections[i].low_pass_hz);
        EXPECT_GT(echo.level, 0.0f);
        EXPECT_LT(echo.level, arrivals.items[0].level);
    }
    // The level leaves the strike's strength out: a backend that applies it itself must not
    // apply it twice.
    const auto loud = Audio::ArrivalsOf(
        Audio::ComputeStrikeThunder(strike(1.0f), 0.0f, kListener, materials, cast));
    ASSERT_EQ(loud.count, arrivals.count);
    for (std::size_t i = 0; i < arrivals.count; ++i)
        EXPECT_NEAR(loud.items[i].level, arrivals.items[i].level, 1e-5f);
    EXPECT_GT(loud.items[0].volume_multiplier, arrivals.items[0].volume_multiplier);

    // Nothing reaches the listener: nothing is listed.
    EXPECT_EQ(Audio::ArrivalsOf(
                  Audio::ComputeStrikeThunder(strike(0.0f), 0.0f, kListener, materials, cast))
                  .count,
              0u);
    // No reflection found: only the direct clap is listed.
    tunnel = {.baffled = true};
    const auto blocked = Audio::ArrivalsOf(
        Audio::ComputeStrikeThunder(strike(1.0f), 0.0f, kListener, materials, cast));
    for (const auto& arrival : blocked)
        EXPECT_FALSE(arrival.reflection);
}

struct ThunderReplay {
    std::vector<std::pair<std::uint64_t, Audio::ThunderCue>> arrivals;
    std::string weather_hash;
};

ThunderReplay ReplayWeather(bool audio_enabled) {
    constexpr int seed = 424242;
    const glm::vec3 anchor(8, 100, 8);
    Systems::WindFieldSystem wind(seed);
    Systems::WeatherSystem weather(seed);
    const auto materials = Audio::AcousticMaterialTable::LoadFile(MaterialPath());
    ThunderReplay result;
    for (std::uint64_t tick = 1; tick <= 300; ++tick) {
        wind.Update(tick, anchor);
        weather.Update(tick, anchor, &wind);
        if (audio_enabled) {
            for (const auto& strike : weather.StrikesThisTick()) {
                const auto before = weather.ComputeWeatherSubHash();
                const auto cue = Audio::ComputeStrikeThunder(
                    strike,
                    100.0f,
                    anchor,
                    materials,
                    [](const glm::vec3& from,
                       const glm::vec3& to) -> std::optional<Audio::ThunderHit> {
                        if (to.y >= 99.0f) {
                            return std::nullopt;
                        }
                        return Audio::ThunderHit{from + glm::vec3(0, -5, 0), {0, 1, 0}, "stone"};
                    });
                EXPECT_EQ(before, weather.ComputeWeatherSubHash());
                EXPECT_GT(cue.reflection_count, 0u);
                EXPECT_FLOAT_EQ(cue.volume_multiplier,
                                strike.magnitude / (1.0f + cue.distance / 600.0f));
                result.arrivals.emplace_back(strike.strike_tick, cue);
            }
        }
    }
    result.weather_hash = weather.ComputeWeatherSubHash();
    return result;
}

TEST(ThunderPropagation, SeededStrikeListsRepeatAndAudioCannotChangeWeatherIdentity) {
    const auto first = ReplayWeather(true);
    const auto second = ReplayWeather(true);
    const auto silent = ReplayWeather(false);
    ASSERT_FALSE(first.arrivals.empty());
    EXPECT_EQ(first.arrivals, second.arrivals);
    EXPECT_TRUE(silent.arrivals.empty());
    EXPECT_EQ(first.weather_hash, second.weather_hash);
    EXPECT_EQ(first.weather_hash, silent.weather_hash);
}

} // namespace
