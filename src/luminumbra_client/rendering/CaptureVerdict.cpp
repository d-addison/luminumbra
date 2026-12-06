#include "CaptureVerdict.h"

#include "WeatherOverlayModel.h"
#include "core/EngineVersion.h"
#include "luminumbra_common/core/SystemConfig.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::ordered_json;
constexpr double kTwilightWeatherSpanMax = 0.20;
// Existing twilight_cliff limit, also used for informational layer attribution.
constexpr double kTwilightLayerRatioMin = 0.40;

bool Unit(double value) {
    return std::isfinite(value) && value >= 0.0 && value <= 1.0;
}

bool OptionalLuma(const std::optional<double>& value) {
    return !value.has_value() || (std::isfinite(*value) && *value >= 0.0 && *value <= 255.0);
}
bool OptionalFinite(const std::optional<double>& value) {
    return !value.has_value() || std::isfinite(*value);
}
bool ValidGlow(const std::optional<HorizonGlowFrame>& glow) {
    if (!glow.has_value()) {
        return true;
    }
    return std::all_of(glow->excess_rgb.begin(),
                       glow->excess_rgb.end(),
                       [](double v) { return std::isfinite(v); }) &&
           std::isfinite(glow->excess_luma) && std::isfinite(glow->chroma_ratio) &&
           glow->chroma_ratio >= 0.0 && Unit(glow->peak_column_fraction);
}
bool ValidWater(const std::optional<WaterMeshHorizonFrame>& water) {
    if (!water.has_value()) {
        return true;
    }
    return water->tilted_above_horizon_triangles <= water->above_horizon_triangles &&
           water->above_horizon_triangles <= water->triangles &&
           water->near_vertical_triangles <= water->triangles;
}

bool HasAnalysisArea(const FrameDefectMetrics& metrics) {
    return metrics.analysis_width > 0 && metrics.analysis_height > 0;
}

bool ValidDefects(const FrameDefectMetrics& metrics) {
    const auto& edge = metrics.edge_black;
    if (metrics.analysis_width < 0 || metrics.analysis_height < 0 || !Unit(edge.fraction) ||
        !Unit(edge.ring_luma) || !Unit(metrics.brightest_speck_luma) ||
        !std::isfinite(metrics.bright_speck_per_megapixel) ||
        metrics.bright_speck_per_megapixel < 0.0 || metrics.bright_speck_per_megapixel > 1e6) {
        return false;
    }
    const auto pixels = static_cast<std::uint64_t>(metrics.analysis_width) *
                        static_cast<std::uint64_t>(metrics.analysis_height);
    if (edge.pixels > pixels || metrics.bright_speck_count > pixels ||
        (pixels == 0 && (metrics.analysis_width != 0 || metrics.analysis_height != 0))) {
        return false;
    }
    const double rate = pixels == 0 ? 0.0
                                    : static_cast<double>(metrics.bright_speck_count) * 1e6 /
                                          static_cast<double>(pixels);
    if (std::abs(metrics.bright_speck_per_megapixel - rate) > 1e-9 ||
        (metrics.bright_speck_count == 0
             ? metrics.brightest_speck_luma != 0.0
             : metrics.brightest_speck_luma < FrameHealthThresholds::speck_min_luma)) {
        return false;
    }
    if (edge.pixels == 0) {
        return edge.fraction == 0.0 && edge.ring_luma == 0.0 && edge.x0 == 0 && edge.y0 == 0 &&
               edge.x1 == 0 && edge.y1 == 0 && !edge.left && !edge.right && !edge.top &&
               !edge.bottom;
    }
    const auto box_pixels =
        edge.x0 >= 0 && edge.y0 >= 0 && edge.x1 >= edge.x0 && edge.y1 >= edge.y0
            ? (static_cast<std::uint64_t>(edge.x1) - static_cast<std::uint64_t>(edge.x0) + 1) *
                  (static_cast<std::uint64_t>(edge.y1) - static_cast<std::uint64_t>(edge.y0) + 1)
            : 0;
    return edge.x0 >= 0 && edge.y0 >= 0 && edge.x1 < metrics.analysis_width &&
           edge.y1 < metrics.analysis_height && edge.pixels <= box_pixels &&
           edge.fraction >= FrameHealthThresholds::edge_black_min_fraction &&
           edge.fraction <= FrameHealthThresholds::edge_black_max_fraction &&
           std::abs(edge.fraction -
                    static_cast<double>(edge.pixels) / static_cast<double>(pixels)) <= 1e-12 &&
           edge.ring_luma >= FrameHealthThresholds::edge_black_min_ring_luma &&
           edge.left == (edge.x0 == 0) && edge.right == (edge.x1 == metrics.analysis_width - 1) &&
           edge.top == (edge.y0 == 0) && edge.bottom == (edge.y1 == metrics.analysis_height - 1) &&
           (edge.left || edge.right || edge.top || edge.bottom);
}

