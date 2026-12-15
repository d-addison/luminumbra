#include "luminumbra_client/rendering/CaptureVerdict.h"

#include "../support/UniqueTempPath.h"
#include "core/CaptureSizePolicy.h"
#include "core/EngineVersion.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "rendering/RenderFrameTypes.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;

// Must equal MAX_VERDICT_BYTES in tools/timelapse_critique.py.
constexpr std::size_t kPythonVerdictByteLimit = 70'254'592;
// Must equal VERDICT_PRODUCER_BYTES in tools/timelapse_critique.py.
constexpr std::size_t kPythonVerdictProducerBytes = 56'089'270;

CaptureVerdictFrame Frame(std::uint64_t tick, double elevation, double luma) {
    CaptureVerdictFrame frame;
    frame.simulation_tick = tick;
    frame.sun_elevation_degrees = elevation;
    frame.moon_illumination = 1.0;
    frame.mean_display_luma = luma;
    // A real capture always has a non-empty analysis image; a zero area is a separate case.
    frame.defects.analysis_width = 100;
    frame.defects.analysis_height = 100;
    return frame;
}

Json FindCheck(const CaptureVerdict& verdict, std::string_view id) {
    const auto report = Json::parse(verdict.evaluate().json);
    for (const auto& check : report.at("checks")) {
        if (check.at("id").get<std::string>() == id) {
            return check;
        }
    }
    ADD_FAILURE() << "Missing check " << id;
    return Json::object();
}

TEST(CaptureVerdict, WrongCaptureSizeLeavesRunCompleteUnmeasured) {
    using namespace Luminumbra::Client::ScenarioHarness;
    for (const auto mode : {CaptureVerdictMode::Timelapse, CaptureVerdictMode::Survey}) {
        CaptureVerdict verdict(mode);
        const auto size = JudgeCaptureSize(
            {kCapturePinnedWidth, kCapturePinnedHeight}, {1028, 749}, {1028, 749}, {1028, 749});
        ASSERT_FALSE(size.accepted);
        verdict.mark_unmeasured(size.detail);
        const auto result = verdict.evaluate();
        EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
        EXPECT_EQ(result.exit_code(), 3);
        const auto report = Json::parse(result.json);
        EXPECT_EQ(report.at("frames"), 0);
        const auto check = FindCheck(verdict, "run_complete");
        EXPECT_EQ(check.at("status"), "unmeasured");
        EXPECT_EQ(check.at("detail"), size.detail);
    }
}

TEST(CaptureVerdict, CaptureDiagnosticsRefuseBothNewControlsBeforeOutputs) {
    for (const auto* option : {"--verdict-out=verdict.json", "--timelapse-weather=clear"}) {
        std::vector<std::string> arguments{"client", "--capture-diagnostics", option};
        std::vector<char*> argv;
        for (auto& argument : arguments) {
            argv.push_back(argument.data());
        }
        try {
            (void)Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                static_cast<int>(argv.size()), argv.data());
            FAIL() << "capture diagnostics accepted " << option;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find("capture diagnostics refuse"),
                      std::string::npos);
            EXPECT_NE(std::string(error.what())
                          .find(std::string(option).substr(0, std::string(option).find('='))),
                      std::string::npos);
        }
    }
}

TEST(CaptureVerdict, TemporalExecutionRefusesVerdictWriter) {
    std::vector<std::string> arguments{"client",
                                       "--scenario=temporal_audit",
                                       "--temporal-audit-plan=day-night",
                                       "--temporal-start-tick=0",
                                       "--temporal-tick-rate=30",
                                       "--temporal-day-ticks=162000",
                                       "--temporal-dawn-tick=27000",
                                       "--temporal-dusk-tick=135000",
                                       "--capture-diagnostics",
                                       "--temporal-site=spawn",
                                       "--temporal-roi=full-frame",
                                       "--verdict-out=verdict.json"};
    std::vector<char*> argv;
    for (auto& argument : arguments) {
        argv.push_back(argument.data());
    }
    try {
        (void)Luminumbra::Client::ScenarioHarness::ParseTemporalAuditRuntimeOptions(
            static_cast<int>(argv.size()), argv.data());
        FAIL() << "temporal execution accepted --verdict-out";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string(error.what()).find("temporal execution refuses --verdict-out"),
                  std::string::npos);
    }
}

TEST(CaptureVerdict, SkyBandUsesBottomUpRowsAndRec709Weights) {
    for (const int height : {1, 2, 3, 7, 10}) {
        constexpr int width = 2;
        const int band_rows = std::max(1, static_cast<int>(0.30 * height));
        std::vector<unsigned char> pixels(static_cast<std::size_t>(width * height * 3), 200);
        for (int pixel = width * (height - band_rows); pixel < width * height; ++pixel) {
            const auto offset = static_cast<std::size_t>(pixel * 3);
            pixels[offset] = 10;
            pixels[offset + 1] = 20;
            pixels[offset + 2] = 30;
        }
        const auto health = AnalyzeFrameHealth(width, height, pixels);
        ASSERT_TRUE(health.ok);
        EXPECT_NEAR(health.sky_band_mean_luminance,
                    (0.2126 * 10 + 0.7152 * 20 + 0.0722 * 30) / 255.0,
                    1e-12);
        const auto json = Json::parse(FrameHealthToJson(health));
        EXPECT_DOUBLE_EQ(json.at("sky_band_mean_luminance").get<double>(),
                         health.sky_band_mean_luminance);
    }
}
TEST(CaptureVerdict, TwilightNamesGroundAndSkyWithoutChangingWholeFrameGate) {
    for (const bool ground_cliff : {true, false}) {
        CaptureVerdict verdict;
        auto upper = Frame(0, 2, 100);
        auto lower = Frame(1800, -5, 70);
        upper.ground_band_luma = upper.sky_band_luma = 100;
        lower.ground_band_luma = ground_cliff ? 34.3 : 71.3;
        lower.sky_band_luma = ground_cliff ? 71.3 : 34.3;
        ASSERT_TRUE(verdict.append(upper));
        ASSERT_TRUE(verdict.append(lower));
        const auto check = FindCheck(verdict, "twilight_cliff");
        EXPECT_EQ(check.at("status"), "pass");
        EXPECT_EQ(check.at("failed_layers"),
                  Json::array({ground_cliff ? "ground_band" : "sky_band"}));
        EXPECT_NEAR(check.at("sky_band_ratio").get<double>(), ground_cliff ? .713 : .343, 1e-12);
        EXPECT_EQ(check.at("passages").at(0).at("sky_band_ratio"), check.at("sky_band_ratio"));
    }
    CaptureVerdict whole_cliff;
    auto upper = Frame(0, 2, 100);
    auto lower = Frame(1800, -5, 30);
    upper.ground_band_luma = upper.sky_band_luma = 100;
    lower.ground_band_luma = lower.sky_band_luma = 71.3;
    ASSERT_TRUE(whole_cliff.append(upper));
    ASSERT_TRUE(whole_cliff.append(lower));
    const auto check = FindCheck(whole_cliff, "twilight_cliff");
    EXPECT_EQ(check.at("status"), "fail");
    EXPECT_EQ(check.at("failed_layers"), Json::array({"whole_frame"}));
}
TEST(CaptureVerdict, NewChecksRedQuietAndEveryFieldRoundTrips) {
    const std::array<std::array<double, 3>, 4> audit{
        {{1, 1, 0}, {3.5, 3.4, 2.6}, {8.7, 9.1, 8.5}, {17.2, 18.0, 17.1}}};
    for (const auto& rgb : audit) {
        const double excess = SkyBandDetail::Luma(rgb);
        const double chroma = (*std::max_element(rgb.begin(), rgb.end()) -
                               *std::min_element(rgb.begin(), rgb.end())) /
                              std::max(excess, 1.0);
        CaptureVerdict verdict;
        auto frame = Frame(0, -21.3, 40);
        frame.sky_band_luma = 45;
        frame.ground_band_luma = 20;
        frame.horizon_glow = HorizonGlowFrame{true, rgb, excess, chroma, .375};
        frame.horizon_row_step_excess = excess > 2 ? 1.5 : .75;
        frame.horizon_bright_band_excess = 12;
        const bool red = excess > 2;
        frame.water_mesh_horizon = WaterMeshHorizonFrame{12, red ? 12u : 0u, red ? 12u : 0u, 12, 0};
        ASSERT_TRUE(verdict.append(frame));
        const auto status = red ? "fail" : "pass";
        const auto glow = FindCheck(verdict, "predawn_glow");
        EXPECT_EQ(glow.at("status"), status);
        EXPECT_EQ(glow.at("achromatic_frames"), red ? 1 : 0);
        EXPECT_EQ(glow.at("first_flagged_frame"), red ? Json(0) : Json(nullptr));
        EXPECT_EQ(FindCheck(verdict, "night_horizon_row_step").at("status"), status);
        EXPECT_EQ(FindCheck(verdict, "water_above_horizon").at("status"), status);
        EXPECT_EQ(FindCheck(verdict, "water_above_horizon").at("max_above_horizon_triangles"), 12);
        EXPECT_EQ(FindCheck(verdict, "water_near_vertical").at("status"), status);
        const auto moon = FindCheck(verdict, "clear_moon_night_underexposed");
        EXPECT_EQ(moon.at("sky_band_min_luma"), 45);
        EXPECT_EQ(moon.at("ground_band_min_luma"), 20);
        const auto record = Json::parse(verdict.evaluate().json).at("frame_records").at(0);
        EXPECT_EQ(record.at("sky_band_luma"), 45);
        EXPECT_EQ(record.at("horizon_glow"),
                  (Json{{"judged", true},
                        {"excess_rgb", rgb},
                        {"excess_luma", excess},
                        {"chroma_ratio", chroma},
                        {"peak_column_fraction", .375}}));
        EXPECT_EQ(record.at("horizon_row_step_excess"), red ? 1.5 : .75);
        EXPECT_EQ(record.at("horizon_bright_band_excess"), 12);
        EXPECT_EQ(record.at("water_mesh_horizon"),
                  (Json{{"above_horizon_triangles", 12},
                        {"tilted_above_horizon_triangles", red ? 12 : 0},
                        {"near_vertical_triangles", red ? 12 : 0},
                        {"triangles", 12},
                        {"unaudited_chunks", 0}}));
    }
}
TEST(CaptureVerdict, UnauditedWaterChunksNeverPassTheWaterChecks) {
    struct Case {
        WaterMeshHorizonFrame second;
        const char* above;
        const char* vertical;
    };
    // The first frame is fully audited and clean; the second varies.
    for (const auto& [second, above, vertical] : {Case{{0, 0, 0, 8, 0}, "pass", "pass"},
                                                  Case{{0, 0, 0, 8, 1}, "unmeasured", "unmeasured"},
                                                  Case{{4, 4, 0, 8, 1}, "fail", "unmeasured"},
                                                  Case{{0, 0, 3, 8, 2}, "unmeasured", "fail"}}) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -21.3, 40);
        frame.water_mesh_horizon = WaterMeshHorizonFrame{0, 0, 0, 8, 0};
        ASSERT_TRUE(verdict.append(frame));
        frame = Frame(1, -21.0, 40);
        frame.water_mesh_horizon = second;
        ASSERT_TRUE(verdict.append(frame));
        const auto above_check = FindCheck(verdict, "water_above_horizon");
        const auto vertical_check = FindCheck(verdict, "water_near_vertical");
        EXPECT_EQ(above_check.at("status"), above);
        EXPECT_EQ(vertical_check.at("status"), vertical);
        EXPECT_EQ(above_check.at("measured").is_null(), std::string_view(above) == "unmeasured");
        EXPECT_EQ(vertical_check.at("measured").is_null(),
                  std::string_view(vertical) == "unmeasured");
    }
}

