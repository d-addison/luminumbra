// Save and world-entry contracts:
//  (1) quit/shutdown saves use the standing eye anchor regardless of stance, so world
//      entry derives the saved feet from the spawn point minus the standing eye height;
//  (2) the render pipeline and world-entry gate share the LUMIN_TREE_IMPOSTORS policy:
//      empty or '0'-prefixed values disable impostors without refusing world entry.
#include <gtest/gtest.h>

#include "app/HudDocumentSignatures.h"
#include "app/ProfileFlight.h"
#include "core/BenchmarkPose.h"
#include "core/TimelapseVista.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"
#include "rendering/CelestialBodyModel.h"
#include "rendering/PerfLeverSwitches.h"
#include "rendering/SkyBandMetrics.h"
#include "rendering/TreeImpostorPolicy.h"

#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace Luminumbra::Client::Player;
using Luminumbra::Rendering::TreeImpostorsRequested;

namespace {
constexpr float kStanding = 1.8f;
constexpr float kCrouch = 0.9f;
} // namespace

TEST(ProfileFlight, ShippingRefusesFlightBeforeOpeningAWindow) {
    namespace client = Luminumbra::Client;
    const auto factory = client::ScenarioHarness::GetScenarioRunnerFactory();
    ASSERT_EQ(factory, nullptr);
    char name[] = "client";
    char option[] = "--profile-fly=22";
    char* argv[]{name, option};
    const auto flight = client::AdmitProfileFlight(factory, 2, argv);
    EXPECT_TRUE(flight.refused);
    EXPECT_FALSE(flight.allow_noclip);
    EXPECT_FALSE(flight.SessionPersistenceAllowed(false, 0, false, false));
    const auto play = client::AdmitProfileFlight(factory, 1, argv);
    EXPECT_FALSE(play.refused);
    EXPECT_FALSE(play.allow_noclip);
    EXPECT_TRUE(play.SessionPersistenceAllowed(false, 0, false, false));
}

TEST(HudDocumentSignatures, UnchangedInitialGenerationPreservesSignatures) {
    std::uint64_t seen_generation = 0;
    std::string texture = "texture";
    std::string farming = "farming";
    std::string clock = "clock";

    EXPECT_FALSE(Luminumbra::Client::App::InvalidateHudSignaturesOnDocumentChange(
        seen_generation, 0, texture, farming, clock));
    EXPECT_EQ(seen_generation, 0u);
    EXPECT_EQ(texture, "texture");
    EXPECT_EQ(farming, "farming");
    EXPECT_EQ(clock, "clock");
}

TEST(HudDocumentSignatures, ReplacementClearsOnceAndPreservesRewrittenSignatures) {
    std::uint64_t seen_generation = 0;
    std::string texture = "texture";
    std::string farming = "farming";
    std::string clock = "clock";

    EXPECT_TRUE(Luminumbra::Client::App::InvalidateHudSignaturesOnDocumentChange(
        seen_generation, 1, texture, farming, clock));
    EXPECT_EQ(seen_generation, 1u);
    EXPECT_TRUE(texture.empty());
    EXPECT_TRUE(farming.empty());
    EXPECT_TRUE(clock.empty());

    texture = "rewritten texture";
    farming = "rewritten farming";
    clock = "rewritten clock";
    EXPECT_FALSE(Luminumbra::Client::App::InvalidateHudSignaturesOnDocumentChange(
        seen_generation, 1, texture, farming, clock));
    EXPECT_EQ(seen_generation, 1u);
    EXPECT_EQ(texture, "rewritten texture");
    EXPECT_EQ(farming, "rewritten farming");
    EXPECT_EQ(clock, "rewritten clock");
}