bool Valid(const CaptureVerdictFrame& frame) {
    return std::isfinite(frame.sun_elevation_degrees) &&
           std::abs(frame.sun_elevation_degrees) <= 90.0 && Unit(frame.moon_illumination) &&
           Unit(frame.cloud_coverage) && Unit(frame.storm_intensity) &&
           Unit(frame.rain_intensity) && Unit(frame.wind_strength) &&
           std::isfinite(frame.wind_direction_degrees) &&
           std::abs(frame.wind_direction_degrees) <= 360.0 && Unit(frame.weather_intensity) &&
           std::isfinite(frame.mean_display_luma) && frame.mean_display_luma >= 0.0 &&
           frame.mean_display_luma <= 255.0 &&
           (!frame.ground_band_luma.has_value() ||
            (std::isfinite(*frame.ground_band_luma) && *frame.ground_band_luma >= 0.0 &&
             *frame.ground_band_luma <= 255.0)) &&
           OptionalLuma(frame.sky_band_luma) && ValidGlow(frame.horizon_glow) &&
           OptionalFinite(frame.horizon_row_step_excess) &&
           OptionalFinite(frame.horizon_bright_band_excess) &&
           // A frame the band audit could not take cannot also carry band measurements.
           !(frame.horizon_band_unsupported && frame.horizon_band_unjudged) &&
           (!frame.horizon_band_unsupported ||
            (!frame.horizon_glow.has_value() && !frame.horizon_row_step_excess.has_value() &&
             !frame.horizon_bright_band_excess.has_value())) &&
           ValidWater(frame.water_mesh_horizon) && frame.frame_health.reason.size() <= 512 &&
           ValidDefects(frame.defects);
}

Json Check(std::string_view id,
           Json measured,
           Json limit,
           std::string_view status,
           std::string_view detail) {
    return {{"id", id},
            {"measured", std::move(measured)},
            {"limit", std::move(limit)},
            {"status", status},
            {"detail", detail}};
}

// Dry weather with no live precipitation particles: the only frames a speck scan applies to.
bool IsDry(const CaptureVerdictFrame& frame) {
    return frame.weather_intensity <= 0.0 && frame.rain_intensity <= 0.0 &&
           frame.storm_intensity <= 0.0 && frame.precipitation_particles == 0;
}

bool Clear(const CaptureVerdictFrame& frame) {
    return frame.cloud_coverage < 0.6 && frame.storm_intensity == 0.0 &&
           frame.rain_intensity == 0.0;
}

struct TwilightCrossing {
    std::size_t segment = 0;
    double fraction = 0.0;
};

TwilightCrossing Crossing(const std::vector<CaptureVerdictFrame>& frames,
                          std::size_t first,
                          std::size_t last,
                          double elevation) {
    for (std::size_t index = first; index < last; ++index) {
        const auto& left = frames[index];
        const auto& right = frames[index + 1];
        const double delta = right.sun_elevation_degrees - left.sun_elevation_degrees;
        if (delta != 0.0 &&
            elevation >= std::min(left.sun_elevation_degrees, right.sun_elevation_degrees) &&
            elevation <= std::max(left.sun_elevation_degrees, right.sun_elevation_degrees)) {
            return {index, (elevation - left.sun_elevation_degrees) / delta};
        }
    }
    return {}; // Only called on a monotonic passage spanning the requested elevation.
}

double Interpolate(const std::vector<CaptureVerdictFrame>& frames,
                   const TwilightCrossing& crossing,
                   double CaptureVerdictFrame::*member) {
    const double left = frames[crossing.segment].*member;
    const double right = frames[crossing.segment + 1].*member;
    return left + (right - left) * crossing.fraction;
}

Json CrossingWeather(const std::vector<CaptureVerdictFrame>& frames,
                     const TwilightCrossing& crossing) {
    return {
        {"cloud_coverage", Interpolate(frames, crossing, &CaptureVerdictFrame::cloud_coverage)},
        {"weather_intensity",
         Interpolate(frames, crossing, &CaptureVerdictFrame::weather_intensity)},
        {"storm_intensity", Interpolate(frames, crossing, &CaptureVerdictFrame::storm_intensity)},
        {"rain_intensity", Interpolate(frames, crossing, &CaptureVerdictFrame::rain_intensity)}};
}

Json BandRatio(const std::vector<CaptureVerdictFrame>& frames,
               std::size_t first,
               std::size_t last,
               const TwilightCrossing& plus2,
               const TwilightCrossing& minus5,
               std::optional<double> CaptureVerdictFrame::*member) {
    for (std::size_t index = first; index <= last; ++index) {
        if (!(frames[index].*member).has_value()) {
            return nullptr;
        }
    }
    const auto interpolate = [&](const TwilightCrossing& crossing) {
        const auto& left = frames[crossing.segment].*member;
        const auto& right = frames[crossing.segment + 1].*member;
        if (left.has_value() && right.has_value()) {
            return *left + (*right - *left) * crossing.fraction;
        }
        return 0.0;
    };
    const double upper = interpolate(plus2);
    return upper <= 0.0 ? 0.0 : interpolate(minus5) / upper;
}