TEST(CaptureVerdict, BrightBandOverTheLimitFailsAndUnderItPasses) {
    for (const auto& [excess, status] : {std::pair{kHorizonBrightBandMaxExcess - 0.5, "pass"},
                                         std::pair{kHorizonBrightBandMaxExcess, "pass"},
                                         std::pair{kHorizonBrightBandMaxExcess + 0.5, "fail"}}) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -21.3, 40);
        frame.horizon_row_step_excess = 0.5;
        frame.horizon_bright_band_excess = excess;
        ASSERT_TRUE(verdict.append(frame));
        // The row step stays within its own limit, so only the bright band can decide.
        EXPECT_EQ(FindCheck(verdict, "night_horizon_row_step").at("status"), "pass");
        const auto check = FindCheck(verdict, "night_horizon_bright_band");
        EXPECT_EQ(check.at("status"), status);
        EXPECT_EQ(check.at("measured"), excess);
        EXPECT_EQ(check.at("limit"), kHorizonBrightBandMaxExcess);
        if (std::string_view(status) == "fail") {
            EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Fail);
        }
    }
    // Daylight and missing-band frames cannot vouch for the night bright band.
    CaptureVerdict daylight;
    auto frame = Frame(0, 10, 40);
    frame.horizon_row_step_excess = 0.5;
    frame.horizon_bright_band_excess = 50;
    ASSERT_TRUE(daylight.append(frame));
    EXPECT_EQ(FindCheck(daylight, "night_horizon_bright_band").at("status"), "unmeasured");
    CaptureVerdict missing;
    frame.sun_elevation_degrees = -21.3;
    frame.horizon_bright_band_excess.reset();
    ASSERT_TRUE(missing.append(frame));
    const auto unmeasured = FindCheck(missing, "night_horizon_bright_band");
    EXPECT_EQ(unmeasured.at("status"), "unmeasured");
    EXPECT_TRUE(unmeasured.at("measured").is_null());
    CaptureVerdict legacy;
    ASSERT_TRUE(legacy.append(Frame(0, -21.3, 40)));
    const auto legacy_report = Json::parse(legacy.evaluate().json);
    for (const auto& check : legacy_report.at("checks")) {
        EXPECT_NE(check.at("id"), "night_horizon_bright_band");
    }
}
TEST(CaptureVerdict, BrightBandWithoutRowStepIsMeasuredIndependently) {
    for (const bool with_clean : {false, true}) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -21.3, 40);
        const double excess = with_clean ? kHorizonBrightBandMaxExcess + 10 : 1;
        frame.horizon_bright_band_excess = excess;
        ASSERT_TRUE(verdict.append(frame));
        if (with_clean) {
            auto clean = Frame(1, -21.0, 40);
            clean.horizon_glow = HorizonGlowFrame{true, {}, 1, .1, .2};
            clean.horizon_row_step_excess = 0.5;
            clean.horizon_bright_band_excess = 1;
            ASSERT_TRUE(verdict.append(clean));
        }
        const auto row = FindCheck(verdict, "night_horizon_row_step");
        EXPECT_EQ(row.at("status"), "unmeasured");
        EXPECT_TRUE(row.at("measured").is_null());
        EXPECT_EQ(row.at("bright_band_max_excess"), excess);
        const auto bright = FindCheck(verdict, "night_horizon_bright_band");
        EXPECT_EQ(bright.at("status"), with_clean ? "fail" : "pass");
        EXPECT_EQ(bright.at("measured"), excess);
    }
}

TEST(CaptureVerdict, HorizonBandSetterRecordsRealHelperCoverage) {
    constexpr int width = 128;
    constexpr int height = 128;
    // Fixed supported RGB8 image; the sampling window at row zero lies above the image.
    const std::vector<unsigned char> pixels(static_cast<std::size_t>(width * height * 3), 40);
    ASSERT_TRUE(SkyBandDimensionsSupported(width, height));
    const auto glow = MeasureHorizonGlow(pixels, width, height, 0.0);
    const auto row_step = MeasureHorizonRowStep(pixels, width, height, 0.0);
    ASSERT_FALSE(glow.judged);
    ASSERT_FALSE(row_step.judged);
    for (const double elevation : {-21.3, kSkyBandNightSunElevationDegrees, 10.0}) {
        auto frame = Frame(0, elevation, 40);
        frame.set_horizon_band(width, height, glow, row_step);
        EXPECT_FALSE(frame.horizon_band_unsupported);
        const bool night = elevation < kSkyBandNightSunElevationDegrees;
        EXPECT_EQ(frame.horizon_band_unjudged, night);
        EXPECT_FALSE(frame.horizon_glow.has_value());
        EXPECT_FALSE(frame.horizon_row_step_excess.has_value());
        EXPECT_FALSE(frame.horizon_bright_band_excess.has_value());
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(frame));
        const auto result = verdict.evaluate();
        const auto report = Json::parse(result.json);
        EXPECT_EQ(report.at("schema"), "luminumbra.verdict.v1");
        EXPECT_EQ(report.at("frame_records").at(0).at("horizon_band_unjudged"), night);
        if (night) {
            for (const auto* id :
                 {"predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"}) {
                EXPECT_EQ(FindCheck(verdict, id).at("status"), "unmeasured") << id;
            }
            EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
            EXPECT_NE(result.exit_code(), 0);
        } else {
            for (const auto& check : report.at("checks")) {
                EXPECT_NE(check.at("id"), "predawn_glow");
                EXPECT_NE(check.at("id"), "night_horizon_row_step");
                EXPECT_NE(check.at("id"), "night_horizon_bright_band");
            }
        }
    }
    auto unsupported = Frame(0, -21.3, 40);
    const auto unsupported_glow = MeasureHorizonGlow(pixels, 5120, height, 64.0);
    const auto unsupported_step = MeasureHorizonRowStep(pixels, 5120, height, 64.0);
    ASSERT_FALSE(unsupported_glow.judged);
    ASSERT_FALSE(unsupported_step.judged);
    unsupported.set_horizon_band(5120, height, unsupported_glow, unsupported_step);
    EXPECT_TRUE(unsupported.horizon_band_unsupported);
    EXPECT_FALSE(unsupported.horizon_band_unjudged);
    EXPECT_FALSE(unsupported.horizon_glow.has_value());
    EXPECT_FALSE(unsupported.horizon_row_step_excess.has_value());
    EXPECT_FALSE(unsupported.horizon_bright_band_excess.has_value());
    // Repeated calls replace stale flags and measurements in both directions.
    const auto judged_glow = MeasureHorizonGlow(pixels, width, height, 64.0);
    const auto judged_step = MeasureHorizonRowStep(pixels, width, height, 64.0);
    ASSERT_TRUE(judged_glow.judged);
    ASSERT_TRUE(judged_step.judged);
    unsupported.set_horizon_band(width, height, judged_glow, judged_step);
    EXPECT_FALSE(unsupported.horizon_band_unsupported);
    EXPECT_FALSE(unsupported.horizon_band_unjudged);
    ASSERT_TRUE(unsupported.horizon_glow.has_value());
    EXPECT_TRUE(unsupported.horizon_glow->judged);
    EXPECT_EQ(unsupported.horizon_row_step_excess, judged_step.worst_step_excess);
    EXPECT_EQ(unsupported.horizon_bright_band_excess, judged_step.bright_band_excess);
    unsupported.set_horizon_band(width, height, glow, row_step);
    EXPECT_TRUE(unsupported.horizon_band_unjudged);
    EXPECT_FALSE(unsupported.horizon_glow.has_value());
    EXPECT_FALSE(unsupported.horizon_row_step_excess.has_value());
    EXPECT_FALSE(unsupported.horizon_bright_band_excess.has_value());
}

TEST(CaptureVerdict, HorizonBandSetterRetainsEachJudgedHelperAndMeasuredFailures) {
    for (const bool glow_judged : {false, true}) {
        auto frame = Frame(0, -21.3, 40);
        frame.set_horizon_band(128,
                               128,
                               HorizonGlowFrame{glow_judged, {}, 1, .1, .2},
                               HorizonRowStepMetrics{!glow_judged, 0.5, 1});
        EXPECT_TRUE(frame.horizon_band_unjudged);
        EXPECT_FALSE(frame.horizon_band_unsupported);
        EXPECT_EQ(frame.horizon_glow.has_value(), glow_judged);
        EXPECT_EQ(frame.horizon_row_step_excess.has_value(), !glow_judged);
        EXPECT_EQ(frame.horizon_bright_band_excess.has_value(), !glow_judged);
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(frame));
        const auto glow_check = FindCheck(verdict, "predawn_glow");
        EXPECT_EQ(glow_check.at("status"), glow_judged ? "pass" : "unmeasured");
        EXPECT_EQ(glow_check.at("measured"), glow_judged ? Json(1) : Json(nullptr));
        const auto step_check = FindCheck(verdict, "night_horizon_row_step");
        EXPECT_EQ(step_check.at("status"), glow_judged ? "unmeasured" : "pass");
        EXPECT_EQ(step_check.at("measured"), glow_judged ? Json(nullptr) : Json(0.5));
        const auto bright_check = FindCheck(verdict, "night_horizon_bright_band");
        EXPECT_EQ(bright_check.at("status"), glow_judged ? "unmeasured" : "pass");
        EXPECT_EQ(bright_check.at("measured"), glow_judged ? Json(nullptr) : Json(1));
    }
    CaptureVerdict mixed;
    auto missing = Frame(0, -21.3, 40);
    missing.set_horizon_band(128, 128, HorizonGlowFrame{}, HorizonRowStepMetrics{});
    ASSERT_TRUE(mixed.append(missing));
    auto measured = Frame(1, -21.0, 40);
    measured.set_horizon_band(
        128,
        128,
        HorizonGlowFrame{true, {}, kHorizonGlowMaxExcessLuma + 1, .1, .2},
        HorizonRowStepMetrics{true, kHorizonRowStepMaxExcess + 1, kHorizonBrightBandMaxExcess + 1});
    ASSERT_TRUE(mixed.append(measured));
    for (const auto* id : {"predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"}) {
        EXPECT_EQ(FindCheck(mixed, id).at("status"), "fail") << id;
    }
}

TEST(CaptureVerdict, CoverageFlagsAreMutuallyExclusiveAndRefusalRetainsAcceptedFrames) {
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    ASSERT_TRUE(verdict.append(Frame(0, -21.3, 40)));
    auto frame = Frame(1, -21.0, 40);
    frame.horizon_band_unsupported = true;
    frame.horizon_band_unjudged = true;
    EXPECT_FALSE(verdict.append(frame));
    const auto result = verdict.evaluate();
    const auto report = Json::parse(result.json);
    EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
    EXPECT_NE(result.exit_code(), 0);
    EXPECT_EQ(report.at("frames"), 1);
    EXPECT_EQ(report.at("frame_records").size(), 1);
    EXPECT_EQ(report.at("frame_records").at(0).at("simulation_tick"), 0);
}

TEST(CaptureVerdict, UnsupportedBandAuditDimensionsAreUnmeasuredNotOmitted) {
    // The sky helpers cannot take this capture, so no band input exists for any frame.
    EXPECT_FALSE(SkyBandDimensionsSupported(5120, 1440));
    EXPECT_TRUE(SkyBandDimensionsSupported(kSkyBandMaxDimension, 1440));
    for (const double elevation : {-21.3, 10.0}) {
        CaptureVerdict verdict;
        auto frame = Frame(0, elevation, 40);
        frame.horizon_band_unsupported = true;
        ASSERT_TRUE(verdict.append(frame));
        for (const auto* id :
             {"predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"}) {
            const auto check = FindCheck(verdict, id);
            EXPECT_EQ(check.at("status"), "unmeasured") << id;
            EXPECT_TRUE(check.at("measured").is_null()) << id;
        }
        const auto result = verdict.evaluate();
        EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
        EXPECT_NE(result.exit_code(), 0);
        EXPECT_EQ(Json::parse(result.json).at("verdict"), "unmeasured");
    }
    // A supported capture with no band input still omits the checks.
    CaptureVerdict supported;
    ASSERT_TRUE(supported.append(Frame(0, -21.3, 40)));
    const auto supported_report = Json::parse(supported.evaluate().json);
    for (const auto& check : supported_report.at("checks")) {
        EXPECT_NE(check.at("id"), "predawn_glow");
        EXPECT_NE(check.at("id"), "night_horizon_row_step");
    }
    // Unaudited night frames never let a clean frame pass, and a measured excess still fails.
    CaptureVerdict mixed;
    auto clean = Frame(0, -21.3, 40);
    clean.horizon_glow = HorizonGlowFrame{true, {}, 1, .1, .2};
    clean.horizon_row_step_excess = 0.5;
    clean.horizon_bright_band_excess = 1;
    ASSERT_TRUE(mixed.append(clean));
    auto unaudited = Frame(1, -21.0, 40);
    unaudited.horizon_band_unsupported = true;
    ASSERT_TRUE(mixed.append(unaudited));
    for (const auto* id : {"predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"}) {
        EXPECT_EQ(FindCheck(mixed, id).at("status"), "unmeasured") << id;
    }
    clean.simulation_tick = 2;
    clean.horizon_bright_band_excess = kHorizonBrightBandMaxExcess + 1;
    ASSERT_TRUE(mixed.append(clean));
    EXPECT_EQ(FindCheck(mixed, "night_horizon_bright_band").at("status"), "fail");
}