TEST(HudDocumentSignatures, HotReloadAndReentryEachClearOnce) {
    std::uint64_t seen_generation = 0;
    std::string texture;
    std::string farming;
    std::string clock;

    for (std::uint64_t generation = 1; generation <= 3; ++generation) {
        SCOPED_TRACE(generation);
        texture = "texture";
        farming = "farming";
        clock = "clock";
        EXPECT_TRUE(Luminumbra::Client::App::InvalidateHudSignaturesOnDocumentChange(
            seen_generation, generation, texture, farming, clock));
        EXPECT_EQ(seen_generation, generation);
        EXPECT_TRUE(texture.empty());
        EXPECT_TRUE(farming.empty());
        EXPECT_TRUE(clock.empty());

        texture = "rewritten texture";
        farming = "rewritten farming";
        clock = "rewritten clock";
        EXPECT_FALSE(Luminumbra::Client::App::InvalidateHudSignaturesOnDocumentChange(
            seen_generation, generation, texture, farming, clock));
        EXPECT_EQ(seen_generation, generation);
        EXPECT_EQ(texture, "rewritten texture");
        EXPECT_EQ(farming, "rewritten farming");
        EXPECT_EQ(clock, "rewritten clock");
    }
}

TEST(SaveAnchor, StandingSaveRoundTripsFeet) {
    const glm::vec3 feet(12.0f, 17.152279f, 8.0f);
    const glm::vec3 anchor = SavedSpawnAnchorForFeet(feet, kStanding);
    EXPECT_FLOAT_EQ(anchor.y, feet.y + kStanding * 0.95f);
    const glm::vec3 reloaded = FeetFromSpawnAnchor(anchor, kStanding);
    EXPECT_FLOAT_EQ(reloaded.y, feet.y);
    EXPECT_FLOAT_EQ(reloaded.x, feet.x);
    EXPECT_FLOAT_EQ(reloaded.z, feet.z);
}

TEST(SaveAnchor, CrouchedSaveDoesNotLowerReloadedFeet) {
    const glm::vec3 feet(12.0f, 17.152279f, 8.0f);
    // The live camera while crouched sits at feet + 0.9 * crouch height.
    const glm::vec3 crouched_camera =
        feet + glm::vec3(0.0f, kCrouch * kCrouchingEyeHeightFactor, 0.0f);
    // Old behaviour: the save recorded the crouched camera; reload subtracted the standing eye.
    const glm::vec3 old_reload = FeetFromSpawnAnchor(crouched_camera, kStanding);
    EXPECT_NEAR(feet.y - old_reload.y, kStanding * 0.95f - kCrouch * 0.9f, 1e-5f); // 0.9 m defect
    // New behaviour: the anchor is stance-independent, so the reload restores the same feet.
    const glm::vec3 anchor = SavedSpawnAnchorForFeet(feet, kStanding);
    EXPECT_FLOAT_EQ(FeetFromSpawnAnchor(anchor, kStanding).y, feet.y);
}

TEST(TreeImpostorPolicy, UnsetEnablesImpostors) {
    EXPECT_TRUE(TreeImpostorsRequested(std::nullopt));
}

TEST(TreeImpostorPolicy, DocumentedDisableValuesDisableEverywhere) {
    EXPECT_FALSE(TreeImpostorsRequested(std::string("0")));
    EXPECT_FALSE(TreeImpostorsRequested(std::string("")));
    EXPECT_FALSE(TreeImpostorsRequested(std::string("0abc")));
    EXPECT_TRUE(TreeImpostorsRequested(std::string("1")));
    EXPECT_TRUE(TreeImpostorsRequested(std::string("yes")));
}

namespace {
using Luminumbra::BenchmarkPose::SelectStreamingPosition;
using Luminumbra::BenchmarkPose::StreamingInputs;

StreamingInputs BaseInputs() {
    StreamingInputs in{};
    in.fixed_cam_pos = glm::vec3(1.0f, 2.0f, 3.0f);
    in.camera_pos = glm::vec3(30.0f, 40.0f, 50.0f);
    in.player_pos = glm::vec3(-5.0f, -6.0f, -7.0f);
    return in;
}
} // namespace