std::string WeatherIneligibleReason(const std::vector<CaptureVerdictFrame>& frames,
                                    std::size_t first,
                                    std::size_t last,
                                    const TwilightCrossing& plus2,
                                    const TwilightCrossing& minus5) {
    for (std::size_t index = first; index <= last; ++index) {
        if (!Clear(frames[index])) {
            return "cloud coverage >= 0.6 or storm/rain > 0";
        }
    }
    const auto window_first = std::min(plus2.segment, minus5.segment);
    const auto window_last = std::max(plus2.segment, minus5.segment) + 1;
    double cloud_min = 1.0;
    double cloud_max = 0.0;
    double intensity_min = 1.0;
    double intensity_max = 0.0;
    for (std::size_t index = window_first; index <= window_last; ++index) {
        cloud_min = std::min(cloud_min, frames[index].cloud_coverage);
        cloud_max = std::max(cloud_max, frames[index].cloud_coverage);
        intensity_min = std::min(intensity_min, frames[index].weather_intensity);
        intensity_max = std::max(intensity_max, frames[index].weather_intensity);
    }
    if (cloud_max > cloud_min + kTwilightWeatherSpanMax) {
        return "cloud coverage change exceeds 0.20";
    }
    if (intensity_max > intensity_min + kTwilightWeatherSpanMax) {
        return "weather intensity change exceeds 0.20";
    }
    return {};
}

Json Twilight(const std::vector<CaptureVerdictFrame>& frames, std::string_view weather_pin) {
    bool measured = false;
    bool ineligible = false;
    bool ground_available = true;
    bool sky_available = true;
    double sky_minimum = 1.0e300;
    double minimum = 1.0e300;
    double ground_minimum = 1.0e300;
    Json passages = Json::array();
    // Passage scans share only turning endpoints; total work/storage is bounded by kMaxFrames.
    const auto passage = [&](std::size_t first, std::size_t last) {
        const double low =
            std::min(frames[first].sun_elevation_degrees, frames[last].sun_elevation_degrees);
        const double high =
            std::max(frames[first].sun_elevation_degrees, frames[last].sun_elevation_degrees);
        if (low > -5.0 || high < 2.0) {
            return;
        }
        const auto plus2 = Crossing(frames, first, last, 2.0);
        const auto minus5 = Crossing(frames, first, last, -5.0);
        const double upper = Interpolate(frames, plus2, &CaptureVerdictFrame::mean_display_luma);
        const double ratio =
            upper <= 0.0
                ? 0.0
                : Interpolate(frames, minus5, &CaptureVerdictFrame::mean_display_luma) / upper;
        const Json ground =
            BandRatio(frames, first, last, plus2, minus5, &CaptureVerdictFrame::ground_band_luma);
        const Json sky =
            BandRatio(frames, first, last, plus2, minus5, &CaptureVerdictFrame::sky_band_luma);
        const auto reason = WeatherIneligibleReason(frames, first, last, plus2, minus5);
        passages.push_back(
            {{"direction",
              frames[first].sun_elevation_degrees > frames[last].sun_elevation_degrees ? "setting"
                                                                                       : "rising"},
             {"first_frame", first},
             {"last_frame", last},
             {"whole_frame_ratio", ratio},
             {"ground_band_ratio", ground},
             {"sky_band_ratio", sky},
             {"weather_eligible", reason.empty()},
             {"weather_ineligible_reason", reason.empty() ? Json(nullptr) : Json(reason)},
             {"weather_plus2", CrossingWeather(frames, plus2)},
             {"weather_minus5", CrossingWeather(frames, minus5)}});
        if (!reason.empty()) {
            ineligible = true;
            return;
        }
        measured = true;
        minimum = std::min(minimum, ratio);
        if (sky.is_null()) {
            sky_available = false;
        } else {
            sky_minimum = std::min(sky_minimum, sky.get<double>());
        }
        if (ground.is_null()) {
            ground_available = false;
        } else {
            ground_minimum = std::min(ground_minimum, ground.get<double>());
        }
    };
    std::size_t start = 0;
    int direction = 0;
    for (std::size_t index = 1; index < frames.size(); ++index) {
        const double delta =
            frames[index].sun_elevation_degrees - frames[index - 1].sun_elevation_degrees;
        const int slope = (delta > 0.0) - (delta < 0.0);
        if (slope == 0) {
            continue;
        }
        if (direction != 0 && slope != direction) {
            passage(start, index - 1);
            start = index - 1; // A reversal shares its turning frame.
        }
        direction = slope;
    }
    if (!frames.empty()) {
        passage(start, frames.size() - 1);
    }
    const auto status =
        measured && minimum < 0.40 ? "fail" : (!measured || ineligible ? "unmeasured" : "pass");
    Json check =
        Check("twilight_cliff",
              measured ? Json(minimum) : Json(nullptr),
              0.40,
              status,
              ineligible ? "weather eligibility: one or more passages are ineligible"
                         : (measured ? "minimum luma(-5)/luma(+2) over clear monotonic passages"
                                     : "no monotonic passage spans both -5 and +2 degrees"));
    check["weather_pin"] = weather_pin;
    check["weather_eligible"] = passages.empty() ? Json(nullptr) : Json(!ineligible);
    check["ground_band_ratio"] =
        measured && ground_available ? Json(ground_minimum) : Json(nullptr);
    check["ground_band_below_limit"] =
        measured && ground_available ? Json(ground_minimum < 0.40) : Json(nullptr);
    check["sky_band_ratio"] = measured && sky_available ? Json(sky_minimum) : Json(nullptr);
    check["sky_band_below_limit"] =
        measured && sky_available ? Json(sky_minimum < kTwilightLayerRatioMin) : Json(nullptr);
    Json layers = Json::array();
    if (measured) {
        if (minimum < kTwilightLayerRatioMin) {
            layers.push_back("whole_frame");
        }
        if (ground_available && ground_minimum < kTwilightLayerRatioMin) {
            layers.push_back("ground_band");
        }
        if (sky_available && sky_minimum < kTwilightLayerRatioMin) {
            layers.push_back("sky_band");
        }
    }
    check["failed_layers"] = measured ? layers : Json(nullptr);
    check["passages"] = std::move(passages);
    return check;
}