// The release validator and time-lapse critique tests read the same fixture and must derive
// the same band checks from the serialized frame records.
TEST(CaptureVerdict, HorizonBandParityFixtureMatchesTheSerializedRecordsAndChecks) {
    const auto path = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                      "test/rendering/fixtures/horizon_band_parity.json";
    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.is_open());
    const auto fixture = Json::parse(input);
    const auto& cases = fixture.at("cases");
    ASSERT_GE(cases.size(), 16U);
    const std::array<const char*, 3> band_ids{
        "predawn_glow", "night_horizon_row_step", "night_horizon_bright_band"};
    for (const auto& scenario : cases) {
        SCOPED_TRACE(scenario.at("name").get<std::string>());
        CaptureVerdict verdict;
        std::uint64_t tick = 0;
        for (const auto& record : scenario.at("frames")) {
            auto frame = Frame(tick++, record.at("sun_elevation_degrees").get<double>(), 40);
            frame.horizon_band_unsupported = record.at("horizon_band_unsupported").get<bool>();
            frame.horizon_band_unjudged = record.at("horizon_band_unjudged").get<bool>();
            if (!record.at("horizon_glow").is_null()) {
                const auto& glow = record.at("horizon_glow");
                frame.horizon_glow =
                    HorizonGlowFrame{glow.at("judged").get<bool>(),
                                     {0.0, 0.0, 0.0},
                                     glow.at("excess_luma").get<double>(),
                                     glow.at("chroma_ratio").get<double>(),
                                     glow.at("peak_column_fraction").get<double>()};
            }
            if (!record.at("horizon_row_step_excess").is_null()) {
                frame.horizon_row_step_excess = record.at("horizon_row_step_excess").get<double>();
            }
            if (!record.at("horizon_bright_band_excess").is_null()) {
                frame.horizon_bright_band_excess =
                    record.at("horizon_bright_band_excess").get<double>();
            }
            ASSERT_TRUE(verdict.append(frame));
        }
        const auto report = Json::parse(verdict.evaluate().json);
        // Both flags are part of the serialized contract the consumers recompute from.
        std::size_t index = 0;
        for (const auto& record : scenario.at("frames")) {
            const auto& serialized = report.at("frame_records").at(index++);
            for (const auto* key : {"horizon_band_unsupported", "horizon_band_unjudged"}) {
                EXPECT_EQ(serialized.at(key), record.at(key));
            }
        }
        const auto& expected = scenario.at("expected_checks");
        for (const char* id : band_ids) {
            const Json* actual = nullptr;
            for (const auto& check : report.at("checks")) {
                if (check.at("id") == id) {
                    actual = &check;
                }
            }
            if (!expected.contains(id)) {
                EXPECT_EQ(actual, nullptr) << id;
                continue;
            }
            ASSERT_NE(actual, nullptr) << id;
            EXPECT_EQ(actual->at("status"), expected.at(id).at("status")) << id;
            if (expected.at(id).at("measured").is_null()) {
                EXPECT_TRUE(actual->at("measured").is_null()) << id;
            } else {
                EXPECT_DOUBLE_EQ(actual->at("measured").get<double>(),
                                 expected.at(id).at("measured").get<double>())
                    << id;
            }
        }
    }
}

TEST(CaptureVerdict, UnsupportedFrameCannotAlsoCarryBandMeasurements) {
    for (const int field : {0, 1, 2}) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -21.3, 40);
        frame.horizon_band_unsupported = true;
        if (field == 0) {
            frame.horizon_glow = HorizonGlowFrame{true, {}, 1, .1, .2};
        } else if (field == 1) {
            frame.horizon_row_step_excess = 0.5;
        } else {
            frame.horizon_bright_band_excess = 1;
        }
        EXPECT_FALSE(verdict.append(frame)) << field;
    }
}

TEST(CaptureVerdict, NewChecksAreAbsentForLegacyAndUnmeasuredOutsideNight) {
    CaptureVerdict legacy;
    ASSERT_TRUE(legacy.append(Frame(0, 0, 40)));
    const auto report = Json::parse(legacy.evaluate().json);
    ASSERT_EQ(report.at("checks").size(), 6);
    EXPECT_EQ(report.at("checks").at(0).at("id"), "twilight_cliff");
    EXPECT_EQ(report.at("checks").at(1).at("id"), "clear_moon_night_underexposed");
    EXPECT_EQ(report.at("checks").at(2).at("id"), "weather_churn");
    EXPECT_EQ(report.at("checks").at(3).at("id"), "frame_health");
    EXPECT_EQ(report.at("checks").at(4).at("id"), "edge_black_wedge");
    EXPECT_EQ(report.at("checks").at(5).at("id"), "bright_specks");
    for (const auto* key : {"sky_band_luma",
                            "horizon_glow",
                            "horizon_row_step_excess",
                            "horizon_bright_band_excess",
                            "water_mesh_horizon"}) {
        EXPECT_TRUE(report.at("frame_records").at(0).at(key).is_null());
    }
    CaptureVerdict daylight;
    auto frame = Frame(0, -18, 40);
    frame.horizon_glow = HorizonGlowFrame{true, {}, 10, .1, .2};
    frame.horizon_row_step_excess = 3;
    ASSERT_TRUE(daylight.append(frame));
    EXPECT_EQ(FindCheck(daylight, "predawn_glow").at("status"), "unmeasured");
    EXPECT_EQ(FindCheck(daylight, "night_horizon_row_step").at("status"), "unmeasured");
    CaptureVerdict unjudged;
    frame.sun_elevation_degrees = -22;
    frame.horizon_glow->judged = false;
    frame.horizon_row_step_excess.reset();
    ASSERT_TRUE(unjudged.append(frame));
    EXPECT_EQ(FindCheck(unjudged, "predawn_glow").at("status"), "unmeasured");
}
TEST(CaptureVerdict, MissingLayerDataDoesNotPublishPartialRatiosOrNightMinima) {
    CaptureVerdict verdict;
    auto upper = Frame(0, 2, 100);
    auto middle = Frame(1800, 0, 90);
    auto lower = Frame(3600, -5, 70);
    upper.sky_band_luma = lower.sky_band_luma = 80;
    ASSERT_TRUE(verdict.append(upper));
    ASSERT_TRUE(verdict.append(middle));
    ASSERT_TRUE(verdict.append(lower));
    const auto check = FindCheck(verdict, "twilight_cliff");
    EXPECT_TRUE(check.at("sky_band_ratio").is_null());
    EXPECT_TRUE(check.at("passages").at(0).at("sky_band_ratio").is_null());
    EXPECT_EQ(check.at("failed_layers"), Json::array());
    auto night = Frame(5400, -22, 40);
    night.sky_band_luma = 50;
    night.ground_band_luma = 30;
    ASSERT_TRUE(verdict.append(night));
    ASSERT_TRUE(verdict.append(Frame(7200, -23, 40)));
    const auto moon = FindCheck(verdict, "clear_moon_night_underexposed");
    EXPECT_TRUE(moon.at("sky_band_min_luma").is_null());
    EXPECT_TRUE(moon.at("ground_band_min_luma").is_null());
}

TEST(CaptureVerdict, InvalidNewMetricsLatchRefusalBeforeAppend) {
    for (int field = 0; field < 18; ++field) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -22, 40);
        const double invalid = std::numeric_limits<double>::quiet_NaN();
        frame.horizon_glow = HorizonGlowFrame{};
        switch (field) {
            case 0:
                frame.sky_band_luma = invalid;
                break;
            case 1:
                frame.sky_band_luma = 256;
                break;
            case 2:
                frame.horizon_glow->excess_rgb[0] = invalid;
                break;
            case 3:
                frame.horizon_glow->excess_luma = invalid;
                break;
            case 4:
                frame.horizon_glow->chroma_ratio = invalid;
                break;
            case 5:
                frame.horizon_glow->peak_column_fraction = 1.1;
                break;
            case 6:
                frame.horizon_row_step_excess = invalid;
                break;
            case 7:
                frame.horizon_bright_band_excess = invalid;
                break;
            case 8:
                frame.water_mesh_horizon = WaterMeshHorizonFrame{1, 2, 0, 2, 0};
                break;
            case 9:
                frame.water_mesh_horizon = WaterMeshHorizonFrame{0, 0, 3, 2, 0};
                break;
            case 10:
                frame.sky_band_luma = -1;
                break;
            case 11:
                frame.horizon_glow->chroma_ratio = -0.01;
                break;
            case 12:
                frame.horizon_glow->peak_column_fraction = invalid;
                break;
            case 13:
                frame.horizon_glow->peak_column_fraction = -0.01;
                break;
            case 14:
                frame.horizon_glow->excess_rgb[2] = std::numeric_limits<double>::infinity();
                break;
            case 15:
                frame.water_mesh_horizon = WaterMeshHorizonFrame{3, 0, 0, 2, 0};
                break;
            case 16:
                frame.horizon_row_step_excess = std::numeric_limits<double>::infinity();
                break;
            case 17:
                frame.horizon_bright_band_excess = -std::numeric_limits<double>::infinity();
                break;
        }
        EXPECT_FALSE(verdict.append(frame));
        EXPECT_FALSE(verdict.append(Frame(1, 0, 40)));
        const auto report = Json::parse(verdict.evaluate().json);
        EXPECT_EQ(report.at("frames"), 0);
        EXPECT_EQ(FindCheck(verdict, "run_complete").at("status"), "unmeasured");
    }
}

TEST(CaptureVerdict, GroundBandUsesBottomUpRowsAndRec709Weights) {
    for (const int height : {1, 2, 3, 7, 10}) {
        constexpr int width = 2;
        const int band_rows = std::max(1, static_cast<int>(0.40 * height));
        std::vector<unsigned char> pixels(static_cast<std::size_t>(width * height * 3), 200);
        for (int pixel = 0; pixel < width * band_rows; ++pixel) {
            const auto offset = static_cast<std::size_t>(pixel * 3);
            pixels[offset] = 10;
            pixels[offset + 1] = 20;
            pixels[offset + 2] = 30;
        }
        const auto health = AnalyzeFrameHealth(width, height, pixels);
        ASSERT_TRUE(health.ok);
        const double expected = (0.2126 * 10 + 0.7152 * 20 + 0.0722 * 30) / 255.0;
        EXPECT_NEAR(health.ground_band_mean_luminance, expected, 1e-12);
        if (height > 1) {
            EXPECT_GT(health.mean_luminance, health.ground_band_mean_luminance);
        }
        const auto json = Json::parse(FrameHealthToJson(health));
        EXPECT_DOUBLE_EQ(json.at("ground_band_mean_luminance").get<double>(),
                         health.ground_band_mean_luminance);
    }
}

TEST(CaptureVerdict, GroundBandCliffIsReportedWithoutGatingWholeFrame) {
    CaptureVerdict verdict;
    auto upper = Frame(0, 2, 100);
    upper.ground_band_luma = 100;
    auto lower = Frame(1800, -5, 60);
    lower.ground_band_luma = 20;
    ASSERT_TRUE(verdict.append(upper));
    ASSERT_TRUE(verdict.append(lower));
    const auto check = FindCheck(verdict, "twilight_cliff");
    EXPECT_EQ(check.at("status"), "pass");
    EXPECT_DOUBLE_EQ(check.at("measured").get<double>(), 0.6);
    EXPECT_DOUBLE_EQ(check.at("limit").get<double>(), 0.4);
    EXPECT_DOUBLE_EQ(check.at("ground_band_ratio").get<double>(), 0.2);
    EXPECT_EQ(check.at("ground_band_below_limit"), true);
    EXPECT_EQ(check.at("weather_eligible"), true);
    const auto report = Json::parse(verdict.evaluate().json);
    EXPECT_EQ(report.at("frame_records").at(0).at("ground_band_luma"), 100);
    EXPECT_EQ(check.at("passages").at(0).at("ground_band_ratio"), 0.2);

    CaptureVerdict zero;
    upper.ground_band_luma = 0;
    ASSERT_TRUE(zero.append(upper));
    ASSERT_TRUE(zero.append(lower));
    EXPECT_EQ(FindCheck(zero, "twilight_cliff").at("ground_band_ratio"), 0.0);
}

TEST(CaptureVerdict, MissingGroundBandIsNullAndInvalidValuesLatchRefusal) {
    CaptureVerdict missing;
    auto upper = Frame(0, 3, 100);
    upper.ground_band_luma = 80;
    ASSERT_TRUE(missing.append(upper));
    ASSERT_TRUE(missing.append(Frame(1800, 0, 80)));
    auto lower = Frame(3600, -6, 60);
    lower.ground_band_luma = 20;
    ASSERT_TRUE(missing.append(lower));
    const auto check = FindCheck(missing, "twilight_cliff");
    EXPECT_EQ(check.at("status"), "pass");
    EXPECT_TRUE(check.at("ground_band_ratio").is_null());
    EXPECT_TRUE(check.at("ground_band_below_limit").is_null());
    EXPECT_TRUE(check.at("passages").at(0).at("ground_band_ratio").is_null());
    const auto report = Json::parse(missing.evaluate().json);
    EXPECT_EQ(report.at("frame_records").at(0).at("ground_band_luma"), 80);
    EXPECT_TRUE(report.at("frame_records").at(1).at("ground_band_luma").is_null());
    for (const double invalid : {-1.0,
                                 256.0,
                                 std::numeric_limits<double>::infinity(),
                                 std::numeric_limits<double>::quiet_NaN()}) {
        CaptureVerdict refused;
        ASSERT_TRUE(refused.append(upper));
        lower.ground_band_luma = invalid;
        EXPECT_FALSE(refused.append(lower));
        EXPECT_FALSE(refused.append(Frame(5400, -7, 60)));
        EXPECT_EQ(Json::parse(refused.evaluate().json).at("frames"), 1);
        EXPECT_EQ(FindCheck(refused, "run_complete").at("status"), "unmeasured");
    }
}