TEST(BenchmarkPose, FixedCameraWinsOverEverything) {
    StreamingInputs in = BaseInputs();
    in.fixed_cam = true;
    in.benchmark_active = true;
    in.has_camera = true;
    in.cam_anchored = true;
    in.has_player = true;
    EXPECT_EQ(SelectStreamingPosition(in), in.fixed_cam_pos);
}

TEST(BenchmarkPose, BenchmarkWithCameraUsesDefaultPose) {
    StreamingInputs in = BaseInputs();
    in.benchmark_active = true;
    in.has_camera = true;
    in.has_player = true;
    EXPECT_EQ(SelectStreamingPosition(in), glm::vec3(8.0f, 56.0f, 8.0f));
}

TEST(BenchmarkPose, BenchmarkWithoutCameraFallsBackToPlayer) {
    StreamingInputs in = BaseInputs();
    in.benchmark_active = true;
    in.has_camera = false;
    in.has_player = true;
    EXPECT_EQ(SelectStreamingPosition(in), in.player_pos);
}

TEST(BenchmarkPose, InactiveBenchmarkAnchoredUsesCamera) {
    StreamingInputs in = BaseInputs();
    in.has_camera = true;
    in.cam_anchored = true;
    in.has_player = true;
    EXPECT_EQ(SelectStreamingPosition(in), in.camera_pos);
}

TEST(BenchmarkPose, UnanchoredWithPlayerUsesPlayer) {
    StreamingInputs in = BaseInputs();
    in.has_camera = true;
    in.has_player = true;
    EXPECT_EQ(SelectStreamingPosition(in), in.player_pos);
}

TEST(BenchmarkPose, UnanchoredWithoutPlayerUsesCamera) {
    StreamingInputs in = BaseInputs();
    in.has_camera = true;
    in.has_player = false;
    EXPECT_EQ(SelectStreamingPosition(in), in.camera_pos);
}

TEST(BenchmarkPose, ConstantsMatchRenderBenchmarkDefaults) {
    namespace BP = Luminumbra::BenchmarkPose;
    EXPECT_FLOAT_EQ(BP::kPosX, 8.0f);
    EXPECT_FLOAT_EQ(BP::kPosY, 56.0f);
    EXPECT_FLOAT_EQ(BP::kPosZ, 8.0f);
    EXPECT_FLOAT_EQ(BP::kYaw, 35.0f);
    EXPECT_FLOAT_EQ(BP::kPitch, -6.0f);
    EXPECT_FLOAT_EQ(BP::kTimeOfDay, 0.04f);
}

namespace {
namespace TV = Luminumbra::TimelapseVista;
constexpr int kDefaultSettle = 45; // kTimelapseSettleFrames in ClientAppContext.h
} // namespace

TEST(TimelapseVista, SettleFramesStayWithinDefaultAndOneMinute) {
    EXPECT_EQ(TV::ClampSettleFrames(kDefaultSettle, kDefaultSettle), kDefaultSettle);
    EXPECT_EQ(TV::ClampSettleFrames(0, kDefaultSettle), kDefaultSettle);
    EXPECT_EQ(TV::ClampSettleFrames(-5, kDefaultSettle), kDefaultSettle);
    EXPECT_EQ(TV::ClampSettleFrames(600, kDefaultSettle), 600);
    EXPECT_EQ(TV::ClampSettleFrames(TV::kMaxSettleFrames, kDefaultSettle), TV::kMaxSettleFrames);
    EXPECT_EQ(TV::ClampSettleFrames(TV::kMaxSettleFrames + 1, kDefaultSettle),
              TV::kMaxSettleFrames);
    EXPECT_EQ(TV::ClampSettleFrames(std::numeric_limits<int>::max(), kDefaultSettle),
              TV::kMaxSettleFrames);
}