Json MoonNight(const std::vector<CaptureVerdictFrame>& frames) {
    double minimum = 256.0;
    double sky_minimum = 256.0;
    double ground_minimum = 256.0;
    bool sky_available = true;
    bool ground_available = true;
    for (const auto& frame : frames) {
        if (frame.sun_elevation_degrees < -18.0 && frame.moon_illumination >= 0.9 && Clear(frame)) {
            minimum = std::min(minimum, frame.mean_display_luma);
            if (frame.sky_band_luma.has_value()) {
                sky_minimum = std::min(sky_minimum, *frame.sky_band_luma);
            } else {
                sky_available = false;
            }
            if (frame.ground_band_luma.has_value()) {
                ground_minimum = std::min(ground_minimum, *frame.ground_band_luma);
            } else {
                ground_available = false;
            }
        }
    }
    const bool measured = minimum <= 255.0;
    auto check =
        Check("clear_moon_night_underexposed",
              measured ? Json(minimum) : Json(nullptr),
              35.0,
              !measured ? "unmeasured" : (minimum < 35.0 ? "fail" : "pass"),
              "minimum display luma: sun < -18, moon >= 0.9, clouds < 0.6, storm/rain == 0");
    check["sky_band_min_luma"] = measured && sky_available ? Json(sky_minimum) : Json(nullptr);
    check["ground_band_min_luma"] =
        measured && ground_available ? Json(ground_minimum) : Json(nullptr);
    return check;
}

// "N of M <noun>" text for a check whose applicable frames were only partly sampled.
std::string IncompleteCoverage(std::size_t missing, std::size_t applicable, std::string_view noun) {
    return "incomplete coverage: " + std::to_string(missing) + " of " + std::to_string(applicable) +
           " " + std::string(noun) + " unsampled";
}

