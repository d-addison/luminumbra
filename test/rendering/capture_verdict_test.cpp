#include "luminumbra_client/rendering/CaptureVerdict.h"

#include "core/EngineVersion.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/SystemConfig.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;

CaptureVerdictFrame Frame(std::uint64_t tick, double elevation, double luma) {
    CaptureVerdictFrame frame;
    frame.simulation_tick = tick;
    frame.sun_elevation_degrees = elevation;
    frame.moon_illumination = 1.0;
    frame.mean_display_luma = luma;
    return frame;
}

Json FindCheck(const CaptureVerdict& verdict, std::string_view id) {
    const auto report = Json::parse(verdict.evaluate().json);
    for (const auto& check : report.at("checks")) {
        if (check.at("id") == id) {
            return check;
        }
    }
    ADD_FAILURE() << "Missing check " << id;
    return Json::object();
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
    for (const double luma : {21.0, 35.0, 40.0}) {
        CaptureVerdict verdict;
        ASSERT_TRUE(verdict.append(Frame(0, -19, luma)));
        EXPECT_EQ(FindCheck(verdict, "clear_moon_night_underexposed").at("status"),
                  luma < 35 ? "fail" : "pass");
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
        EXPECT_EQ(Json::parse(verdict.evaluate().json).at("frames"), 0);
    }
}

TEST(CaptureVerdict, FrameLimitAndIncompleteRunAreUnmeasured) {
    CaptureVerdict verdict(CaptureVerdictMode::Survey);
    for (std::size_t index = 0; index < CaptureVerdict::kMaxFrames; ++index) {
        ASSERT_TRUE(verdict.append(Frame(0, 0, 80)));
    }
    EXPECT_EQ(verdict.evaluate().status, CaptureVerdictStatus::Pass);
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
    EXPECT_EQ(report.at("engine_version"), luminumbra::core::kEngineVersion);
    EXPECT_EQ(report.at("git_sha"), luminumbra::core::kEngineGitSha);
    EXPECT_EQ(report.at("rules_revision"),
              luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision);
    EXPECT_EQ(report.at("mode"), "timelapse");
    EXPECT_EQ(report.at("frames"), 3);
    EXPECT_EQ(report.at("checks").size(), 4);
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
    EXPECT_EQ(report.at("checks").size(), 1);
    EXPECT_EQ(survey.evaluate().exit_code(), 0);
}
} // namespace
} // namespace Luminumbra::Rendering