TEST(CaptureVerdict, TwilightWeatherSpanBoundAndOutsideWindow) {
    for (const auto member :
         {&CaptureVerdictFrame::cloud_coverage, &CaptureVerdictFrame::weather_intensity}) {
        for (const double span : {0.20, 0.30}) {
            CaptureVerdict verdict;
            auto upper = Frame(0, 2, 100);
            auto lower = Frame(1800, -5, 20);
            upper.*member = 0.1;
            lower.*member = 0.1 + span;
            ASSERT_TRUE(verdict.append(upper));
            ASSERT_TRUE(verdict.append(lower));
            const auto check = FindCheck(verdict, "twilight_cliff");
            const bool eligible = span == 0.20;
            EXPECT_EQ(check.at("weather_eligible"), eligible);
            EXPECT_EQ(check.at("status"), eligible ? "fail" : "unmeasured");
            const auto& reason = check.at("passages").at(0).at("weather_ineligible_reason");
            if (eligible) {
                EXPECT_TRUE(reason.is_null());
            } else {
                EXPECT_TRUE(check.at("measured").is_null());
                EXPECT_NE(
                    reason.get<std::string>().find(member == &CaptureVerdictFrame::cloud_coverage
                                                       ? "cloud coverage change"
                                                       : "weather intensity change"),
                    std::string::npos);
                EXPECT_NE(check.at("detail").get<std::string>().find("weather eligibility"),
                          std::string::npos);
            }
        }
        for (const bool rising : {false, true}) {
            CaptureVerdict outside;
            for (std::size_t index = 0; index < 5; ++index) {
                constexpr std::array elevations{10.0, 6.0, 2.0, -5.0, -10.0};
                const auto position = rising ? 4 - index : index;
                auto frame = Frame(index * 1800, elevations[position], 80);
                frame.*member = position == 0 ? 0.5 : 0.1;
                ASSERT_TRUE(outside.append(frame));
            }
            EXPECT_EQ(FindCheck(outside, "twilight_cliff").at("weather_eligible"), true);
            EXPECT_EQ(FindCheck(outside, "twilight_cliff").at("status"), "pass");
        }
    }
    // Segment endpoints count even when the weather swing lies above +2.
    CaptureVerdict endpoints;
    auto endpoint = Frame(0, 4, 100);
    endpoint.cloud_coverage = 0.5;
    ASSERT_TRUE(endpoints.append(endpoint));
    ASSERT_TRUE(endpoints.append(Frame(1800, 0, 80)));
    ASSERT_TRUE(endpoints.append(Frame(3600, -6, 60)));
    EXPECT_EQ(FindCheck(endpoints, "twilight_cliff").at("weather_eligible"), false);
}

TEST(CaptureVerdict, WeatherPinPassageKeysAndInterpolatedWeather) {
    CaptureVerdict verdict;
    EXPECT_EQ(Json::parse(verdict.evaluate().json).at("weather_pin"), "none");
    auto empty = FindCheck(verdict, "twilight_cliff");
    EXPECT_EQ(empty.at("weather_pin"), "none");
    EXPECT_TRUE(empty.at("weather_eligible").is_null());
    EXPECT_TRUE(empty.at("ground_band_ratio").is_null());
    EXPECT_TRUE(empty.at("passages").empty());
    verdict.set_weather_pin(true);
    auto upper = Frame(0, 4, 100);
    auto lower = Frame(1800, -10, 60);
    upper.cloud_coverage = 0.2;
    lower.cloud_coverage = 0.4;
    lower.weather_intensity = 0.2;
    upper.ground_band_luma = 100;
    lower.ground_band_luma = 30;
    ASSERT_TRUE(verdict.append(upper));
    ASSERT_TRUE(verdict.append(lower));
    EXPECT_EQ(Json::parse(verdict.evaluate().json).at("weather_pin"), "clear");
    const auto check = FindCheck(verdict, "twilight_cliff");
    EXPECT_EQ(check.at("weather_pin"), "clear");
    const auto& passage = check.at("passages").at(0);
    EXPECT_EQ(passage.size(), 10);
    EXPECT_TRUE(passage.at("sky_band_ratio").is_null());
    EXPECT_EQ(passage.at("direction"), "setting");
    EXPECT_EQ(passage.at("first_frame"), 0);
    EXPECT_EQ(passage.at("last_frame"), 1);
    EXPECT_NEAR(passage.at("whole_frame_ratio").get<double>(),
                (100.0 - 40.0 * 9 / 14) / (100.0 - 40.0 / 7),
                1e-12);
    EXPECT_NEAR(passage.at("ground_band_ratio").get<double>(), 55.0 / 90.0, 1e-12);
    EXPECT_EQ(passage.at("weather_eligible"), true);
    EXPECT_TRUE(passage.at("weather_ineligible_reason").is_null());
    const auto& plus = passage.at("weather_plus2");
    const auto& minus = passage.at("weather_minus5");
    EXPECT_EQ(plus.size(), 4);
    EXPECT_EQ(minus.size(), 4);
    EXPECT_NEAR(plus.at("cloud_coverage").get<double>(), 0.2 + 0.2 / 7, 1e-12);
    EXPECT_NEAR(minus.at("cloud_coverage").get<double>(), 0.2 + 0.2 * 9 / 14, 1e-12);
    EXPECT_NEAR(plus.at("weather_intensity").get<double>(), 0.2 / 7, 1e-12);
    EXPECT_NEAR(minus.at("weather_intensity").get<double>(), 0.2 * 9 / 14, 1e-12);
    EXPECT_EQ(plus.at("storm_intensity"), 0.0);
    EXPECT_EQ(minus.at("storm_intensity"), 0.0);
    EXPECT_EQ(plus.at("rain_intensity"), 0.0);
    EXPECT_EQ(minus.at("rain_intensity"), 0.0);
    verdict.set_weather_pin(false);
    EXPECT_EQ(Json::parse(verdict.evaluate().json).at("weather_pin"), "none");
}

TEST(CaptureVerdict, MixedPassagesKeepEligibleMinimumAndExistingStatusPrecedence) {
    for (const double lower_luma : {20.0, 60.0}) {
        CaptureVerdict verdict;
        auto upper = Frame(0, 2, 100);
        upper.ground_band_luma = 100;
        auto lower = Frame(1800, -5, lower_luma);
        lower.ground_band_luma = 10;
        auto rainy = Frame(3600, 2, 100);
        rainy.rain_intensity = 0.1;
        ASSERT_TRUE(verdict.append(upper));
        ASSERT_TRUE(verdict.append(lower));
        ASSERT_TRUE(verdict.append(rainy));
        const auto check = FindCheck(verdict, "twilight_cliff");
        EXPECT_EQ(check.at("weather_eligible"), false);
        EXPECT_EQ(check.at("status"), lower_luma < 40 ? "fail" : "unmeasured");
        EXPECT_DOUBLE_EQ(check.at("measured").get<double>(), lower_luma / 100);
        EXPECT_EQ(check.at("ground_band_ratio"), 0.1);
        const auto& passages = check.at("passages");
        ASSERT_EQ(passages.size(), 2);
        EXPECT_EQ(passages.at(0).at("weather_eligible"), true);
        EXPECT_EQ(passages.at(1).at("weather_eligible"), false);
        EXPECT_EQ(passages.at(1).at("direction"), "rising");
        EXPECT_TRUE(passages.at(1).at("ground_band_ratio").is_null());
    }
}

TEST(CaptureVerdict, NativeTwilightBars) {
    for (const auto& pair : {std::array{125.3, 43.0}, std::array{97.7, 47.8}}) {
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(Frame(0, 2.0, pair[0])));
        ASSERT_TRUE(verdict.append(Frame(1800, -5.0, pair[1])));
        const auto check = FindCheck(verdict, "twilight_cliff");
        EXPECT_EQ(check.at("status"), pair[1] / pair[0] < 0.4 ? "fail" : "pass");
        EXPECT_DOUBLE_EQ(check.at("measured").get<double>(), pair[1] / pair[0]);
    }
}

TEST(CaptureVerdict, TwilightBoundEqualityAndAscendingPassage) {
    CaptureVerdict verdict;
    ASSERT_TRUE(verdict.append(Frame(0, -5, 40)));
    ASSERT_TRUE(verdict.append(Frame(1800, 2, 100)));
    EXPECT_EQ(FindCheck(verdict, "twilight_cliff").at("status"), "pass");
}

TEST(CaptureVerdict, TwilightInterpolatesAndSharesReversalTurningFrame) {
    CaptureVerdict verdict;
    ASSERT_TRUE(verdict.append(Frame(0, 3, 110)));
    ASSERT_TRUE(verdict.append(Frame(1800, -7, 60)));
    ASSERT_TRUE(verdict.append(Frame(3600, 3, 220)));
    const auto check = FindCheck(verdict, "twilight_cliff");
    EXPECT_EQ(check.at("status"), "pass");
    // Second passage: luma(-5)=92, luma(+2)=204. The first ratio is 70/105.
    EXPECT_NEAR(check.at("measured").get<double>(), 92.0 / 204.0, 1e-12);
}

TEST(CaptureVerdict, ReversalDoesNotMergeSeparatePartialPassages) {
    CaptureVerdict verdict;
    ASSERT_TRUE(verdict.append(Frame(0, 2, 100)));
    ASSERT_TRUE(verdict.append(Frame(1, 0, 80)));
    ASSERT_TRUE(verdict.append(Frame(2, 1, 90)));
    ASSERT_TRUE(verdict.append(Frame(3, -5, 50)));
    EXPECT_EQ(FindCheck(verdict, "twilight_cliff").at("status"), "unmeasured");
}

TEST(CaptureVerdict, EqualElevationsAddNoSlopeAndZeroDenominatorFails) {
    CaptureVerdict verdict;
    ASSERT_TRUE(verdict.append(Frame(0, 2, 0)));
    ASSERT_TRUE(verdict.append(Frame(1, 2, 0)));
    ASSERT_TRUE(verdict.append(Frame(2, -5, 20)));
    EXPECT_EQ(FindCheck(verdict, "twilight_cliff").at("status"), "fail");
    EXPECT_EQ(FindCheck(verdict, "twilight_cliff").at("measured"), 0.0);
}

TEST(CaptureVerdict, RepeatedElevationsUseFirstContainingSegment) {
    for (const bool rising : {true, false}) {
        CaptureVerdict verdict(CaptureVerdictMode::Timelapse);
        const auto elevations =
            rising ? std::array{-6.0, -5.0, -5.0, 2.0} : std::array{2.0, -5.0, -5.0, -6.0};
        const auto lumas =
            rising ? std::array{50.0, 20.0, 80.0, 100.0} : std::array{100.0, 80.0, 20.0, 50.0};
        constexpr std::array clouds{0.1, 0.2, 0.3, 0.4};
        for (std::size_t index = 0; index < elevations.size(); ++index) {
            auto frame = Frame(static_cast<std::uint64_t>(index), elevations[index], lumas[index]);
            frame.ground_band_luma = lumas[index] * 0.5;
            frame.cloud_coverage = clouds[index];
            frame.weather_intensity = clouds[index] * 0.5;
            ASSERT_TRUE(verdict.append(frame));
        }
        const auto check = FindCheck(verdict, "twilight_cliff");
        const auto& passages = check.at("passages");
        ASSERT_EQ(passages.size(), 1);
        const auto& passage = passages.at(0);
        // Rising first crosses -5 at frame 1: 20/100 = .2. Setting first
        // crosses both elevations on segment 0: 80/100 = .8, including ground.
        const double expected_ratio = rising ? 0.2 : 0.8;
        EXPECT_DOUBLE_EQ(passage.at("whole_frame_ratio").get<double>(), expected_ratio);
        EXPECT_DOUBLE_EQ(passage.at("ground_band_ratio").get<double>(), expected_ratio);
        EXPECT_EQ(passage.at("direction"), rising ? "rising" : "setting");
        const auto& minus = passage.at("weather_minus5");
        const auto& plus = passage.at("weather_plus2");
        EXPECT_DOUBLE_EQ(minus.at("cloud_coverage").get<double>(), 0.2);
        EXPECT_DOUBLE_EQ(plus.at("cloud_coverage").get<double>(), rising ? 0.4 : 0.1);
        EXPECT_DOUBLE_EQ(minus.at("weather_intensity").get<double>(), 0.1);
        EXPECT_DOUBLE_EQ(plus.at("weather_intensity").get<double>(), rising ? 0.2 : 0.05);
        for (const auto* weather : {&minus, &plus}) {
            EXPECT_DOUBLE_EQ(weather->at("storm_intensity").get<double>(), 0.0);
            EXPECT_DOUBLE_EQ(weather->at("rain_intensity").get<double>(), 0.0);
        }
        // Rising spans .1--.4 clouds and is ineligible; setting only .1--.2.
        EXPECT_EQ(passage.at("weather_eligible"), !rising);
        if (rising) {
            EXPECT_EQ(passage.at("weather_ineligible_reason"),
                      "cloud coverage change exceeds 0.20");
        } else {
            EXPECT_TRUE(passage.at("weather_ineligible_reason").is_null());
        }
    }
}

TEST(CaptureVerdict, WeatherAnywhereInPassageMakesTwilightUnmeasured) {
    for (int quantity = 0; quantity < 3; ++quantity) {
        CaptureVerdict verdict;
        auto weather = Frame(1, 0, 80);
        if (quantity == 0) {
            weather.cloud_coverage = 0.6;
        } else if (quantity == 1) {
            weather.storm_intensity = 0.01;
        } else {
            weather.rain_intensity = 0.01;
        }
        ASSERT_TRUE(verdict.append(Frame(0, 3, 100)));
        ASSERT_TRUE(verdict.append(weather));
        ASSERT_TRUE(verdict.append(Frame(2, -6, 10)));
        const auto check = FindCheck(verdict, "twilight_cliff");
        EXPECT_EQ(check.at("status"), "unmeasured");
        EXPECT_NE(check.at("detail").get<std::string>().find("weather eligibility"),
                  std::string::npos);
    }
}