// Five capture-only checks, emitted only when a producer supplies their input.
// A check is emitted as soon as any frame supplies its input, but it only passes when every
// applicable frame was sampled: missing or unjudged samples make it unmeasured, never a pass.
// A measured excess still fails, because the defect is real whatever else went unsampled.
// Both coverage flags supply all three horizon inputs. Missing measurements on night frames
// count as unsampled; daylight frames only supply inputs. Row step and bright band share an
// input family, but each measurement contributes independently to its own check.
void AppendBandChecks(Json& checks, const std::vector<CaptureVerdictFrame>& frames) {
    bool glow_input = false;
    bool step_input = false;
    bool water_input = false;
    bool water_unaudited = false;
    bool glow_measured = false;
    bool step_measured = false;
    bool bright_measured = false;
    std::size_t night_frames = 0;
    std::size_t glow_missing = 0;
    std::size_t step_missing = 0;
    std::size_t bright_missing = 0;
    std::size_t water_missing = 0;
    double glow_max = -std::numeric_limits<double>::infinity();
    double step_max = -std::numeric_limits<double>::infinity();
    double bright_max = -std::numeric_limits<double>::infinity();
    double chroma_max = 0.0;
    std::size_t achromatic = 0;
    Json first_flagged = nullptr;
    WaterMeshHorizonFrame maxima;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const auto& frame = frames[index];
        const bool coverage_input = frame.horizon_band_unsupported || frame.horizon_band_unjudged;
        glow_input = glow_input || frame.horizon_glow.has_value() || coverage_input;
        step_input = step_input || frame.horizon_row_step_excess.has_value() ||
                     frame.horizon_bright_band_excess.has_value() || coverage_input;
        if (frame.sun_elevation_degrees < kSkyBandNightSunElevationDegrees) {
            ++night_frames;
            if (!frame.horizon_glow.has_value() || !frame.horizon_glow->judged) {
                ++glow_missing;
            }
            if (!frame.horizon_row_step_excess.has_value()) {
                ++step_missing;
            }
            if (!frame.horizon_bright_band_excess.has_value()) {
                ++bright_missing;
            }
            if (frame.horizon_glow.has_value() && frame.horizon_glow->judged) {
                const auto& glow = *frame.horizon_glow;
                glow_measured = true;
                glow_max = std::max(glow_max, glow.excess_luma);
                chroma_max = std::max(chroma_max, glow.chroma_ratio);
                if (glow.achromatic()) {
                    ++achromatic;
                }
                if (glow.glow() && first_flagged.is_null()) {
                    first_flagged = index;
                }
            }
            if (frame.horizon_row_step_excess.has_value()) {
                step_measured = true;
                step_max = std::max(step_max, *frame.horizon_row_step_excess);
            }
            if (frame.horizon_bright_band_excess.has_value()) {
                bright_measured = true;
                bright_max = std::max(bright_max, *frame.horizon_bright_band_excess);
            }
        }
        if (!frame.water_mesh_horizon.has_value()) {
            ++water_missing;
        } else {
            water_input = true;
            const auto& water = *frame.water_mesh_horizon;
            water_unaudited = water_unaudited || water.unaudited_chunks > 0;
            maxima.above_horizon_triangles =
                std::max(maxima.above_horizon_triangles, water.above_horizon_triangles);
            maxima.tilted_above_horizon_triangles = std::max(maxima.tilted_above_horizon_triangles,
                                                             water.tilted_above_horizon_triangles);
            maxima.near_vertical_triangles =
                std::max(maxima.near_vertical_triangles, water.near_vertical_triangles);
        }
    }
    const bool bright_input = step_input;
    if (glow_input) {
        const bool failed = glow_measured && glow_max > kHorizonGlowMaxExcessLuma;
        const bool unmeasured = !failed && (!glow_measured || glow_missing > 0);
        auto check = Check("predawn_glow",
                           unmeasured ? Json(nullptr) : Json(glow_max),
                           kHorizonGlowMaxExcessLuma,
                           failed ? "fail" : (unmeasured ? "unmeasured" : "pass"),
                           unmeasured && glow_measured
                               ? IncompleteCoverage(glow_missing, night_frames, "night frames")
                               : "maximum judged horizon glow excess: sun < -18");
        check["achromatic_frames"] = achromatic;
        check["max_chroma_ratio"] = glow_measured ? Json(chroma_max) : Json(nullptr);
        check["first_flagged_frame"] = first_flagged;
        checks.push_back(std::move(check));
    }
    if (step_input) {
        const bool failed = step_measured && step_max > kHorizonRowStepMaxExcess;
        const bool unmeasured = !failed && (!step_measured || step_missing > 0);
        auto check = Check("night_horizon_row_step",
                           unmeasured ? Json(nullptr) : Json(step_max),
                           kHorizonRowStepMaxExcess,
                           failed ? "fail" : (unmeasured ? "unmeasured" : "pass"),
                           unmeasured && step_measured
                               ? IncompleteCoverage(step_missing, night_frames, "night frames")
                               : "maximum judged horizon row step excess: sun < -18");
        check["bright_band_max_excess"] =
            std::isfinite(bright_max) ? Json(bright_max) : Json(nullptr);
        checks.push_back(std::move(check));
    }
    if (bright_input) {
        const bool failed = bright_measured && bright_max > kHorizonBrightBandMaxExcess;
        const bool unmeasured = !failed && (!bright_measured || bright_missing > 0);
        checks.push_back(
            Check("night_horizon_bright_band",
                  unmeasured ? Json(nullptr) : Json(bright_max),
                  kHorizonBrightBandMaxExcess,
                  failed ? "fail" : (unmeasured ? "unmeasured" : "pass"),
                  unmeasured && bright_measured
                      ? IncompleteCoverage(bright_missing, night_frames, "night frames")
                      : "maximum judged horizon bright band excess: sun < -18"));
    }
    if (water_input) {
        // A chunk the audit could not read, or a frame with no water sample, may hide the
        // defect, so the checks only pass when every chunk of every frame was audited.
        // A measured excess still fails.
        const bool water_incomplete = water_unaudited || water_missing > 0;
        const auto water_check = [water_incomplete](const char* id,
                                                    std::uint64_t maximum,
                                                    std::uint64_t limit,
                                                    const char* detail) {
            const bool failed = maximum > limit;
            const bool unmeasured = water_incomplete && !failed;
            return Check(id,
                         unmeasured ? Json(nullptr) : Json(maximum),
                         limit,
                         failed ? "fail" : (unmeasured ? "unmeasured" : "pass"),
                         detail);
        };
        auto check = water_check("water_above_horizon",
                                 maxima.tilted_above_horizon_triangles,
                                 kWaterMaxTiltedAboveHorizonTriangles,
                                 "tilted chunk water triangles entirely above the eye plane");
        check["max_above_horizon_triangles"] = maxima.above_horizon_triangles;
        checks.push_back(std::move(check));
        checks.push_back(water_check("water_near_vertical",
                                     maxima.near_vertical_triangles,
                                     kWaterMaxNearVerticalTriangles,
                                     "near-vertical nondegenerate chunk water triangles"));
    }
}