TEST(TimelapseVista, AnExplicitStartTimeHoldsWithAZeroStep) {
    EXPECT_TRUE(TV::PinsTimeOfDay(4, 0.0f, false, true));
    EXPECT_TRUE(TV::PinsTimeOfDay(4, 0.01f, false, false));
    EXPECT_TRUE(TV::PinsTimeOfDay(4, 0.0f, true, false));
    EXPECT_FALSE(TV::PinsTimeOfDay(4, 0.0f, false, false)) << "no request leaves the live clock";
    EXPECT_FALSE(TV::PinsTimeOfDay(0, 0.01f, true, true)) << "not a timelapse";
}

TEST(TimelapseVista, SnowCoverIsPinnedOnlyWhenRequested) {
    EXPECT_FALSE(TV::SettledSnow(false, 100));
    EXPECT_FLOAT_EQ(TV::SettledSnow(true, 100).value_or(-1.0f), 1.0f);
    EXPECT_FLOAT_EQ(TV::SettledSnow(true, 40).value_or(-1.0f), 0.4f);
    EXPECT_FLOAT_EQ(TV::SettledSnow(true, 0).value_or(-1.0f), 0.0f);
    EXPECT_FLOAT_EQ(TV::SettledSnow(true, 900).value_or(-1.0f), 1.0f);
    EXPECT_FLOAT_EQ(TV::SettledSnow(true, -5).value_or(-1.0f), 0.0f);
}

TEST(TimelapseVista, PanParsesFiniteValuesAndClampsToTwoDegrees) {
    EXPECT_EQ(TV::ParsePanDegrees("0.5"), std::optional<float>(0.5f));
    EXPECT_EQ(TV::ParsePanDegrees("-1.25"), std::optional<float>(-1.25f));
    EXPECT_EQ(TV::ParsePanDegrees("0"), std::optional<float>(0.0f));
    EXPECT_EQ(TV::ParsePanDegrees("2"), std::optional<float>(TV::kMaxPanDegreesPerFrame));
    EXPECT_EQ(TV::ParsePanDegrees("45"), std::optional<float>(TV::kMaxPanDegreesPerFrame));
    EXPECT_EQ(TV::ParsePanDegrees("-45"), std::optional<float>(-TV::kMaxPanDegreesPerFrame));
    EXPECT_EQ(TV::ParsePanDegrees("1e30"), std::optional<float>(TV::kMaxPanDegreesPerFrame));
}

TEST(TimelapseVista, PanRefusesEmptyGarbageAndNonFiniteInput) {
    for (const char* text : {"", "abc", "nan", "NaN", "-nan", "inf", "-inf", "infinity", "1e999"}) {
        SCOPED_TRACE(text);
        EXPECT_EQ(TV::ParsePanDegrees(text), std::nullopt);
    }
}

TEST(TimelapseVista, FramingLooksTowardTheSunsetSideJustBelowTheHorizon) {
    const glm::vec3 spawn(100.0f, 40.0f, -20.0f);
    const auto framing = TV::VistaFraming(spawn);
    // Low camera: well under the 16-30 m overlooks of the rain/drain framings.
    EXPECT_FLOAT_EQ(framing.position.y - spawn.y, 10.0f);
    const glm::vec3 d = glm::normalize(framing.target - framing.position);
    EXPECT_LT(d.x, -0.9f); // the sun sets toward -x
    const float pitch = glm::degrees(std::asin(d.y));
    EXPECT_LT(pitch, 0.0f);
    EXPECT_GT(pitch, -10.0f);
    // The framing follows the spawn point, not world coordinates.
    const auto moved = TV::VistaFraming(spawn + glm::vec3(5.0f, -3.0f, 7.0f));
    EXPECT_FLOAT_EQ(moved.position.x - framing.position.x, 5.0f);
    EXPECT_FLOAT_EQ(moved.target.y - framing.target.y, -3.0f);
    EXPECT_FLOAT_EQ(moved.target.z - framing.target.z, 7.0f);
}