TEST(CaptureVerdict, TwilightFailureWinsOverOtherIneligiblePassages) {
    CaptureVerdict verdict;
    auto weather = Frame(2, 2, 100);
    weather.rain_intensity = 1;
    ASSERT_TRUE(verdict.append(Frame(0, 2, 100)));
    ASSERT_TRUE(verdict.append(Frame(1, -5, 20)));
    ASSERT_TRUE(verdict.append(weather));
    EXPECT_EQ(FindCheck(verdict, "twilight_cliff").at("status"), "fail");
}

TEST(CaptureVerdict, ClearFullMoonNightBars) {
    for (const double luma : {0.0, 21.0, 35.0, 40.0}) {
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(Frame(0, -19, luma)));
        EXPECT_EQ(FindCheck(verdict, "clear_moon_night_underexposed").at("status"),
                  luma < 35 ? "fail" : "pass");
    }
}

TEST(CaptureVerdict, OriginalClearMoonCaptureStillFailsOnFrameLuma) {
    const auto path = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                      "test/rendering/fixtures/underexposed_moon.json";
    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.is_open());
    const auto fixture = Json::parse(input);
    CaptureVerdict verdict;
    for (const auto& record : fixture.at("frame_records")) {
        auto frame = Frame(record.at("simulation_tick").get<std::uint64_t>(),
                           record.at("sun_elevation_degrees").get<double>(),
                           record.at("mean_display_luma").get<double>());
        frame.moon_illumination = record.at("moon_illumination").get<double>();
        frame.cloud_coverage = record.at("cloud_coverage").get<double>();
        frame.storm_intensity = record.at("storm_intensity").get<double>();
        frame.rain_intensity = record.at("rain_intensity").get<double>();
        frame.sky_band_luma = record.at("sky_band_luma").get<double>();
        frame.ground_band_luma = record.at("ground_band_luma").get<double>();
        ASSERT_TRUE(verdict.append(frame));
    }
    const auto moon = FindCheck(verdict, "clear_moon_night_underexposed");
    EXPECT_EQ(moon.at("status"), "fail");
    for (const auto& [key, value] : fixture.at("expected").items()) {
        EXPECT_EQ(moon.at(key), value) << key;
    }
}

TEST(CaptureVerdict, MoonNightEligibilityBoundaries) {
    for (int quantity = 0; quantity < 5; ++quantity) {
        CaptureVerdict verdict;
        auto frame = Frame(0, -19, 21);
        if (quantity == 0) {
            frame.sun_elevation_degrees = -18;
        } else if (quantity == 1) {
            frame.moon_illumination = 0.89;
        } else if (quantity == 2) {
            frame.cloud_coverage = 0.6;
        } else if (quantity == 3) {
            frame.rain_intensity = 0.01;
        } else {
            frame.storm_intensity = 0.01;
        }
        ASSERT_TRUE(verdict.append(frame));
        EXPECT_EQ(FindCheck(verdict, "clear_moon_night_underexposed").at("status"), "unmeasured");
    }
    CaptureVerdict eligible;
    auto frame = Frame(0, -19, 40);
    frame.moon_illumination = 0.9;
    frame.cloud_coverage = 0.599;
    ASSERT_TRUE(eligible.append(frame));
    EXPECT_EQ(FindCheck(eligible, "clear_moon_night_underexposed").at("status"), "pass");
}

TEST(CaptureVerdict, ChurnNeedsP90AndThreeExceedancesForEachQuantity) {
    for (int quantity = 0; quantity < 4; ++quantity) {
        for (const int steps : {2, 3, 40}) {
            CaptureVerdict verdict;
            for (int index = 0; index <= steps; ++index) {
                auto frame = Frame(static_cast<std::uint64_t>(index) * 900, 0, 80);
                const double value = index % 2 == 0 || index > 3 ? 0.0 : 1.0;
                if (quantity == 0) {
                    frame.wind_strength = value;
                } else if (quantity == 1) {
                    frame.wind_direction_degrees = value * 100.0;
                } else if (quantity == 2) {
                    frame.cloud_coverage = value;
                } else {
                    frame.weather_intensity = value;
                }
                ASSERT_TRUE(verdict.append(frame));
            }
            EXPECT_EQ(FindCheck(verdict, "weather_churn").at("status"),
                      steps == 3 ? "fail" : "pass");
        }
    }
}

TEST(CaptureVerdict, ChurnDirectionWrapsAndBoundEqualityPasses) {
    CaptureVerdict verdict;
    for (std::uint64_t index = 0; index < 4; ++index) {
        auto frame = Frame(index * 1800, 0, 80);
        frame.wind_direction_degrees = index % 2 == 0 ? 359 : 1;
        frame.wind_strength = static_cast<double>(index % 2);
        frame.cloud_coverage = static_cast<double>(index % 2) * 0.5;
        frame.weather_intensity = static_cast<double>(index % 2);
        ASSERT_TRUE(verdict.append(frame));
    }
    const auto check = FindCheck(verdict, "weather_churn");
    EXPECT_EQ(check.at("status"), "pass");
    EXPECT_EQ(check.at("measured").at("wind_direction_degrees").at("p90"), 2.0);
}

TEST(CaptureVerdict, RefusesNonIncreasingTicksWithoutAppendingAndLatchesRefusal) {
    for (const std::uint64_t tick : {0ULL, 100ULL}) {
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(Frame(100, 0, 80)));
        EXPECT_FALSE(verdict.append(Frame(tick, 0, 80)));
        EXPECT_FALSE(verdict.append(Frame(200, 0, 80)));
        const auto result = verdict.evaluate();
        EXPECT_EQ(Json::parse(result.json).at("frames"), 1);
        EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
        EXPECT_EQ(FindCheck(verdict, "run_complete").at("status"), "unmeasured");
    }
}

TEST(CaptureVerdict, InvalidMetricsRefuseBeforeAccumulation) {
    for (int quantity = 0; quantity < 11; ++quantity) {
        CaptureVerdict verdict;
        auto frame = Frame(0, 0, 80);
        const std::array fields{&CaptureVerdictFrame::sun_elevation_degrees,
                                &CaptureVerdictFrame::moon_illumination,
                                &CaptureVerdictFrame::cloud_coverage,
                                &CaptureVerdictFrame::storm_intensity,
                                &CaptureVerdictFrame::rain_intensity,
                                &CaptureVerdictFrame::wind_strength,
                                &CaptureVerdictFrame::wind_direction_degrees,
                                &CaptureVerdictFrame::weather_intensity,
                                &CaptureVerdictFrame::mean_display_luma};
        if (quantity < 9) {
            frame.*fields[static_cast<std::size_t>(quantity)] =
                std::numeric_limits<double>::quiet_NaN();
        } else if (quantity == 9) {
            frame.mean_display_luma = 256;
        } else {
            frame.frame_health.reason.assign(513, 'x');
        }
        EXPECT_FALSE(verdict.append(frame));
        const auto result = verdict.evaluate();
        const auto report = Json::parse(result.json);
        EXPECT_EQ(report.at("frames"), 0);
        EXPECT_TRUE(report.at("frame_records").empty());
        EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
    }
}

TEST(CaptureVerdict, FrameLimitAndIncompleteRunAreUnmeasured) {
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    for (std::size_t index = 0; index < CaptureVerdict::kMaxFrames; ++index) {
        ASSERT_TRUE(verdict.append(Frame(0, 0, 80)));
    }
    const auto complete = verdict.evaluate();
    EXPECT_EQ(complete.status, CaptureVerdictStatus::Pass);
    const auto report = Json::parse(complete.json);
    EXPECT_EQ(report.at("frame_records").size(), CaptureVerdict::kMaxFrames);
    EXPECT_EQ(report.at("frames"), report.at("frame_records").size());
    // The 10,000-frame fixture keeps the compact scalar records below 4 MB, the additive
    // edge-black and speck detector records below a separate 4 MB, and the six band fields
    // (five null and the unsupported flag here) below a third 1.75 MB. The unjudged flag has
    // its own exact encoded budget below. The document stays below 9.75 MB.
    // The total also stays within the critique reader and release validator byte limit.
    EXPECT_LT(complete.json.size(), 9'750'000U);
    auto legacy = report;
    Json detectors = Json::array();
    Json bands = Json::array();
    Json coverage = Json::array();
    for (auto& record : legacy.at("frame_records")) {
        Json detector = Json::object();
        for (const auto* key :
             {"analysis_width", "analysis_height", "edge_black", "bright_specks"}) {
            detector[key] = record.at(key);
            record.erase(key);
        }
        auto& flags = record.at("frame_health_flags");
        for (const auto* key : {"likely_edge_black_wedge", "likely_bright_specks"}) {
            detector[key] = flags.at(key);
            flags.erase(key);
        }
        // Keep the existing 4 MB budget for legacy scalar records; the band fields are
        // five required null fields and the unsupported flag per legacy frame with their own
        // budget. Account for the new unjudged flag separately without changing those bounds.
        EXPECT_FALSE(record.at("horizon_band_unjudged").get<bool>());
        coverage.push_back({{"horizon_band_unjudged", record.at("horizon_band_unjudged")}});
        EXPECT_EQ(record.erase("horizon_band_unjudged"), 1);
        Json band = Json::object();
        EXPECT_FALSE(record.at("horizon_band_unsupported").get<bool>());
        band["horizon_band_unsupported"] = record.at("horizon_band_unsupported");
        EXPECT_EQ(record.erase("horizon_band_unsupported"), 1);
        for (const auto* key : {"sky_band_luma",
                                "horizon_glow",
                                "horizon_row_step_excess",
                                "horizon_bright_band_excess",
                                "water_mesh_horizon"}) {
            EXPECT_TRUE(record.at(key).is_null());
            band[key] = record.at(key);
            EXPECT_EQ(record.erase(key), 1);
        }
        detectors.push_back(std::move(detector));
        bands.push_back(std::move(band));
    }
    EXPECT_LT(legacy.dump().size(), 4'000'000U);
    EXPECT_LT(detectors.dump().size(), 4'000'000U);
    EXPECT_LT(bands.dump().size(), 1'750'000U);
    const Json empty_coverage{{"horizon_band_unjudged", false}};
    EXPECT_EQ(coverage.dump().size(),
              1 + CaptureVerdict::kMaxFrames * (empty_coverage.dump().size() + 1));
    EXPECT_LE(complete.json.size(), kPythonVerdictByteLimit);
    EXPECT_FALSE(verdict.append(Frame(0, 0, 80)));
    EXPECT_EQ(Json::parse(verdict.evaluate().json).at("frames"), 10000);
    EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Unmeasured);
    CaptureVerdict incomplete(CaptureVerdictMode::Survey);
    ASSERT_TRUE(incomplete.append(Frame(0, 0, 80)));
    incomplete.mark_unmeasured("capture incomplete");
    EXPECT_EQ(incomplete.evaluate().exit_code(), 3);
    CaptureVerdict empty_reason(CaptureVerdictMode::Survey);
    ASSERT_TRUE(empty_reason.append(Frame(0, 0, 80)));
    empty_reason.mark_unmeasured("");
    EXPECT_EQ(empty_reason.evaluate().exit_code(), 3);
    EXPECT_FALSE(empty_reason.append(Frame(0, 0, 80)));
}