Json Churn(const std::vector<CaptureVerdictFrame>& frames) {
    constexpr std::array limits{1.0, 90.0, 0.5, 1.0};
    constexpr std::array names{
        "wind_strength", "wind_direction_degrees", "cloud_coverage", "weather_intensity"};
    Json measured = Json::object();
    Json bounds = Json::object();
    bool failed = false;
    for (std::size_t quantity = 0; quantity < limits.size(); ++quantity) {
        std::vector<double> rates;
        rates.reserve(frames.empty() ? 0 : frames.size() - 1);
        std::size_t exceedances = 0;
        for (std::size_t index = 1; index < frames.size(); ++index) {
            const auto& left = frames[index - 1];
            const auto& right = frames[index];
            const std::array deltas{
                std::abs(right.wind_strength - left.wind_strength),
                std::abs(std::remainder(right.wind_direction_degrees - left.wind_direction_degrees,
                                        360.0)),
                std::abs(right.cloud_coverage - left.cloud_coverage),
                std::abs(right.weather_intensity - left.weather_intensity)};
            const double minutes =
                static_cast<double>(right.simulation_tick - left.simulation_tick) / 1800.0;
            const double rate = deltas[quantity] / minutes;
            rates.push_back(rate);
            if (rate > limits[quantity]) {
                ++exceedances;
            }
        }
        bounds[names[quantity]] = limits[quantity];
        if (rates.empty()) {
            measured[names[quantity]] = nullptr;
            continue;
        }
        std::sort(rates.begin(), rates.end());
        // NumPy's default linear percentile: index = (N-1)*0.9.
        const double position = static_cast<double>(rates.size() - 1) * 0.9;
        const auto lower = static_cast<std::size_t>(position);
        const auto upper = std::min(lower + 1, rates.size() - 1);
        const double percentile =
            rates[lower] + (rates[upper] - rates[lower]) * (position - static_cast<double>(lower));
        measured[names[quantity]] = {{"p90", percentile}, {"exceedances", exceedances}};
        failed = failed || (percentile > limits[quantity] && exceedances >= 3);
    }
    return Check("weather_churn",
                 std::move(measured),
                 std::move(bounds),
                 frames.size() < 2 ? "unmeasured" : (failed ? "fail" : "pass"),
                 "rates/minute (1800 ticks); fail quantity iff p90 > bound and >= 3 exceedances; "
                 "direction wraps");
}

Json Health(const std::vector<CaptureVerdictFrame>& frames) {
    std::size_t anomalous = 0;
    std::string detail = "no anomalous FrameHealth verdicts";
    for (std::size_t index = 0; index < frames.size(); ++index) {
        if (frames[index].frame_health.anomalous) {
            if (anomalous == 0) {
                detail = "first anomalous frame index " + std::to_string(index) + ": " +
                         frames[index].frame_health.reason;
            }
            ++anomalous;
        }
    }
    return Check("frame_health",
                 frames.empty() ? Json(nullptr) : Json(anomalous),
                 0,
                 frames.empty() ? "unmeasured" : (anomalous > 0 ? "fail" : "pass"),
                 detail);
}
Json DefectCheck(const std::vector<CaptureVerdictFrame>& frames, bool specks) {
    std::size_t applicable = 0, evaluated = 0, flagged = 0;
    std::string detail = "no flagged frames";
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const auto& frame = frames[index];
        // Speck scans only apply to dry frames with no live precipitation. A frame the check
        // applies to whose analysis image is empty was never scanned, so it is unmeasured, not
        // clean.
        if (specks && !IsDry(frame)) {
            continue;
        }
        ++applicable;
        if (!HasAnalysisArea(frame.defects)) {
            continue;
        }
        ++evaluated;
        if (specks ? frame.likely_bright_specks() : frame.defects.likely_edge_black_wedge()) {
            if (flagged == 0) {
                detail =
                    "first flagged frame index " + std::to_string(index) +
                    (specks
                         ? ": count=" + std::to_string(frame.defects.bright_speck_count) +
                               ", per_megapixel=" +
                               std::to_string(frame.defects.bright_speck_per_megapixel)
                         : ": pixels=" + std::to_string(frame.defects.edge_black.pixels) +
                               ", fraction=" + std::to_string(frame.defects.edge_black.fraction) +
                               ", ring_luma=" + std::to_string(frame.defects.edge_black.ring_luma));
            }
            ++flagged;
        }
    }
    // A flagged frame still fails; otherwise every applicable frame must have been scanned.
    const bool unmeasured = flagged == 0 && evaluated < applicable;
    if (evaluated == 0) {
        detail = specks ? "no dry frames evaluated"
                        : (frames.empty() ? "no frames" : "no frames with analysis pixels");
    } else if (unmeasured) {
        detail = IncompleteCoverage(applicable - evaluated, applicable, "applicable frames");
    }
    return Check(specks ? "bright_specks" : "edge_black_wedge",
                 evaluated == 0 || unmeasured ? Json(nullptr) : Json(flagged),
                 0,
                 evaluated == 0 || unmeasured ? "unmeasured" : (flagged > 0 ? "fail" : "pass"),
                 detail);
}

} // namespace

bool CaptureVerdictFrame::bright_specks_evaluated() const {
    return HasAnalysisArea(defects) && IsDry(*this);
}

bool CaptureVerdictFrame::likely_bright_specks() const {
    return bright_specks_evaluated() &&
           defects.bright_speck_per_megapixel >= FrameHealthThresholds::speck_flag_per_megapixel;
}

void CaptureVerdictFrame::set_horizon_band(int width,
                                           int height,
                                           const HorizonGlowFrame& glow,
                                           const HorizonRowStepMetrics& row_step) {
    horizon_band_unsupported = !SkyBandDimensionsSupported(width, height);
    horizon_band_unjudged = !horizon_band_unsupported &&
                            sun_elevation_degrees < kSkyBandNightSunElevationDegrees &&
                            (!glow.judged || !row_step.judged);
    horizon_glow = glow.judged ? std::optional<HorizonGlowFrame>(glow) : std::nullopt;
    horizon_row_step_excess =
        row_step.judged ? std::optional<double>(row_step.worst_step_excess) : std::nullopt;
    horizon_bright_band_excess =
        row_step.judged ? std::optional<double>(row_step.bright_band_excess) : std::nullopt;
}

