#pragma once

#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

// Issue #1519 calibration: native 3840x1600 display RGB, 4x box downsample,
// comparing devel's flat storm deck with a barred deck. Clear sky is excluded.
inline constexpr double kSkyDeckMaxLowAnisotropy = 0.38;
inline constexpr double kSkyDeckMinHighContrast = 0.08;
inline constexpr double kSkyDeckMinCloudCoverage = 0.75;
inline constexpr double kSkyDeckGradientFloor = 0.02;
inline constexpr int kSkyDeckDownsample = 4;
inline constexpr int kSkyDeckMaxDimension = 4096;

struct SkyDeckMetrics {
    bool judged = false;
    bool horizon = false;
    double low_aniso = 0.0; // Applicable only to judged pitch-0 cells.
    double high_cv = 0.0;

    bool streaks() const {
        return judged && horizon && low_aniso > kSkyDeckMaxLowAnisotropy;
    }
    bool flat() const {
        return judged && high_cv < kSkyDeckMinHighContrast;
    }
};

inline constexpr bool SkyDeckExpected(bool storm, std::string_view angle, double cloud_coverage) {
    return storm && (angle == "yaw120" || angle == "yaw240" || angle == "up25") &&
           cloud_coverage >= kSkyDeckMinCloudCoverage &&
           cloud_coverage <= (std::numeric_limits<double>::max)();
}

inline bool SkyDeckMissed(const SkyDeckMetrics& metrics,
                          bool storm,
                          std::string_view angle,
                          double cloud_coverage) {
    return SkyDeckExpected(storm, angle, cloud_coverage) && !metrics.judged;
}

// GL-free capture helper, like WaterVisibilityMask: tightly packed, bottom-up
// RGB8 from glReadPixels, with Rec.709 luma in display-byte units (not linearized).
// Fractions preserve the calibrated framing: low [0.36,0.49), high [0.05,0.30)
// for pitch 0, high [0.05,0.60) for up25. Rows are counted FROM THE TOP after
// downsampling; incomplete right/bottom 4x4 blocks are discarded.
inline SkyDeckMetrics MeasureSkyDeck(std::span<const unsigned char> pixels,
                                     int width,
                                     int height,
                                     bool storm,
                                     std::string_view angle,
                                     double cloud_coverage) {
    const bool horizon = angle == "yaw120" || angle == "yaw240";
    if (!SkyDeckExpected(storm, angle, cloud_coverage) || width < 8 || height < 8 ||
        width > kSkyDeckMaxDimension || height > kSkyDeckMaxDimension) {
        return {};
    }
    const auto frame_width = static_cast<std::size_t>(width);
    const auto frame_height = static_cast<std::size_t>(height);
    // Bound input to 4096^2 RGB pixels and scratch to two rows of 1024 doubles.
    // Check by division before multiplying, including on 32-bit platforms.
    if (frame_width > pixels.size() / frame_height / 3u ||
        pixels.size() != frame_width * frame_height * 3u) {
        return {};
    }
    const int columns = width / kSkyDeckDownsample;
    const int rows = height / kSkyDeckDownsample;
    const int high_begin = rows * 5 / 100;
    const int high_end = rows * (horizon ? 30 : 60) / 100;
    const int low_begin = rows * 36 / 100;
    const int low_end = rows * 49 / 100;
    if (high_end - high_begin < 2 || (horizon && low_end - low_begin < 2)) {
        return {};
    }

    std::vector<double> previous(static_cast<std::size_t>(columns));
    std::vector<double> current(static_cast<std::size_t>(columns));
    double count = 0.0;
    double mean = 0.0;
    double squared_deviations = 0.0;
    double horizontal_gradient = 0.0;
    double vertical_gradient = 0.0;
    // At most 1024 rows x 1024 columns x 16 source pixels, only in judged cells.
    for (int row = high_begin; row < (horizon ? low_end : high_end); ++row) {
        const bool high = row < high_end;
        const bool low = horizon && row >= low_begin;
        if (!high && !low) {
            continue;
        }
        for (int column = 0; column < columns; ++column) {
            int red = 0;
            int green = 0;
            int blue = 0;
            for (int dy = 0; dy < kSkyDeckDownsample; ++dy) {
                const auto source_row =
                    static_cast<std::size_t>(height - 1 - (row * kSkyDeckDownsample + dy));
                for (int dx = 0; dx < kSkyDeckDownsample; ++dx) {
                    const auto source_column =
                        static_cast<std::size_t>(column * kSkyDeckDownsample + dx);
                    const std::size_t offset = (source_row * frame_width + source_column) * 3u;
                    red += pixels[offset];
                    green += pixels[offset + 1u];
                    blue += pixels[offset + 2u];
                }
            }
            const double luma = (0.2126 * red + 0.7152 * green + 0.0722 * blue) / 16.0;
            const auto index = static_cast<std::size_t>(column);
            current[index] = luma;
            if (high) {
                ++count;
                const double delta = luma - mean;
                mean += delta / count;
                squared_deviations += delta * (luma - mean);
            }
            if (low && column > 0) {
                horizontal_gradient += std::abs(luma - current[index - 1u]);
            }
            if (low && row > low_begin) {
                vertical_gradient += std::abs(luma - previous[index]);
            }
        }
        previous.swap(current);
    }
    SkyDeckMetrics result{.judged = true,
                          .horizon = horizon,
                          .low_aniso = 0.0,
                          .high_cv = std::sqrt(squared_deviations / count) / (mean + 1.0)};
    if (horizon) {
        const double mean_dx = horizontal_gradient / ((columns - 1.0) * (low_end - low_begin));
        const double mean_dy = vertical_gradient / (columns * (low_end - low_begin - 1.0));
        result.low_aniso = mean_dx / (mean_dy + kSkyDeckGradientFloor);
    }
    return result;
}

} // namespace Luminumbra::Rendering