TEST(CaptureVerdict, MaximumEncodedTimelapseFitsPythonVerdictByteLimit) {
    CaptureVerdict verdict(CaptureVerdictMode::Timelapse);
    // Positive unit/luma fields cannot use the 24-byte signed double extreme;
    // spanning elevations cannot also be tiny exponent values. Shared extrema
    // and zero churn rates shorten output, so the analytic bound is conservative.
    constexpr double value = 1.2345678901234567e-300;
    const std::string reason(512, '\x01');
    for (std::size_t index = 0; index < CaptureVerdict::kMaxFrames; ++index) {
        auto frame = Frame(std::numeric_limits<std::uint64_t>::max() -
                               static_cast<std::uint64_t>(CaptureVerdict::kMaxFrames) +
                               static_cast<std::uint64_t>(index),
                           index % 2 == 0 ? -6.123456789012345 : 2.123456789012345,
                           value);
        frame.moon_illumination = value;
        frame.cloud_coverage = value;
        frame.storm_intensity = value;
        frame.rain_intensity = value;
        frame.wind_strength = value;
        frame.wind_direction_degrees = -value;
        frame.weather_intensity = value;
        frame.ground_band_luma = value;
        frame.sky_band_luma = value;
        frame.horizon_glow = HorizonGlowFrame{true, {-value, -value, -value}, -value, value, value};
        frame.horizon_row_step_excess = -value;
        frame.horizon_bright_band_excess = -value;
        constexpr auto count = std::numeric_limits<std::uint64_t>::max();
        frame.water_mesh_horizon = WaterMeshHorizonFrame{count, count, count, count, count};
        frame.frame_health.reason = reason;
        frame.frame_health.anomalous = true;
        auto& defects = frame.defects;
        defects.analysis_width = std::numeric_limits<int>::max();
        defects.analysis_height = std::numeric_limits<int>::max();
        const auto pixels = static_cast<std::uint64_t>(defects.analysis_width) *
                            static_cast<std::uint64_t>(defects.analysis_height);
        defects.edge_black = {.pixels = 98'765'432'109'876,
                              .fraction = 98'765'432'109'876.0 / static_cast<double>(pixels),
                              .x0 = 1'000'000'000,
                              .y0 = 1'000'000'000,
                              .x1 = defects.analysis_width - 1,
                              .y1 = defects.analysis_height - 1,
                              .ring_luma = 0.12345678901234568,
                              .left = false,
                              .right = true,
                              .top = false,
                              .bottom = true};
        defects.bright_speck_count = 1'234'567'890'123'456'789;
        defects.bright_speck_per_megapixel =
            static_cast<double>(defects.bright_speck_count) * 1e6 / static_cast<double>(pixels);
        defects.brightest_speck_luma = 0.9876543210987654;
        frame.precipitation_particles = std::numeric_limits<std::uint64_t>::max();
        ASSERT_TRUE(verdict.append(frame));
    }
    verdict.set_weather_pin(true);
    verdict.mark_unmeasured(reason);
    const auto result = verdict.evaluate();
    EXPECT_LE(result.json.size(), kPythonVerdictProducerBytes);
    EXPECT_LE(result.json.size(), kPythonVerdictByteLimit);
    EXPECT_GE(result.json.size(), kPythonVerdictByteLimit / 2);
    const auto report = Json::parse(result.json);
    EXPECT_EQ(report.at("frames"), CaptureVerdict::kMaxFrames);
    EXPECT_EQ(report.at("frame_records").size(), CaptureVerdict::kMaxFrames);
    EXPECT_EQ(report.at("checks").at(0).at("passages").size(), CaptureVerdict::kMaxFrames - 1);
    EXPECT_EQ(report.at("checks").back().at("id"), "run_complete");
}

TEST(CaptureVerdict, EveryFrameFieldRoundTripsInCaptureOrderForBothModes) {
    for (const auto mode : {CaptureVerdictMode::Timelapse, CaptureVerdictMode::Survey}) {
        CaptureVerdict verdict(mode);
        std::array<CaptureVerdictFrame, 3> frames;
        for (std::size_t index = 0; index < frames.size(); ++index) {
            const double value = static_cast<double>(index + 1) / 8.0;
            frames[index] = {
                .simulation_tick = mode == CaptureVerdictMode::Survey ? 42 : 1800 * index,
                .sun_elevation_degrees = -30.0 + static_cast<double>(index),
                .moon_illumination = value,
                .cloud_coverage = value + 0.125,
                .storm_intensity = value + 0.25,
                .rain_intensity = value + 0.375,
                .wind_strength = value + 0.5,
                .wind_direction_degrees = -180.0 + static_cast<double>(index),
                .weather_intensity = value + 0.625,
                .mean_display_luma = 80.0 + static_cast<double>(index),
                .frame_health = {.likely_black_frame = index == 0,
                                 .likely_unlit = index == 1,
                                 .likely_blown = index == 2,
                                 .anomalous = true,
                                 .reason = "health \"" + std::to_string(index) + "\"\n"}};
            frames[index].horizon_band_unjudged = index == 1;
            ASSERT_TRUE(verdict.append(frames[index]));
        }
        const auto result = verdict.evaluate();
        const auto report = Json::parse(result.json);
        const auto& records = report.at("frame_records");
        ASSERT_EQ(records.size(), frames.size());
        EXPECT_EQ(report.at("frames"), records.size());
        EXPECT_LT(result.json.find("\"frames\":"), result.json.find("\"frame_records\":"));
        for (std::size_t index = 0; index < frames.size(); ++index) {
            const auto& frame = frames[index];
            const auto& record = records.at(index);
            EXPECT_EQ(record.size(), 24); // Optional fields remain present when unmeasured.
            EXPECT_FALSE(record.at("horizon_band_unsupported").get<bool>());
            EXPECT_EQ(record.at("horizon_band_unjudged").get<bool>(), frame.horizon_band_unjudged);
            EXPECT_TRUE(record.at("ground_band_luma").is_null());
            EXPECT_TRUE(record.at("sky_band_luma").is_null());
            EXPECT_TRUE(record.at("horizon_glow").is_null());
            EXPECT_TRUE(record.at("horizon_row_step_excess").is_null());
            EXPECT_TRUE(record.at("horizon_bright_band_excess").is_null());
            EXPECT_TRUE(record.at("water_mesh_horizon").is_null());
            EXPECT_EQ(record.at("simulation_tick").get<std::uint64_t>(), frame.simulation_tick);
            EXPECT_DOUBLE_EQ(record.at("sun_elevation_degrees").get<double>(),
                             frame.sun_elevation_degrees);
            EXPECT_DOUBLE_EQ(record.at("moon_illumination").get<double>(), frame.moon_illumination);
            EXPECT_DOUBLE_EQ(record.at("cloud_coverage").get<double>(), frame.cloud_coverage);
            EXPECT_DOUBLE_EQ(record.at("storm_intensity").get<double>(), frame.storm_intensity);
            EXPECT_DOUBLE_EQ(record.at("rain_intensity").get<double>(), frame.rain_intensity);
            EXPECT_DOUBLE_EQ(record.at("wind_strength").get<double>(), frame.wind_strength);
            EXPECT_DOUBLE_EQ(record.at("wind_direction_degrees").get<double>(),
                             frame.wind_direction_degrees);
            EXPECT_DOUBLE_EQ(record.at("weather_intensity").get<double>(), frame.weather_intensity);
            EXPECT_DOUBLE_EQ(record.at("mean_display_luma").get<double>(), frame.mean_display_luma);
            EXPECT_EQ(record.at("frame_health").get<std::string>(), frame.frame_health.reason);
            const auto& flags = record.at("frame_health_flags");
            ASSERT_TRUE(flags.is_object());
            EXPECT_EQ(flags.size(), 6);
            EXPECT_EQ(flags.at("anomalous"), frame.frame_health.anomalous);
            EXPECT_EQ(flags.at("likely_black_frame"), frame.frame_health.likely_black_frame);
            EXPECT_EQ(flags.at("likely_unlit"), frame.frame_health.likely_unlit);
            EXPECT_EQ(flags.at("likely_blown"), frame.frame_health.likely_blown);
        }
    }
}

TEST(CaptureVerdict, FrameRecordsCarryEveryVerdictFlagNextToReason) {
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    auto black_frame = Frame(0, 20, 0);
    black_frame.frame_health = {.likely_black_frame = true,
                                .likely_unlit = false,
                                .likely_blown = false,
                                .anomalous = true,
                                .reason = "black \"buffer\"\n"};
    auto clean_frame = Frame(1, 20, 80);
    clean_frame.frame_health.reason = "healthy frame";
    ASSERT_TRUE(verdict.append(black_frame));
    ASSERT_TRUE(verdict.append(clean_frame));

    const auto report = nlohmann::ordered_json::parse(verdict.evaluate().json);
    const auto& records = report.at("frame_records");
    ASSERT_EQ(records.size(), 2);
    for (std::size_t index = 0; index < records.size(); ++index) {
        const auto& record = records.at(index);
        EXPECT_EQ(record.at("frame_health").get<std::string>(),
                  index == 0 ? black_frame.frame_health.reason : clean_frame.frame_health.reason);
        const auto& flags = record.at("frame_health_flags");
        ASSERT_TRUE(flags.is_object());
        EXPECT_EQ(flags.size(), 6);
        EXPECT_EQ(flags.at("anomalous"), index == 0);
        EXPECT_EQ(flags.at("likely_black_frame"), index == 0);
        EXPECT_EQ(flags.at("likely_unlit"), false);
        EXPECT_EQ(flags.at("likely_blown"), false);
        EXPECT_EQ(std::next(record.find("frame_health")), record.find("frame_health_flags"));
    }
}

TEST(CaptureVerdict, NonfiniteFrameRetainsOnlyPreviouslyAcceptedRecords) {
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    ASSERT_TRUE(verdict.append(Frame(0, 20, 80)));
    auto invalid = Frame(1, 30, 90);
    invalid.rain_intensity = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(verdict.append(invalid));
    EXPECT_FALSE(verdict.append(Frame(2, 40, 100)));
    const auto result = verdict.evaluate();
    const auto report = Json::parse(result.json);
    EXPECT_EQ(result.status, CaptureVerdictStatus::Unmeasured);
    ASSERT_EQ(report.at("frame_records").size(), 1);
    EXPECT_EQ(report.at("frames"), 1);
    EXPECT_EQ(report.at("frame_records").at(0).at("sun_elevation_degrees"), 20.0);
}

TEST(CaptureVerdict, IncompleteRunHasNoRecordsAndNamesTheReason) {
    for (const auto mode : {CaptureVerdictMode::Timelapse, CaptureVerdictMode::Survey}) {
        for (const auto reason : {std::string_view("run did not complete"),
                                  std::string_view("startup \"failure\"\n"),
                                  std::string_view()}) {
            const auto report = Json::parse(CaptureVerdict::IncompleteRunJson(mode, reason));
            EXPECT_EQ(report.at("verdict"), "unmeasured");
            EXPECT_EQ(report.at("frames"), 0);
            EXPECT_TRUE(report.at("frame_records").empty());
            const auto& check = report.at("checks").back();
            EXPECT_EQ(check.at("id"), "run_complete");
            EXPECT_EQ(check.at("status"), "unmeasured");
            EXPECT_EQ(check.at("detail").get<std::string>(),
                      reason.empty() ? "capture metrics unavailable" : reason);
        }
    }
}

TEST(CaptureVerdict, RenderedWeatherDiscardsStaleFieldsForEveryLegacyTypeAndZeroIntensity) {
    WeatherRenderState cached;
    cached.rain_intensity = 0.8f;
    cached.storm_intensity = 0.9f;
    cached.wind_strength = 0.7f;
    cached.wind_direction = glm::vec3(0.0f, 0.0f, 1.0f);
    for (const auto type : {WeatherType::None,
                            WeatherType::Rain,
                            WeatherType::Snow,
                            WeatherType::Fog,
                            WeatherType::Storm}) {
        for (const float intensity : {0.0f, 0.5f}) {
            auto frame = Frame(0, 20, 80);
            frame.set_rendered_weather(cached, type, intensity, 0);
            CaptureVerdict verdict(CaptureVerdictMode::Survey);
            ASSERT_TRUE(verdict.append(frame));
            const auto record = Json::parse(verdict.evaluate().json).at("frame_records").at(0);
            EXPECT_EQ(record.at("rain_intensity"),
                      type == WeatherType::Rain || type == WeatherType::Storm ? intensity : 0.0f);
            EXPECT_EQ(record.at("storm_intensity"), type == WeatherType::Storm ? intensity : 0.0f);
            EXPECT_EQ(record.at("wind_strength"), static_cast<double>(0.3f * intensity));
            EXPECT_EQ(record.at("wind_direction_degrees"), 0.0);
            EXPECT_EQ(record.at("weather_intensity"), intensity);
        }
    }
}

TEST(CaptureVerdict, RenderedWeatherKeepsDrivenStateAndRecordsDirectionInDegrees) {
    WeatherRenderState weather;
    weather.driven = true;
    weather.rain_intensity = 0.25f;
    weather.storm_intensity = 0.5f;
    weather.wind_strength = 0.75f;
    weather.wind_direction = glm::vec3(0.0f, 0.0f, -1.0f);
    auto frame = Frame(0, 20, 80);
    frame.set_rendered_weather(weather, WeatherType::None, 0.0f, 0);
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    ASSERT_TRUE(verdict.append(frame));
    const auto record = Json::parse(verdict.evaluate().json).at("frame_records").at(0);
    EXPECT_EQ(record.at("rain_intensity"), 0.25);
    EXPECT_EQ(record.at("storm_intensity"), 0.5);
    EXPECT_EQ(record.at("wind_strength"), 0.75);
    EXPECT_NEAR(record.at("wind_direction_degrees").get<double>(), -90.0, 0.0001);
    EXPECT_EQ(record.at("weather_intensity"), 0.0);
}

