#include "app/StrikePresentation.h"
#include "core/RuntimeScenarioHarness.h"
#include "core/scenarios/StormCapture.h"
#include "rendering/StormLighting.h"
#include "rendering/WeatherRenderBridge.h"
#include "support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <glm/ext/matrix_clip_space.hpp>
#include <span>
#include <vector>

namespace {

using namespace Luminumbra;
namespace App = Client::App;
namespace Harness = Client::ScenarioHarness;
namespace Render = Rendering;
using Systems::StrikeEvent;

bool SameRecord(const StrikeEvent& audio, const StrikeEvent& lighting) {
    const auto bits = [](float value) {
        return std::bit_cast<std::uint32_t>(value);
    };
    return audio.strike_tick == lighting.strike_tick && audio.storm_salt == lighting.storm_salt &&
           bits(audio.world_x) == bits(lighting.world_x) &&
           bits(audio.world_z) == bits(lighting.world_z) &&
           bits(audio.magnitude) == bits(lighting.magnitude);
}

Render::LightningRenderState ComposeFrame(const App::StrikeFrame& frame) {
    if (frame.strikes.size() != frame.pulses.size()) {
        ADD_FAILURE() << "Each consumed strike must have one pulse";
        return {};
    }
    std::vector<Render::ProjectedLiveStrike> projected;
    for (std::size_t i = 0; i < frame.strikes.size(); ++i) {
        const auto bolt = Render::BuildLightningBolt(frame.strikes[i]);
        projected.push_back(Render::ProjectLightningBolt(bolt, glm::mat4(1.0f), frame.pulses[i]));
    }
    // Even if every vertex is clipped, the world light must reach nearby surfaces.
    const auto composed = Render::ComposeLiveStrikes(projected, 0);
    Render::LightningRenderState state;
    state.active = composed.pulse > 0.0f;
    state.pulse_intensity = composed.pulse;
    state.flashes = composed.flashes;
    return state;
}

TEST(StormLighting, ScriptedWeatherDeliversOneIdenticalRecordThroughTheGraceWindow) {
    using Category = Systems::WeatherCategory;
    Systems::WeatherSystem weather(1337);
    const Systems::WeatherSchedule script{.phases = {{0, Category::Clear, 0, 0},
                                                     {2, Category::Rain, 65535, 65535},
                                                     {8, Category::Rain, 65535, 65535},
                                                     {12, Category::Clear, 0, 0}},
                                          .strike_tick = 7};
    ASSERT_TRUE(weather.SetSchedule(script));
    const glm::vec3 listener(0.0f, 5.0f, -80.0f);
    Render::LiveStrikeTracker tracker;
    std::vector<App::PendingThunder> thunder;
    Render::LightningRenderState lightning;
    StrikeEvent scheduled;
    for (std::uint64_t tick = 1; tick <= 12; ++tick) {
        weather.Update(tick, listener, nullptr);
        const auto sample = weather.SampleAt(listener);
        tracker.AdvanceTo(tick);
        const auto frame = App::ConsumeStrikeSchedule(
            weather.StrikeSchedule(),
            tracker,
            {sample.category, sample.precip_intensity, sample.storm_intensity},
            listener,
            [](float, float) { return 2.0f; },
            static_cast<double>(tick),
            thunder);
        if (tick != 7) {
            EXPECT_TRUE(frame.strikes.empty());
            continue;
        }
        ASSERT_EQ(weather.StrikeSchedule().size(), 1u);
        scheduled = weather.StrikeSchedule().front();
        ASSERT_EQ(frame.strikes.size(), 1u);
        ASSERT_EQ(frame.pulses.size(), 1u);
        lightning = ComposeFrame(frame);
        const auto clouds = Render::WeatherBridge::BuildCloudRenderState(sample, tick);
        const auto wet =
            Render::WeatherBridge::BuildWeatherRenderState(sample, &weather.SurfaceState());
        EXPECT_TRUE(clouds.enabled && clouds.shadow_enabled);
        EXPECT_GT(clouds.shadow_strength, 0.0f);
        EXPECT_GT(wet.wetness, 0.0f);
        EXPECT_EQ(wet.surface.tick, tick);
        EXPECT_EQ(wet.surface.global.film, wet.wetness);
    }

    ASSERT_TRUE(weather.StrikeSchedule().empty());
    ASSERT_EQ(thunder.size(), 1u);
    ASSERT_EQ(lightning.flashes.count, 1u);
    const auto& flash = lightning.flashes.entries.front();
    ASSERT_TRUE(flash.source);
    if (!flash.source)
        return;
    const auto& cue = thunder.front();
    EXPECT_TRUE(SameRecord(scheduled, cue.event));
    EXPECT_TRUE(SameRecord(cue.event, flash.source->event));
    const auto light = Render::StrikeLight(flash, lightning.pulse_color);
    ASSERT_TRUE(light);
    if (!light)
        return;
    EXPECT_EQ(light->position.x, cue.event.world_x);
    EXPECT_EQ(light->position.z, cue.event.world_z);
    EXPECT_GT(light->position.y, flash.source->ground_y);
    EXPECT_FLOAT_EQ(light->intensity, 3.0f * cue.event.magnitude);
    const glm::vec3 ground(scheduled.world_x, 2.0f, scheduled.world_z);
    EXPECT_FLOAT_EQ(cue.distance_m, glm::length(ground - listener));
    EXPECT_FLOAT_EQ(cue.gain(), Client::ThunderCueGain(scheduled.magnitude, cue.distance_m));
    EXPECT_FALSE(cue.due(7.0));
    EXPECT_TRUE(cue.due(7.2));
}

TEST(StormLighting, ConsumerComparisonRejectsEachDivergentField) {
    const StrikeEvent strike{8, 0.0f, -12.0f, 0.75f, 29};
    const std::array schedule{strike};
    Render::LiveStrikeTracker tracker;
    tracker.AdvanceTo(8);
    std::vector<App::PendingThunder> thunder;
    const auto frame = App::ConsumeStrikeSchedule(
        schedule,
        tracker,
        {.storm_intensity = 1.0f},
        glm::vec3(0.0f),
        [](float, float) { return 0.0f; },
        1.0,
        thunder);
    const auto state = ComposeFrame(frame);
    ASSERT_EQ(thunder.size(), 1u);
    ASSERT_EQ(state.flashes.count, 1u);
    const auto& source = state.flashes.entries.front().source;
    ASSERT_TRUE(source);
    if (!source)
        return;
    const auto& audio = thunder.front().event;
    ASSERT_TRUE(SameRecord(audio, source->event));
    auto changed = source->event;
    ++changed.strike_tick;
    EXPECT_FALSE(SameRecord(audio, changed));
    changed = source->event;
    ++changed.storm_salt;
    EXPECT_FALSE(SameRecord(audio, changed));
    changed = source->event;
    changed.world_x = -0.0f;
    EXPECT_FALSE(SameRecord(audio, changed));
    changed = source->event;
    changed.world_z += 1.0f;
    EXPECT_FALSE(SameRecord(audio, changed));
    changed = source->event;
    changed.magnitude *= 0.5f;
    EXPECT_FALSE(SameRecord(audio, changed));
}

TEST(StormLighting, BudgetPressureKeepsStrongestFlashesAndNearestSceneLights) {
    std::vector<StrikeEvent> schedule;
    for (std::uint32_t i = 1; i <= 10; ++i)
        schedule.push_back({9, 0.0f, -40.0f, static_cast<float>(i) / 10.0f, i});
    schedule.push_back({9, 4000.0f, -40.0f, 1.0f, 11});
    Render::LiveStrikeTracker tracker;
    tracker.AdvanceTo(9);
    std::vector<App::PendingThunder> thunder;
    const auto frame = App::ConsumeStrikeSchedule(
        schedule,
        tracker,
        {.storm_intensity = 1.0f},
        glm::vec3(0.0f),
        [](float, float) { return 0.0f; },
        0.0,
        thunder);
    ASSERT_EQ(thunder.size(), 10u);
    ASSERT_EQ(frame.strikes.size(), thunder.size());
    for (std::size_t i = 0; i < thunder.size(); ++i)
        EXPECT_TRUE(SameRecord(thunder[i].event, frame.strikes[i].event));
    auto lightning = ComposeFrame(frame);
    ASSERT_EQ(lightning.flashes.count, Render::kMaxLiveStrikeFlashes);
    std::vector<Render::PointLightCandidate> scene;
    for (int i = 40; i > 0; --i) {
        const float x = static_cast<float>(i);
        scene.push_back({{{x, 0, 0}, 3.0f, glm::vec3(1.0f), 1.0f}, x * x});
    }
    std::vector<Render::PointLight> lights;
    EXPECT_EQ(Render::GatherFramePointLights(scene, lightning, lights, 100),
              Render::kMaxLiveStrikeFlashes);
    ASSERT_EQ(lights.size(), Render::kLegacyUniformLightLimit);
    for (std::size_t i = 0; i < lightning.flashes.count; ++i) {
        const auto& flash = lightning.flashes.entries[i];
        ASSERT_TRUE(flash.source);
        if (!flash.source)
            return;
        EXPECT_TRUE(SameRecord(thunder[thunder.size() - 1 - i].event, flash.source->event));
        EXPECT_FLOAT_EQ(lights[i].intensity, 3.0f * flash.source->event.magnitude);
    }
    for (std::size_t i = lightning.flashes.count; i < lights.size(); ++i)
        EXPECT_LE(lights[i].position.x, 24.0f);
    EXPECT_EQ(Render::GatherFramePointLights(scene, lightning, lights, 1), 1u);
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_FLOAT_EQ(lights.front().intensity, 3.0f);
    EXPECT_EQ(Render::GatherFramePointLights(scene, lightning, lights, 0), 0u);
    EXPECT_TRUE(lights.empty());
    lightning.active = false;
    EXPECT_EQ(Render::GatherFramePointLights(scene, lightning, lights), 0u);
    ASSERT_EQ(lights.size(), Render::kLegacyUniformLightLimit);
    for (const auto& light : lights)
        EXPECT_EQ(light.intensity, 1.0f);
    EXPECT_EQ(thunder.size(), 10u);
}

TEST(StormLighting, ClusteredPointSourceLightsTheImpactAndFallsOffOutsideItsRadius) {
    const auto bolt = Harness::BuildCaptureBolt({0, 0, -80}, 0.0f);
    const auto projected = Render::ProjectLightningBolt(bolt, glm::mat4(1.0f), 0.42f);
    const auto composed = Render::ComposeLiveStrikes(std::span(&projected, 1), 0);
    ASSERT_EQ(composed.flashes.count, 1u);
    const auto source = Render::StrikeLight(composed.flashes.entries.front(), glm::vec3(1));
    ASSERT_TRUE(source);
    if (!source)
        return;
    ASSERT_EQ(source->kind, Render::LocalLightKind::Point);
    Render::ClusterGridConfig config;
    config.max_scene_lights = 1;
    config.max_lights_per_cluster = 1;
    const glm::mat4 view(1.0f);
    const auto proj = glm::perspectiveRH_ZO(glm::radians(70.0f), 1.0f, 1000.0f, 0.1f);
    auto other = *source;
    ++other.id;
    const std::array lights{*source, other};
    const auto grid = Render::BuildClusteredLightGrid(config, view, proj, lights);
    ASSERT_EQ(grid.accepted_lights.size(), 1u);
    EXPECT_EQ(grid.rejected_count, 1u);
    Render::LocalLightSurface surface{.world_position = bolt.ground_point};
    const auto lit = Render::EvaluateClusteredLocalLighting(grid, view, proj, surface);
    EXPECT_GT(lit.r, 0.0f);
    surface.world_position.z -= source->radius;
    EXPECT_EQ(Render::EvaluateClusteredLocalLighting(grid, view, proj, surface), glm::vec3(0));
}

TEST(StormLighting, StrikeCaptureRequiresContrastThinBoltAndBudgetedWetStorm) {
    constexpr int width = Harness::kCapturePinnedWidth;
    constexpr int height = Harness::kCapturePinnedHeight;
    std::vector<unsigned char> rgb(static_cast<std::size_t>(width * height) * 3u, 60);
    const auto before = Harness::AnalyzeStrikePixels(rgb, width, height);
    std::fill(rgb.begin(), rgb.end(), 80);
    // A one-pixel diagonal channel over a brighter sky. Its horizontal drift
    // keeps the bounding box sparse while preserving a tall silhouette.
    for (int y = height / 4; y < 3 * height / 4; ++y) {
        const int x = width / 2 + y / 8;
        const auto offset = static_cast<std::size_t>(y * width + x) * 3u;
        std::fill_n(rgb.data() + offset, 3, static_cast<unsigned char>(255));
    }
    const auto strike = Harness::AnalyzeStrikePixels(rgb, width, height);
    auto atmosphere = Harness::BuildComparisonAtmosphere(true);
    Render::RenderPipeline::RenderPassFrameStats stats;
    stats.lighting_draws = 1;
    const auto bolt = Harness::BuildCaptureBolt({0, 0, -220}, 1.0f);
    const auto projected = Render::ProjectLightningBolt(bolt, glm::mat4(1.0f), 0.42f);
    Render::LightningRenderState lightning;
    lightning.active = true;
    lightning.pulse_intensity = projected.pulse;
    lightning.flashes = Render::ComposeLiveStrikes(std::span(&projected, 1), 0).flashes;
    std::vector<Render::PointLight> lights;
    stats.strike_lights = Render::GatherFramePointLights({}, lightning, lights);
    stats.point_lights = lights.size();
    const TestSupport::ScopedTempFile capture("storm-lighting", ".json");
    const auto directory = capture.Path().parent_path();
    const auto analyze = [&](const auto& neighbor, const auto& current) {
        Harness::WriteStrikeVisualAnalysis(directory,
                                           "neighbor.ppm",
                                           "strike.ppm",
                                           neighbor,
                                           current,
                                           1,
                                           0.0,
                                           atmosphere.weather,
                                           atmosphere.clouds,
                                           stats);
        std::ifstream file(directory / "lightning-strike-visual-analysis.json");
        return nlohmann::json::parse(file);
    };
    const auto accepted = analyze(before, strike);
    ASSERT_TRUE(accepted.at("passed").get<bool>()) << accepted.dump();
    EXPECT_EQ(accepted.at("storm_lighting").at("strike_lights"), 1);
    EXPECT_EQ(accepted.at("thresholds").at("min_pulse_delta"), 0.04);
    EXPECT_EQ(accepted.at("thresholds").at("min_bolt_pixels"), 267);
    EXPECT_DOUBLE_EQ(accepted.at("thresholds").at("min_bolt_aspect").get<double>(), 40.0 / 27.0);
    EXPECT_EQ(accepted.at("thresholds").at("max_bolt_fill_fraction"), 0.34);
    EXPECT_EQ(accepted.at("thresholds").at("max_neighbor_luma"), 0.62);
    EXPECT_FALSE(analyze(strike, strike).at("passed").get<bool>());
    auto failed = strike;
    failed.bright_thin_pixels = 266;
    EXPECT_FALSE(analyze(before, failed).at("passed").get<bool>());
    failed = strike;
    failed.bolt_fill_fraction = 0.35;
    EXPECT_FALSE(analyze(before, failed).at("passed").get<bool>());
    failed = strike;
    failed.bolt_aspect_ratio = 1.0;
    EXPECT_FALSE(analyze(before, failed).at("passed").get<bool>());
    auto bright = before;
    bright.frame_mean_luminance = 0.63;
    failed = strike;
    failed.frame_mean_luminance = 0.80;
    EXPECT_FALSE(analyze(bright, failed).at("passed").get<bool>());
    atmosphere.clouds.shadow_enabled = false;
    EXPECT_FALSE(analyze(before, strike).at("passed").get<bool>());
    atmosphere.clouds.shadow_enabled = true;
    atmosphere.weather.wetness = 0.0f;
    EXPECT_FALSE(analyze(before, strike).at("passed").get<bool>());
    atmosphere.weather.wetness = 1.0f;
    stats.strike_lights = 0;
    EXPECT_FALSE(analyze(before, strike).at("passed").get<bool>());
    stats.strike_lights = 1;
    stats.point_lights = Render::kLegacyUniformLightLimit + 1;
    EXPECT_FALSE(analyze(before, strike).at("passed").get<bool>());
}

} // namespace
