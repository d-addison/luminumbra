#pragma once

#include "FrameHealth.h"
#include "SkyBandMetrics.h"
#include "WaterMeshAudit.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

struct WeatherRenderState;
enum class WeatherType;

enum class CaptureVerdictMode {
    Timelapse,
    Survey
};
enum class CaptureVerdictStatus {
    Pass,
    Fail,
    Unmeasured
};

struct CaptureVerdictFrame {
    std::uint64_t simulation_tick = 0;
    double sun_elevation_degrees = 0.0;
    double moon_illumination = 0.0;
    double cloud_coverage = 0.0;
    double storm_intensity = 0.0;
    double rain_intensity = 0.0;
    double wind_strength = 0.0;
    double wind_direction_degrees = 0.0;
    double weather_intensity = 0.0;
    double mean_display_luma = 0.0;                        // Rec.709 RGB8 display luma, [0,255].
    std::optional<double> ground_band_luma = std::nullopt; // Rec.709 RGB8 [0,255], if measured.
    FrameHealthVerdict frame_health;
    std::optional<double> sky_band_luma = std::nullopt;
    std::optional<HorizonGlowFrame> horizon_glow = std::nullopt;
    std::optional<double> horizon_row_step_excess = std::nullopt;
    std::optional<double> horizon_bright_band_excess = std::nullopt;
    // The capture's dimensions are outside what the horizon band audit can measure, so the
    // band checks cannot pass for this frame. Serialized in the frame records so the release
    // validator recomputes the same checks; such a frame carries no band measurements.
    bool horizon_band_unsupported = false;
    // Supported night frame for which at least one horizon helper could not judge.
    bool horizon_band_unjudged = false;
    std::optional<WaterMeshHorizonFrame> water_mesh_horizon = std::nullopt;
    FrameDefectMetrics defects{};
    std::uint64_t precipitation_particles = 0; // Live rain, snow and splash particles.
    // Evaluate specks only with a non-empty analysis image, after weather is dry and rendered
    // precipitation has drained.
    bool bright_specks_evaluated() const;
    bool likely_bright_specks() const;
    // Set sun_elevation_degrees before recording the horizon helper results.
    void set_horizon_band(int width,
                          int height,
                          const HorizonGlowFrame& glow,
                          const HorizonRowStepMetrics& row_step);
    // Match overlay weather resolution and retain live rain, snow and impact splash counts.
    void set_rendered_weather(const WeatherRenderState& state,
                              WeatherType type,
                              float intensity,
                              std::size_t live_precipitation_particles);
};

struct CaptureVerdictResult {
    std::string json;
    CaptureVerdictStatus status = CaptureVerdictStatus::Unmeasured;
    int exit_code() const;
};

// GL-free, render-only run analysis. Never feeds simulation identity or saves.
class CaptureVerdict {
public:
    // Storage and all end-of-run scans are bounded to 10,000 scalar records.
    static constexpr std::size_t kMaxFrames = 10000;
    explicit CaptureVerdict(CaptureVerdictMode mode = CaptureVerdictMode::Timelapse);
    // O(1) amortized. Refusals retain accepted frames and latch an unmeasured check.
    bool append(const CaptureVerdictFrame& frame);
    void mark_unmeasured(std::string_view reason);
    void set_weather_pin(bool clear);
    CaptureVerdictResult evaluate() const;
    static std::string IncompleteRunJson(CaptureVerdictMode mode,
                                         std::string_view reason = "run did not complete");
    // Same-directory, exclusive, uniquely named staging; failed writes retain the previous
    // verdict and remove only their own staging file.
    static bool WriteJson(const std::filesystem::path& path, std::string_view json);

private:
    CaptureVerdictMode mode_;
    bool pin_clear_weather_ = false;
    std::vector<CaptureVerdictFrame> frames_;
    std::string refusal_;
};

} // namespace Luminumbra::Rendering