TEST(CaptureVerdict, BrightSpecksWaitForRenderedPrecipitationToDrain) {
    auto frame = Frame(0, 20, 80);
    frame.defects = {.analysis_width = 100,
                     .analysis_height = 100,
                     .edge_black = {},
                     .bright_speck_count = 1,
                     .bright_speck_per_megapixel = 100.0,
                     .brightest_speck_luma = 1.0};
    frame.precipitation_particles = 1;
    EXPECT_FALSE(frame.bright_specks_evaluated());
    EXPECT_FALSE(frame.likely_bright_specks());
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    ASSERT_TRUE(verdict.append(frame));
    EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Unmeasured);
    const auto check = FindCheck(verdict, "bright_specks");
    EXPECT_EQ(check.at("status"), "unmeasured");
    EXPECT_EQ(check.at("detail"), "no dry frames evaluated");
    EXPECT_TRUE(check.at("measured").is_null());
    const auto record = Json::parse(verdict.evaluate().json).at("frame_records").at(0);
    EXPECT_EQ(record.at("bright_specks").at("precipitation_particles"), 1);
    EXPECT_FALSE(record.at("bright_specks").at("evaluated"));
    EXPECT_FALSE(record.at("frame_health_flags").at("likely_bright_specks"));

    frame.simulation_tick = 1;
    frame.precipitation_particles = 0;
    EXPECT_TRUE(frame.bright_specks_evaluated());
    EXPECT_TRUE(frame.likely_bright_specks());
    ASSERT_TRUE(verdict.append(frame));
    EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Fail);
    const auto drained = FindCheck(verdict, "bright_specks");
    EXPECT_EQ(drained.at("status"), "fail");
    EXPECT_EQ(drained.at("measured"), 1);
    EXPECT_EQ(drained.at("detail").get<std::string>().find("first flagged frame index 1:"), 0);
    const auto drained_record = Json::parse(verdict.evaluate().json).at("frame_records").at(1);
    EXPECT_EQ(drained_record.at("bright_specks").at("precipitation_particles"), 0);
    EXPECT_TRUE(drained_record.at("bright_specks").at("evaluated"));
    EXPECT_TRUE(drained_record.at("frame_health_flags").at("likely_bright_specks"));
}

TEST(CaptureVerdict, ZeroAreaAnalysisNeverCountsAsMeasuredDefectChecks) {
    // A 1x1600 frame downsamples to an empty analysis image: nothing was scanned for defects.
    const auto narrow = AnalyzeFrameHealth(1, 1600, std::vector<unsigned char>(4800, 100));
    ASSERT_TRUE(narrow.ok);
    ASSERT_EQ(narrow.defects.analysis_width, 0);
    ASSERT_EQ(narrow.defects.analysis_height, 0);
    auto empty_frame = Frame(0, 20, 100);
    empty_frame.defects = narrow.defects;
    EXPECT_FALSE(empty_frame.bright_specks_evaluated());
    EXPECT_FALSE(empty_frame.likely_bright_specks());
    EXPECT_FALSE(empty_frame.defects.likely_edge_black_wedge());

    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    ASSERT_TRUE(verdict.append(empty_frame));
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        const auto check = FindCheck(verdict, id);
        EXPECT_EQ(check.at("status"), "unmeasured") << id;
        EXPECT_TRUE(check.at("measured").is_null()) << id;
    }
    EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Unmeasured);
    const auto record = Json::parse(verdict.evaluate().json).at("frame_records").at(0);
    EXPECT_EQ(record.at("analysis_width"), 0);
    EXPECT_EQ(record.at("analysis_height"), 0);
    EXPECT_FALSE(record.at("bright_specks").at("evaluated"));
    EXPECT_FALSE(record.at("frame_health_flags").at("likely_bright_specks"));
    EXPECT_FALSE(record.at("frame_health_flags").at("likely_edge_black_wedge"));

    // Zero-area frames add nothing to a measured count, so a flagged scanned frame still fails
    // bright_specks, while edge_black_wedge cannot pass with an unscanned frame in the capture.
    auto flagged = Frame(1, 20, 100);
    flagged.defects = {.analysis_width = 1000,
                       .analysis_height = 1000,
                       .edge_black = {},
                       .bright_speck_count = 9,
                       .bright_speck_per_megapixel = 9.0,
                       .brightest_speck_luma = 1.0};
    ASSERT_TRUE(verdict.append(flagged));
    const auto specks = FindCheck(verdict, "bright_specks");
    EXPECT_EQ(specks.at("status"), "fail");
    EXPECT_EQ(specks.at("measured"), 1);
    EXPECT_EQ(specks.at("detail").get<std::string>().find("first flagged frame index 1:"), 0);
    const auto wedge = FindCheck(verdict, "edge_black_wedge");
    EXPECT_EQ(wedge.at("status"), "unmeasured");
    EXPECT_TRUE(wedge.at("measured").is_null());
    EXPECT_EQ(wedge.at("detail"), "incomplete coverage: 1 of 2 applicable frames unsampled");
}

CaptureVerdictFrame DefectFrame() {
    auto frame = Frame(0, 20, 100);
    frame.defects = {.analysis_width = 1000,
                     .analysis_height = 1000,
                     .edge_black = {.pixels = 200,
                                    .fraction = 0.0002,
                                    .x0 = 980,
                                    .y0 = 490,
                                    .x1 = 999,
                                    .y1 = 509,
                                    .ring_luma = 0.25,
                                    .left = false,
                                    .right = true,
                                    .top = false,
                                    .bottom = false},
                     .bright_speck_count = 9,
                     .bright_speck_per_megapixel = 9.0,
                     .brightest_speck_luma = 1.0};
    return frame;
}

TEST(CaptureVerdict, PartlyScannedDefectChecksAreUnmeasuredNotPassing) {
    const auto unscanned = [](double rain, std::uint64_t particles) {
        auto frame = Frame(0, 20, 100);
        frame.defects = {};
        frame.rain_intensity = rain;
        frame.precipitation_particles = particles;
        return frame;
    };
    const auto next = [](CaptureVerdictFrame frame, std::uint64_t tick) {
        frame.simulation_tick = tick;
        return frame;
    };
    // One scanned clean frame and one frame with no analysis image: not fully audited.
    CaptureVerdict mixed(CaptureVerdictMode::Survey);
    ASSERT_TRUE(mixed.append(Frame(0, 20, 100)));
    ASSERT_TRUE(mixed.append(next(unscanned(0.0, 0), 1)));
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        const auto check = FindCheck(mixed, id);
        EXPECT_EQ(check.at("status"), "unmeasured") << id;
        EXPECT_TRUE(check.at("measured").is_null()) << id;
        EXPECT_EQ(check.at("detail"), "incomplete coverage: 1 of 2 applicable frames unsampled")
            << id;
    }
    EXPECT_EQ(mixed.evaluate().status, CaptureVerdictStatus::Unmeasured);
    // A scanned flagged frame still fails alongside the unscanned one.
    ASSERT_TRUE(mixed.append(next(DefectFrame(), 2)));
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        EXPECT_EQ(FindCheck(mixed, id).at("status"), "fail") << id;
    }
    // Precipitating frames are not speck candidates, so skipping their scan keeps bright_specks
    // measured; edge_black_wedge still applies to every frame.
    for (const auto& skipped : {unscanned(0.5, 0), unscanned(0.0, 3)}) {
        CaptureVerdict wet(CaptureVerdictMode::Survey);
        ASSERT_TRUE(wet.append(Frame(0, 20, 100)));
        ASSERT_TRUE(wet.append(next(skipped, 1)));
        EXPECT_EQ(FindCheck(wet, "bright_specks").at("status"), "pass");
        EXPECT_EQ(FindCheck(wet, "bright_specks").at("measured"), 0);
        EXPECT_EQ(FindCheck(wet, "edge_black_wedge").at("status"), "unmeasured");
    }
}

TEST(CaptureVerdict, PartlySampledNightBandChecksAreUnmeasuredNotPassing) {
    const auto sampled = [](std::uint64_t tick) {
        auto frame = Frame(tick, -21.0 - static_cast<double>(tick), 40);
        frame.horizon_glow = HorizonGlowFrame{true, {1, 1, 1}, 1.0, 0.0, 0.25};
        frame.horizon_row_step_excess = 0.25;
        frame.water_mesh_horizon = WaterMeshHorizonFrame{0, 0, 0, 8, 0};
        return frame;
    };
    const auto status = [](const CaptureVerdict& verdict, std::string_view id) {
        return FindCheck(verdict, id).at("status").get<std::string>();
    };
    const std::array<const char*, 4> ids{
        "predawn_glow", "night_horizon_row_step", "water_above_horizon", "water_near_vertical"};
    CaptureVerdict complete;
    for (std::uint64_t tick = 0; tick < 3; ++tick) {
        ASSERT_TRUE(complete.append(sampled(tick)));
    }
    for (const auto* id : ids) {
        EXPECT_EQ(status(complete, id), "pass") << id;
    }
    // A daytime frame owes no glow or row-step sample, but still owes a water sample.
    auto day = sampled(3);
    day.sun_elevation_degrees = 30.0;
    day.horizon_glow.reset();
    day.horizon_row_step_excess.reset();
    ASSERT_TRUE(complete.append(day));
    EXPECT_EQ(status(complete, "predawn_glow"), "pass");
    EXPECT_EQ(status(complete, "night_horizon_row_step"), "pass");

    enum class Gap {
        AbsentGlow,
        UnjudgedGlow,
        AbsentStep,
        AbsentWater
    };
    for (const auto gap : {Gap::AbsentGlow, Gap::UnjudgedGlow, Gap::AbsentStep, Gap::AbsentWater}) {
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(sampled(0)));
        auto hole = sampled(1);
        switch (gap) {
            case Gap::AbsentGlow:
                hole.horizon_glow.reset();
                break;
            case Gap::UnjudgedGlow:
                hole.horizon_glow->judged = false;
                break;
            case Gap::AbsentStep:
                hole.horizon_row_step_excess.reset();
                break;
            case Gap::AbsentWater:
                hole.water_mesh_horizon.reset();
                break;
        }
        ASSERT_TRUE(verdict.append(hole));
        ASSERT_TRUE(verdict.append(sampled(2)));
        for (const auto* id : ids) {
            const auto check = FindCheck(verdict, id);
            bool affected = false;
            if (gap == Gap::AbsentGlow || gap == Gap::UnjudgedGlow) {
                affected = id == ids[0];
            } else if (gap == Gap::AbsentStep) {
                affected = id == ids[1];
            } else {
                affected = id == ids[2] || id == ids[3];
            }
            EXPECT_EQ(check.at("status"), affected ? "unmeasured" : "pass")
                << id << " gap " << static_cast<int>(gap);
            EXPECT_EQ(check.at("measured").is_null(), affected) << id;
        }
        EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Unmeasured);
    }

    // A measured excess in one frame still fails even when another frame was not sampled.
    CaptureVerdict failing;
    auto bad = sampled(0);
    bad.horizon_glow->excess_luma = 3.0;
    bad.horizon_row_step_excess = 1.5;
    bad.water_mesh_horizon = WaterMeshHorizonFrame{4, 4, 4, 8, 0};
    ASSERT_TRUE(failing.append(bad));
    auto bare = Frame(1, -22.0, 40);
    ASSERT_TRUE(failing.append(bare));
    for (const auto* id : ids) {
        EXPECT_EQ(status(failing, id), "fail") << id;
    }
    EXPECT_EQ(failing.evaluate().status, CaptureVerdictStatus::Fail);
}

TEST(CaptureVerdict, RenderedWeatherStoresParticleCountForDrivenAndLegacyDryStates) {
    for (const bool driven : {false, true}) {
        WeatherRenderState weather;
        weather.driven = driven;
        auto frame = Frame(0, 20, 80);
        for (const auto count :
             {std::size_t{1}, std::numeric_limits<std::size_t>::max(), std::size_t{0}}) {
            frame.set_rendered_weather(weather, WeatherType::Snow, 0.0f, count);
            EXPECT_EQ(frame.precipitation_particles, static_cast<std::uint64_t>(count));
            EXPECT_DOUBLE_EQ(frame.weather_intensity, 0.0);
            EXPECT_DOUBLE_EQ(frame.rain_intensity, 0.0);
            EXPECT_DOUBLE_EQ(frame.storm_intensity, 0.0);
            EXPECT_EQ(frame.bright_specks_evaluated(), count == 0);
        }
    }
}

class CaptureVerdictFileTest : public testing::Test {
protected:
    void SetUp() override {
        directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("capture-verdict-");
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
    static std::string Read(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }
    // Staging files are named <file>.<random>.tmp; none may survive a write attempt.
    static std::vector<std::string> StagingFiles(const std::filesystem::path& in) {
        std::vector<std::string> staged;
        for (const auto& entry : std::filesystem::directory_iterator(in)) {
            const auto name = entry.path().filename().string();
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
                staged.push_back(name);
            }
        }
        return staged;
    }
    std::filesystem::path directory;
};

TEST_F(CaptureVerdictFileTest, AdmissionReplacesStalePassAndCompletionReplacesPlaceholder) {
    const auto path = directory / "nested" / "verdict.json";
    CaptureVerdict complete(CaptureVerdictMode::Survey);
    ASSERT_TRUE(complete.append(Frame(42, 20, 80)));
    const auto success = complete.evaluate().json;
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, success));
    const auto incomplete = CaptureVerdict::IncompleteRunJson(CaptureVerdictMode::Survey);
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, incomplete));
    EXPECT_EQ(Read(path), incomplete);
    EXPECT_EQ(Json::parse(Read(path)).at("checks").back().at("detail"), "run did not complete");
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, success));
    EXPECT_EQ(Read(path), success);
    EXPECT_TRUE(StagingFiles(directory / "nested").empty());
}