TEST(TimelapseVista, GroveFramingContainsTheCompleteHorizonAuditWindow) {
    namespace R = Luminumbra::Rendering;
    const glm::vec3 spawn(8.0f, 15.0f, 8.0f);
    const auto framing = TV::GroveFraming(spawn);
    const glm::vec3 direction = glm::normalize(framing.target - framing.position);
    const double pitch = std::asin(static_cast<double>(direction.y));
    constexpr double pi = 3.14159265358979323846;
    for (const int height : {800, 1600}) {
        const double horizon = R::HorizonRowFromTop(height, pi / 4.0, pitch);
        const std::vector<unsigned char> pixels(static_cast<std::size_t>(3840 * height * 3), 30);
        EXPECT_TRUE(R::MeasureHorizonGlow(pixels, 3840, height, horizon).judged) << horizon;
        EXPECT_TRUE(R::MeasureHorizonRowStep(pixels, 3840, height, horizon).judged) << horizon;
    }
    const auto moved = TV::GroveFraming(spawn + glm::vec3(5.0f, -3.0f, 7.0f));
    EXPECT_EQ(moved.target - moved.position, framing.target - framing.position);
}

TEST(TimelapseVista, MoonProjectsIntoUpperThirdAcrossMidnightAndSeasons) {
    namespace R = Luminumbra::Rendering;
    // Default calendar starts in midwinter. Also cross the equinox and summer
    // solstice, where the moon passes on the other side of the zenith.
    const Luminumbra::world::WorldClock start;
    const auto year = start.year_length_ticks();
    for (const auto tick : {start.tick(), year / 4, year / 2}) {
        SCOPED_TRACE(tick);
        const Luminumbra::world::WorldClock clock(tick);
        for (const float tod : {0.45f, 0.5f, 0.55f}) {
            SCOPED_TRACE(tod);
            const auto sky = R::EvaluateCelestialBodies(tod,
                                                        R::ComputeSeason(clock).sunDeclination,
                                                        tick,
                                                        1.0f,
                                                        clock.lunar_period_ticks());
            R::Camera camera;
            const auto aim = TV::MoonAim(sky.moon.travel_direction, camera.Zoom);
            camera.Yaw = aim.yaw;
            camera.Pitch = aim.pitch;
            camera.updateCameraVectors();
            // SkyboxPass places the disc opposite the direction the light travels.
            const glm::vec4 disc(-sky.moon.travel_direction * 100.0f, 1.0f);
            const auto clip =
                camera.GetProjectionMatrix(3840, 1600) * camera.GetViewMatrix() * disc;
            ASSERT_GT(clip.w, 0.0f);
            const auto ndc = glm::vec3(clip) / clip.w;
            EXPECT_NEAR(ndc.x, 0.0f, 0.001f);
            EXPECT_NEAR(ndc.y, 1.0f / 3.0f, 0.001f);
            EXPECT_GE(ndc.z, 0.0f);
            EXPECT_LE(ndc.z, 1.0f);
        }
    }
}

TEST(TimelapseVista, PanAccumulatesPerCapturedFrameAndZeroKeepsTheFramingFixed) {
    EXPECT_FLOAT_EQ(TV::PanYawOffset(0.0f, 0), 0.0f);
    EXPECT_FLOAT_EQ(TV::PanYawOffset(0.0f, 900), 0.0f);
    EXPECT_FLOAT_EQ(TV::PanYawOffset(0.5f, 0), 0.0f);
    EXPECT_FLOAT_EQ(TV::PanYawOffset(0.5f, 10), 5.0f);
    EXPECT_FLOAT_EQ(TV::PanYawOffset(-2.0f, 90), -180.0f);
}

TEST(TimelapseVista, VistaTakesPrecedenceOverScenarioFramings) {
    EXPECT_FALSE(TV::ScenarioMayFrameCamera(true));
    EXPECT_TRUE(TV::ScenarioMayFrameCamera(false));
}