void CaptureVerdictFrame::set_rendered_weather(const WeatherRenderState& state,
                                               WeatherType type,
                                               float intensity,
                                               std::size_t live_precipitation_particles) {
    const auto weather = ResolveWeatherOverlayState(state, type, intensity);
    storm_intensity = weather.storm_intensity;
    rain_intensity = weather.rain_intensity;
    wind_strength = weather.wind_strength;
    wind_direction_degrees =
        glm::degrees(std::atan2(weather.wind_direction.z, weather.wind_direction.x));
    weather_intensity = intensity;
    precipitation_particles = static_cast<std::uint64_t>(live_precipitation_particles);
}

int CaptureVerdictResult::exit_code() const {
    return status == CaptureVerdictStatus::Pass ? 0
                                                : (status == CaptureVerdictStatus::Fail ? 2 : 3);
}

CaptureVerdict::CaptureVerdict(CaptureVerdictMode mode)
    : mode_(mode) {
    frames_.reserve(kMaxFrames);
}

bool CaptureVerdict::append(const CaptureVerdictFrame& frame) {
    if (!refusal_.empty()) {
        return false;
    }
    if (frames_.size() >= kMaxFrames) {
        mark_unmeasured("frame limit exceeded (10000)");
        return false;
    }
    if (!Valid(frame)) {
        mark_unmeasured("invalid or nonfinite frame metrics");
        return false;
    }
    if (mode_ == CaptureVerdictMode::Timelapse && !frames_.empty() &&
        frame.simulation_tick <= frames_.back().simulation_tick) {
        mark_unmeasured("simulation ticks must strictly increase");
        return false;
    }
    frames_.push_back(frame);
    return true;
}

void CaptureVerdict::mark_unmeasured(std::string_view reason) {
    if (refusal_.empty()) {
        // Bound diagnostic text as well as frame storage; even an empty reason latches refusal.
        refusal_ = reason.empty() ? std::string_view("capture metrics unavailable")
                                  : reason.substr(0, 512);
    }
}

void CaptureVerdict::set_weather_pin(bool clear) {
    pin_clear_weather_ = clear;
}