TEST_F(CaptureVerdictFileTest, StaleStagingFromACrashedRunNeitherBlocksNorIsTouched) {
    const auto path = directory / "verdict.json";
    const auto incomplete = CaptureVerdict::IncompleteRunJson(CaptureVerdictMode::Survey);
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, incomplete));
    // A run killed mid-write leaves its staging file behind; later runs must still publish.
    const auto stale = directory / "verdict.json.tmp";
    {
        std::ofstream partial(stale, std::ios::binary);
        partial << "{partial";
    }
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, "{}\n"));
    EXPECT_EQ(Read(path), "{}\n");
    EXPECT_EQ(Read(stale), "{partial");
    ASSERT_TRUE(CaptureVerdict::WriteJson(path, incomplete));
    EXPECT_EQ(Read(path), incomplete);
    EXPECT_EQ(StagingFiles(directory), std::vector<std::string>{"verdict.json.tmp"});
}

TEST_F(CaptureVerdictFileTest, InvalidDestinationsAndFailedReplacementAreRefused) {
    EXPECT_FALSE(CaptureVerdict::WriteJson({}, "{}"));
    EXPECT_FALSE(CaptureVerdict::WriteJson(directory / "", "{}"));
    EXPECT_FALSE(CaptureVerdict::WriteJson(directory / "empty.json", ""));
    EXPECT_TRUE(StagingFiles(directory).empty());
    const auto parent_file = directory / "parent-file";
    {
        std::ofstream output(parent_file);
        output << "retained";
    }
    EXPECT_FALSE(CaptureVerdict::WriteJson(parent_file / "verdict.json", "{}"));
    EXPECT_EQ(Read(parent_file), "retained");
    const auto destination = directory / "destination";
    ASSERT_TRUE(std::filesystem::create_directory(destination));
    EXPECT_FALSE(CaptureVerdict::WriteJson(destination, "{}"));
    EXPECT_TRUE(std::filesystem::is_directory(destination));
    // A failed replacement removes its own staging file.
    EXPECT_TRUE(StagingFiles(directory).empty());
}

TEST(CaptureVerdict, FirstAnomalyAndRollupPrecedenceAndSchema) {
    CaptureVerdict verdict;
    ASSERT_TRUE(verdict.append(Frame(0, 2, 100)));
    ASSERT_TRUE(verdict.append(Frame(1800, -5, 50)));
    ASSERT_TRUE(verdict.append(Frame(3600, -19, 40)));
    const auto result = verdict.evaluate();
    EXPECT_EQ(result.status, CaptureVerdictStatus::Pass);
    EXPECT_EQ(result.exit_code(), 0);
    const auto report = Json::parse(result.json);
    EXPECT_EQ(report.at("schema"), "luminumbra.verdict.v1");
    EXPECT_EQ(report.at("engine_version").get<std::string>(), luminumbra::core::kEngineVersion);
    EXPECT_EQ(report.at("git_sha").get<std::string>(), luminumbra::core::kEngineGitSha);
    EXPECT_EQ(report.at("rules_revision"),
              luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision);
    EXPECT_EQ(report.at("mode"), "timelapse");
    EXPECT_EQ(report.at("frames"), 3);
    EXPECT_EQ(report.at("checks").size(), 6);
    EXPECT_EQ(report.at("verdict"), "pass");
    for (const auto& check : report.at("checks")) {
        EXPECT_TRUE(check.contains("id"));
        EXPECT_TRUE(check.contains("measured"));
        EXPECT_TRUE(check.contains("limit"));
        EXPECT_TRUE(check.contains("status"));
        EXPECT_TRUE(check.contains("detail"));
    }
    verdict.mark_unmeasured("incomplete");
    EXPECT_EQ(verdict.evaluate().exit_code(), 3);

    CaptureVerdict anomalous;
    auto frame = Frame(0, 0, 80);
    ASSERT_TRUE(anomalous.append(frame));
    frame.simulation_tick = 1;
    frame.frame_health.anomalous = true;
    frame.frame_health.reason = "black buffer";
    ASSERT_TRUE(anomalous.append(frame));
    frame.simulation_tick = 2;
    frame.frame_health.reason = "second anomaly";
    ASSERT_TRUE(anomalous.append(frame));
    anomalous.mark_unmeasured("incomplete");
    EXPECT_EQ(anomalous.evaluate().status, CaptureVerdictStatus::Fail);
    EXPECT_EQ(anomalous.evaluate().exit_code(), 2);
    const auto check = FindCheck(anomalous, "frame_health");
    EXPECT_EQ(check.at("measured"), 2);
    EXPECT_EQ(check.at("detail"), "first anomalous frame index 1: black buffer");
}

TEST(CaptureVerdict, DefectRecordsChecksAndDryEligibilityAreStable) {
    CaptureVerdict empty(CaptureVerdictMode::Survey);
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        EXPECT_EQ(FindCheck(empty, id).at("status"), "unmeasured");
        EXPECT_TRUE(FindCheck(empty, id).at("measured").is_null());
    }
    CaptureVerdict clean(CaptureVerdictMode::Survey);
    ASSERT_TRUE(clean.append(Frame(0, 20, 100)));
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        EXPECT_EQ(FindCheck(clean, id).at("status"), "pass");
        EXPECT_EQ(FindCheck(clean, id).at("measured"), 0);
    }
    CaptureVerdict defects(CaptureVerdictMode::Survey);
    ASSERT_TRUE(defects.append(Frame(0, 20, 100)));
    ASSERT_TRUE(defects.append(DefectFrame()));
    ASSERT_TRUE(defects.append(DefectFrame()));
    EXPECT_EQ(FindCheck(defects, "frame_health").at("status"), "pass");
    for (const auto* id : {"edge_black_wedge", "bright_specks"}) {
        const auto check = FindCheck(defects, id);
        EXPECT_EQ(check.at("status"), "fail");
        EXPECT_EQ(check.at("measured"), 2);
        EXPECT_EQ(check.at("detail").get<std::string>().find("first flagged frame index 1:"), 0);
    }
    EXPECT_NE(
        FindCheck(defects, "edge_black_wedge").at("detail").get<std::string>().find("pixels=200"),
        std::string::npos);
    EXPECT_NE(
        FindCheck(defects, "bright_specks").at("detail").get<std::string>().find("per_megapixel=9"),
        std::string::npos);
    const auto result = defects.evaluate();
    EXPECT_EQ(result.status, CaptureVerdictStatus::Fail);
    EXPECT_EQ(result.json, defects.evaluate().json);
    const auto report = Json::parse(result.json);
    const auto& record = report.at("frame_records").at(1);
    EXPECT_EQ(record.at("analysis_width"), 1000);
    EXPECT_EQ(record.at("analysis_height"), 1000);
    EXPECT_EQ(record.at("edge_black").at("pixels"), 200);
    EXPECT_DOUBLE_EQ(record.at("edge_black").at("fraction"), 0.0002);
    EXPECT_EQ(record.at("edge_black").at("bbox"), Json::array({980, 490, 999, 509}));
    EXPECT_DOUBLE_EQ(record.at("edge_black").at("ring_luma"), 0.25);
    EXPECT_EQ(record.at("edge_black").at("touches"),
              (Json{{"left", false}, {"right", true}, {"top", false}, {"bottom", false}}));
    EXPECT_EQ(record.at("bright_specks").at("count"), 9);
    EXPECT_DOUBLE_EQ(record.at("bright_specks").at("per_megapixel"), 9.0);
    EXPECT_DOUBLE_EQ(record.at("bright_specks").at("brightest_luma"), 1.0);
    EXPECT_TRUE(record.at("bright_specks").at("evaluated"));
    EXPECT_TRUE(record.at("frame_health_flags").at("likely_edge_black_wedge"));
    EXPECT_TRUE(record.at("frame_health_flags").at("likely_bright_specks"));
    EXPECT_EQ(report.at("checks").at(0).at("id"), "frame_health");
    EXPECT_EQ(report.at("checks").at(1).at("id"), "edge_black_wedge");
    EXPECT_EQ(report.at("checks").at(2).at("id"), "bright_specks");

    auto wet = DefectFrame();
    wet.defects.edge_black = {};
    wet.rain_intensity = 0.1;
    CaptureVerdict weather(CaptureVerdictMode::Survey);
    ASSERT_TRUE(weather.append(wet));
    EXPECT_EQ(FindCheck(weather, "bright_specks").at("status"), "unmeasured");
    EXPECT_EQ(weather.evaluate().status, CaptureVerdictStatus::Unmeasured);
    wet.rain_intensity = 0;
    ASSERT_TRUE(weather.append(wet));
    EXPECT_EQ(FindCheck(weather, "bright_specks").at("status"), "fail");
    auto boundary = Frame(0, 20, 100);
    boundary.defects = {.analysis_width = 1000,
                        .analysis_height = 1000,
                        .edge_black = {},
                        .bright_speck_count = 8,
                        .bright_speck_per_megapixel = 8,
                        .brightest_speck_luma = 0.6};
    EXPECT_TRUE(boundary.likely_bright_specks());
    boundary.defects.bright_speck_count = 7;
    boundary.defects.bright_speck_per_megapixel = 7;
    EXPECT_FALSE(boundary.likely_bright_specks());
}

TEST(CaptureVerdict, InvalidDefectsRefuseWithoutLosingAcceptedRecords) {
    for (int mutation = 0; mutation < 34; ++mutation) {
        SCOPED_TRACE(mutation);
        auto invalid = DefectFrame();
        auto& metrics = invalid.defects;
        auto& edge = metrics.edge_black;
        switch (mutation) {
            case 0:
                metrics.analysis_width = -1;
                break;
            case 1:
                metrics.analysis_height = -1;
                break;
            case 2:
                edge.fraction = std::numeric_limits<double>::quiet_NaN();
                break;
            case 3:
                edge.ring_luma = std::numeric_limits<double>::infinity();
                break;
            case 4:
                metrics.bright_speck_per_megapixel = std::numeric_limits<double>::infinity();
                break;
            case 5:
                metrics.brightest_speck_luma = std::numeric_limits<double>::quiet_NaN();
                break;
            case 6:
                edge.pixels = 1000001;
                break;
            case 7:
                metrics.bright_speck_count = 1000001;
                break;
            case 8:
                edge.x0 = -1;
                break;
            case 9:
                edge.y0 = -1;
                break;
            case 10:
                edge.x1 = 1000;
                break;
            case 11:
                edge.y1 = 1000;
                break;
            case 12:
                edge.fraction = -0.1;
                break;
            case 13:
                edge.ring_luma = 1.1;
                break;
            case 14:
                metrics.bright_speck_per_megapixel = -1;
                break;
            case 15:
                metrics.brightest_speck_luma = 1.1;
                break;
            case 16:
                edge.x1 = edge.x0 - 1;
                break;
            case 17:
                edge.y1 = edge.y0 - 1;
                break;
            case 18:
                edge.right = false;
                break;
            case 19:
                edge.fraction = 0.001;
                break;
            case 20:
                edge.pixels = 0;
                break;
            case 21:
                metrics.bright_speck_count = 0;
                break;
            case 22:
                metrics.bright_speck_per_megapixel = 1e6 + 1;
                break;
            case 23:
                edge.ring_luma = 0.09;
                break;
            case 24:
                metrics.analysis_height = 0;
                break;
            case 25:
                metrics.brightest_speck_luma = 0.59;
                break;
            case 26:
                edge.pixels = std::numeric_limits<std::uint64_t>::max();
                break;
            case 27:
                edge.fraction = 1.1;
                break;
            case 28:
                edge.ring_luma = -0.1;
                break;
            case 29:
                metrics.brightest_speck_luma = -0.1;
                break;
            case 30:
                metrics.analysis_width = 0;
                break;
            case 31:
                edge.x1 = 998;
                break;
            case 32:
                metrics.bright_speck_count = 0;
                metrics.bright_speck_per_megapixel = 0;
                break;
            case 33:
                edge.x0 = 999;
                break;
        }
        CaptureVerdict verdict(CaptureVerdictMode::Survey);
        ASSERT_TRUE(verdict.append(Frame(0, 20, 100)));
        EXPECT_FALSE(verdict.append(invalid));
        EXPECT_FALSE(verdict.append(Frame(1, 20, 100)));
        const auto report = Json::parse(verdict.evaluate().json);
        EXPECT_EQ(report.at("frame_records").size(), 1);
        EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Unmeasured);
    }
}

TEST(CaptureVerdict, EmptyAndSingleFrameAndSurveyScope) {
    CaptureVerdict empty;
    EXPECT_EQ(empty.evaluate().exit_code(), 3);
    EXPECT_EQ(FindCheck(empty, "frame_health").at("status"), "unmeasured");
    EXPECT_EQ(FindCheck(empty, "weather_churn").at("status"), "unmeasured");
    ASSERT_TRUE(empty.append(Frame(0, -19, 40)));
    EXPECT_EQ(FindCheck(empty, "weather_churn").at("status"), "unmeasured");
    CaptureVerdict survey(CaptureVerdictMode::Survey);
    ASSERT_TRUE(survey.append(Frame(0, 0, 80)));
    const auto report = Json::parse(survey.evaluate().json);
    EXPECT_EQ(report.at("mode"), "survey");
    EXPECT_EQ(report.at("checks").size(), 3);
    EXPECT_EQ(survey.evaluate().exit_code(), 0);
}
} // namespace
} // namespace Luminumbra::Rendering