TEST(PerfLeverSwitches, DefaultsAndClosedIds) {
    using Luminumbra::Rendering::PerfLever;
    using Luminumbra::Rendering::PerfLeverSwitches;
    const auto expected = std::to_array<std::string_view>({"static_prop_spatial",
                                                           "water_caustics_skip",
                                                           "opaque_copy_prune",
                                                           "sky_lut_async_readback",
                                                           "far_mdi",
                                                           "far_unmapped_geometry",
                                                           "far_command_reuse",
                                                           "far_wait_prune",
                                                           "far_copy_wait",
                                                           "far_flat_records",
                                                           "far_pool_split",
                                                           "far_visibility",
                                                           "shadow_reuse",
                                                           "ladder_sky_skip",
                                                           "cloud_reuse",
                                                           "ssao_fast_filter",
                                                           "gpu_timer_poll",
                                                           "draw_preparation_reuse",
                                                           "draw_submission_reuse",
                                                           "bush_shadows"});
    EXPECT_EQ(PerfLeverSwitches::Ids(), expected);
    for (const auto& value : {std::optional<std::string>{}, std::optional<std::string>{""}}) {
        const auto switches = PerfLeverSwitches::Parse(value);
        EXPECT_TRUE(switches.Error().empty());
        for (std::size_t index = 0; index < expected.size(); ++index) {
            const auto lever = static_cast<PerfLever>(index);
            EXPECT_EQ(switches.Enabled(lever), lever != PerfLever::SkyLutAsyncReadback);
        }
    }
}

TEST(PerfLeverSwitches, SkyReadbackIsSynchronousExceptInEnabledTimingArms) {
    using Luminumbra::Rendering::PerfLever;
    using Luminumbra::Rendering::PerfLeverSwitches;
    constexpr auto sky = PerfLever::SkyLutAsyncReadback;
    EXPECT_FALSE(PerfLeverSwitches{}.Enabled(sky));
    EXPECT_TRUE(PerfLeverSwitches::ForTimingArm("").Enabled(sky));
    EXPECT_TRUE(PerfLeverSwitches::ForTimingArm("opaque_copy_prune").Enabled(sky));
    const auto off = PerfLeverSwitches::ForTimingArm("sky_lut_async_readback");
    ASSERT_TRUE(off.Error().empty());
    EXPECT_FALSE(off.Enabled(sky));
    EXPECT_TRUE(off.Enabled(PerfLever::OpaqueCopyPrune));
    const auto invalid = PerfLeverSwitches::ForTimingArm("opaque_copy_prune,unknown");
    EXPECT_FALSE(invalid.Error().empty());
    EXPECT_FALSE(invalid.Enabled(sky));
    EXPECT_TRUE(invalid.Enabled(PerfLever::OpaqueCopyPrune));
}

TEST(PerfLeverSwitches, SingleAndCombinedOffSwitches) {
    using Luminumbra::Rendering::PerfLever;
    using Luminumbra::Rendering::PerfLeverSwitches;
    const auto ids = PerfLeverSwitches::Ids();
    for (std::size_t selected = 0; selected < ids.size(); ++selected) {
        const auto switches = PerfLeverSwitches::Parse(std::string(ids[selected]));
        EXPECT_TRUE(switches.Error().empty());
        for (std::size_t index = 0; index < ids.size(); ++index) {
            const auto lever = static_cast<PerfLever>(index);
            EXPECT_EQ(switches.Enabled(lever),
                      index != selected && lever != PerfLever::SkyLutAsyncReadback);
        }
    }
    const auto combined = PerfLeverSwitches::Parse("static_prop_spatial,opaque_copy_prune");
    EXPECT_FALSE(combined.Enabled(PerfLever::StaticPropSpatial));
    EXPECT_TRUE(combined.Enabled(PerfLever::WaterCausticsSkip));
    EXPECT_FALSE(combined.Enabled(PerfLever::OpaqueCopyPrune));
    EXPECT_FALSE(combined.Enabled(PerfLever::SkyLutAsyncReadback));
    const auto all = PerfLeverSwitches::Parse(
        "static_prop_spatial,water_caustics_skip,opaque_copy_prune,sky_lut_async_readback,"
        "far_mdi,far_unmapped_geometry,far_command_reuse,far_wait_prune,"
        "far_copy_wait,far_flat_records,far_pool_split,far_visibility,"
        "shadow_reuse,ladder_sky_skip,cloud_reuse,ssao_fast_filter,gpu_timer_poll,"
        "draw_preparation_reuse,draw_submission_reuse,bush_shadows");
    EXPECT_TRUE(all.Error().empty());
    for (std::size_t index = 0; index < ids.size(); ++index) {
        EXPECT_FALSE(all.Enabled(static_cast<PerfLever>(index)));
    }
}