CaptureVerdictResult CaptureVerdict::evaluate() const {
    const std::string_view weather_pin = pin_clear_weather_ ? "clear" : "none";
    Json records = Json::array();
    for (const auto& frame : frames_) {
        records.push_back({{"simulation_tick", frame.simulation_tick},
                           {"sun_elevation_degrees", frame.sun_elevation_degrees},
                           {"moon_illumination", frame.moon_illumination},
                           {"cloud_coverage", frame.cloud_coverage},
                           {"storm_intensity", frame.storm_intensity},
                           {"rain_intensity", frame.rain_intensity},
                           {"wind_strength", frame.wind_strength},
                           {"wind_direction_degrees", frame.wind_direction_degrees},
                           {"weather_intensity", frame.weather_intensity},
                           {"mean_display_luma", frame.mean_display_luma},
                           {"frame_health", frame.frame_health.reason},
                           {"frame_health_flags",
                            {{"anomalous", frame.frame_health.anomalous},
                             {"likely_black_frame", frame.frame_health.likely_black_frame},
                             {"likely_unlit", frame.frame_health.likely_unlit},
                             {"likely_blown", frame.frame_health.likely_blown},
                             {"likely_edge_black_wedge", frame.defects.likely_edge_black_wedge()},
                             {"likely_bright_specks", frame.likely_bright_specks()}}},
                           {"analysis_width", frame.defects.analysis_width},
                           {"analysis_height", frame.defects.analysis_height},
                           {"edge_black",
                            {{"pixels", frame.defects.edge_black.pixels},
                             {"fraction", frame.defects.edge_black.fraction},
                             {"bbox",
                              {frame.defects.edge_black.x0,
                               frame.defects.edge_black.y0,
                               frame.defects.edge_black.x1,
                               frame.defects.edge_black.y1}},
                             {"ring_luma", frame.defects.edge_black.ring_luma},
                             {"touches",
                              {{"left", frame.defects.edge_black.left},
                               {"right", frame.defects.edge_black.right},
                               {"top", frame.defects.edge_black.top},
                               {"bottom", frame.defects.edge_black.bottom}}}}},
                           {"bright_specks",
                            {{"count", frame.defects.bright_speck_count},
                             {"per_megapixel", frame.defects.bright_speck_per_megapixel},
                             {"brightest_luma", frame.defects.brightest_speck_luma},
                             {"precipitation_particles", frame.precipitation_particles},
                             {"evaluated", frame.bright_specks_evaluated()}}}});
        auto& record = records.back();
        record["sky_band_luma"] =
            frame.sky_band_luma.has_value() ? Json(*frame.sky_band_luma) : Json(nullptr);
        record["horizon_row_step_excess"] = frame.horizon_row_step_excess.has_value()
                                                ? Json(*frame.horizon_row_step_excess)
                                                : Json(nullptr);
        record["horizon_bright_band_excess"] = frame.horizon_bright_band_excess.has_value()
                                                   ? Json(*frame.horizon_bright_band_excess)
                                                   : Json(nullptr);
        record["horizon_band_unsupported"] = frame.horizon_band_unsupported;
        record["horizon_band_unjudged"] = frame.horizon_band_unjudged;
        record["horizon_glow"] = nullptr;
        if (frame.horizon_glow.has_value()) {
            const auto& glow = *frame.horizon_glow;
            record["horizon_glow"] = {{"judged", glow.judged},
                                      {"excess_rgb", glow.excess_rgb},
                                      {"excess_luma", glow.excess_luma},
                                      {"chroma_ratio", glow.chroma_ratio},
                                      {"peak_column_fraction", glow.peak_column_fraction}};
        }
        record["water_mesh_horizon"] = nullptr;
        if (frame.water_mesh_horizon.has_value()) {
            const auto& water = *frame.water_mesh_horizon;
            record["water_mesh_horizon"] = {
                {"above_horizon_triangles", water.above_horizon_triangles},
                {"tilted_above_horizon_triangles", water.tilted_above_horizon_triangles},
                {"near_vertical_triangles", water.near_vertical_triangles},
                {"triangles", water.triangles},
                {"unaudited_chunks", water.unaudited_chunks}};
        }
        records.back()["ground_band_luma"] =
            frame.ground_band_luma.has_value() ? Json(*frame.ground_band_luma) : Json(nullptr);
    }
    Json checks = Json::array();
    if (mode_ == CaptureVerdictMode::Timelapse) {
        checks.push_back(Twilight(frames_, weather_pin));
        checks.push_back(MoonNight(frames_));
        checks.push_back(Churn(frames_));
        AppendBandChecks(checks, frames_);
    }
    checks.push_back(Health(frames_));
    checks.push_back(DefectCheck(frames_, false));
    checks.push_back(DefectCheck(frames_, true));
    if (!refusal_.empty()) {
        checks.push_back(Check("run_complete", nullptr, nullptr, "unmeasured", refusal_));
    }
    CaptureVerdictStatus status = CaptureVerdictStatus::Pass;
    for (const auto& check : checks) {
        if (check["status"] == "fail") {
            status = CaptureVerdictStatus::Fail;
        } else if (check["status"] == "unmeasured" && status != CaptureVerdictStatus::Fail) {
            status = CaptureVerdictStatus::Unmeasured;
        }
    }
    const Json report{
        {"schema", "luminumbra.verdict.v1"},
        {"engine_version", luminumbra::core::kEngineVersion},
        {"git_sha", luminumbra::core::kEngineGitSha},
        {"rules_revision", luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision},
        {"mode", mode_ == CaptureVerdictMode::Timelapse ? "timelapse" : "survey"},
        {"weather_pin", weather_pin},
        {"frames", frames_.size()},
        {"frame_records", std::move(records)},
        {"checks", std::move(checks)},
        {"verdict",
         status == CaptureVerdictStatus::Pass
             ? "pass"
             : (status == CaptureVerdictStatus::Fail ? "fail" : "unmeasured")}};
    return {report.dump() + "\n", status};
}

std::string CaptureVerdict::IncompleteRunJson(CaptureVerdictMode mode, std::string_view reason) {
    CaptureVerdict incomplete(mode);
    incomplete.mark_unmeasured(reason);
    return incomplete.evaluate().json;
}

bool CaptureVerdict::WriteJson(const std::filesystem::path& path, std::string_view json) {
    if (path.empty() || path.filename().empty() || json.empty()) {
        return false;
    }
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
    }
    if (error) {
        return false;
    }
    // Stage under a fresh random name with exclusive creation: a staging file left by a
    // crashed run can never block later runs, be truncated, or be followed as a symlink.
    // Only the file this call created is ever removed.
    std::random_device entropy;
    std::filesystem::path temporary;
    std::FILE* output = nullptr;
    for (int attempt = 0; attempt < 8 && !output; ++attempt) {
        const std::uint64_t token = (static_cast<std::uint64_t>(entropy()) << 32U) ^ entropy();
        std::array<char, 17> hex{};
        std::snprintf(hex.data(), hex.size(), "%016llx", static_cast<unsigned long long>(token));
        temporary = path;
        temporary += std::string(".") + hex.data() + ".tmp";
#if defined(_WIN32)
        if (_wfopen_s(&output, temporary.c_str(), L"wbx") != 0) {
            output = nullptr;
        }
#else
        output = std::fopen(temporary.c_str(), "wbx");
#endif
    }
    if (!output) {
        return false;
    }
    const bool written = std::fwrite(json.data(), 1, json.size(), output) == json.size();
    const bool flushed = std::fflush(output) == 0;
    const bool closed = std::fclose(output) == 0;
    bool replaced = false;
    if (written && flushed && closed) {
#if defined(_WIN32)
        // Windows filesystem::rename cannot replace a previous run's verdict.
        replaced = MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
        std::filesystem::rename(temporary, path, error);
        replaced = !error;
#endif
    }
    if (!replaced) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    }
    return replaced;
}
} // namespace Luminumbra::Rendering