TEST(PerfLeverSwitches, LegacyIndirectRequestKeepsBatchedSubmission) {
    using Luminumbra::Rendering::PerfLever;
    using Luminumbra::Rendering::PerfLeverSwitches;
    const auto switches = PerfLeverSwitches::Parse("far_uniform_draws,far_flat_records");
    EXPECT_TRUE(switches.Error().empty());
    EXPECT_TRUE(switches.Enabled(PerfLever::FarMultiDraw));
    EXPECT_FALSE(switches.Enabled(PerfLever::FarFlatRecords));
    for (const auto* tokens : {"far_mdi,far_uniform_draws",
                               "far_uniform_draws,far_mdi",
                               "far_uniform_draws,far_uniform_draws"})
        EXPECT_FALSE(PerfLeverSwitches::Parse(tokens).Error().empty());
}

TEST(PerfLeverSwitches, InvalidInputNeverPublishesPartialSwitches) {
    using Luminumbra::Rendering::PerfLever;
    using Luminumbra::Rendering::PerfLeverSwitches;
    for (const std::string token : {"unknown",
                                    "",
                                    "static_prop_spatial",
                                    " water_caustics_skip",
                                    "water_caustics_skip ",
                                    "water\tcaustics_skip",
                                    "STATIC_PROP_SPATIAL",
                                    "0"}) {
        const auto switches = PerfLeverSwitches::Parse("static_prop_spatial," + token);
        EXPECT_NE(switches.Error().find("'" + token + "'"), std::string::npos);
        for (std::size_t index = 0; index < PerfLeverSwitches::Ids().size(); ++index) {
            const auto lever = static_cast<PerfLever>(index);
            EXPECT_EQ(switches.Enabled(lever), PerfLeverSwitches{}.Enabled(lever));
        }
    }
    for (const std::string value : {",static_prop_spatial",
                                    "static_prop_spatial,,opaque_copy_prune",
                                    "static_prop_spatial,",
                                    " ",
                                    "\n",
                                    ","}) {
        const auto switches = PerfLeverSwitches::Parse(value);
        EXPECT_FALSE(switches.Error().empty());
        for (std::size_t index = 0; index < PerfLeverSwitches::Ids().size(); ++index) {
            const auto lever = static_cast<PerfLever>(index);
            EXPECT_EQ(switches.Enabled(lever), PerfLeverSwitches{}.Enabled(lever));
        }
    }
}

TEST(PlayerBodyContinuation, Feet) {
    const glm::vec3 feet(5.125f, 12.25f, -3.5f);
    constexpr float new_rig = 2.1f;
    EXPECT_FLOAT_EQ(StandingEyeHeight(new_rig), 1.8f * 0.95f);
    for (const float offset : {kCrouch * kCrouchingEyeHeightFactor, 1.8f * 0.95f + 0.025f}) {
        SCOPED_TRACE(offset);
        const glm::vec3 camera = feet + glm::vec3(0, offset, 0);
        const auto saved = SavedSpawnAnchor(false, feet, camera);

        EXPECT_EQ(saved, SavedSpawnAnchorForFeet(feet, new_rig));
        EXPECT_EQ(SavedSpawnAnchor(true, feet, camera), camera);
        EXPECT_FLOAT_EQ(FeetFromSpawnAnchor(saved, new_rig).y, feet.y);
        EXPECT_NE(FeetFromSpawnAnchor(camera).y, feet.y);
        EXPECT_NE(saved.y - new_rig * 0.95f, feet.y);
    }
}
