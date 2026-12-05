#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {
// Provisional issue #1547 audit bounds; require confirmation on native captures.
inline constexpr double kHorizonGlowMaxExcessLuma = 2.0;
inline constexpr double kHorizonGlowAchromaticMaxChroma = 0.35;
inline constexpr double kHorizonRowStepMaxExcess = 0.75;
inline constexpr double kHorizonBrightBandMaxExcess = 10.0;
inline constexpr double kAuroraStepSlack = 0.5;
inline constexpr double kAuroraStepMaxExcess = 1.0;
// render_smoke_test WorstSingleRowStepExcess display-level slack.
inline constexpr double kHorizonStepSlack = 0.25;
// Issue #1547 glow definition and existing night/clear eligibility conventions.
inline constexpr double kHorizonGlowChromaLumaFloor = 1.0;
inline constexpr double kSkyBandNightSunElevationDegrees = -18.0;
inline constexpr double kSkyBandClearCloudCoverageMax = 0.6;
// Match MeasureSkyDeck's bounded RGB8 capture contract.
inline constexpr int kSkyBandMinDimension = 8;
inline constexpr int kSkyBandDownsample = 4;
inline constexpr int kSkyBandMaxDimension = 4096;
// Issue #1547 framing: horizon-relative audit windows and existing seam band.
inline constexpr double kHorizonBandTopFraction = 0.20;
inline constexpr double kHorizonGlowBottomFraction = 0.08;
inline constexpr int kHorizonGlowWindowDivisor = 8;
inline constexpr int kHorizonBrightBandRows = 8;
inline constexpr int kAuroraBandTopPercent = 2;
inline constexpr int kAuroraBandBottomPercent = 30;
// WorstSingleRowStepExcess in render_smoke_test uses +/-2 neighbouring steps.
inline constexpr std::size_t kSkyBandStepNeighbourRadius = 2;

struct HorizonGlowFrame {
    bool judged = false;
    std::array<double, 3> excess_rgb{};
    double excess_luma = 0.0;
    double chroma_ratio = 0.0;
    double peak_column_fraction = 0.0;
    bool glow() const {
        return judged && excess_luma > kHorizonGlowMaxExcessLuma;
    }
    bool achromatic() const {
        return glow() && chroma_ratio <= kHorizonGlowAchromaticMaxChroma;
    }
};
struct HorizonRowStepMetrics {
    bool judged = false;
    double worst_step_excess = 0.0;
    double bright_band_excess = 0.0;
    bool hard_step() const {
        return judged && worst_step_excess > kHorizonRowStepMaxExcess;
    }
    bool bright_band() const {
        return judged && bright_band_excess > kHorizonBrightBandMaxExcess;
    }
};
struct AuroraColumnMetrics {
    bool judged = false;
    double worst_step_excess = 0.0;
    double worst_column_fraction = 0.0;
    bool panel_steps() const {
        return judged && worst_step_excess > kAuroraStepMaxExcess;
    }
};

// Whether the band measurements can take a width x height capture at all.
inline bool SkyBandDimensionsSupported(int width, int height) {
    return width >= kSkyBandMinDimension && height >= kSkyBandMinDimension &&
           width <= kSkyBandMaxDimension && height <= kSkyBandMaxDimension;
}

namespace SkyBandDetail {
inline bool Valid(std::span<const unsigned char> pixels, int width, int height) {
    if (!SkyBandDimensionsSupported(width, height)) {
        return false;
    }
    const auto w = static_cast<std::size_t>(width);
    const auto h = static_cast<std::size_t>(height);
    return w <= pixels.size() / h / 3u && pixels.size() == w * h * 3u;
}
inline double Luma(const std::array<double, 3>& rgb) {
    return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
}
inline double Median(std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    const auto mid = values.size() / 2;
    return values.size() % 2 == 0 ? (values[mid - 1] + values[mid]) / 2.0 : values[mid];
}
// At most 16 source pixels per block, no scratch allocation.
inline std::array<double, 3>
Block(std::span<const unsigned char> pixels, int width, int height, int row, int column) {
    std::array<double, 3> result{};
    for (int dy = 0; dy < kSkyBandDownsample; ++dy) {
        for (int dx = 0; dx < kSkyBandDownsample; ++dx) {
            const auto offset = (static_cast<std::size_t>(height - 1 - (row * 4 + dy)) *
                                     static_cast<std::size_t>(width) +
                                 static_cast<std::size_t>(column * 4 + dx)) *
                                3u;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                result[channel] += pixels[offset + channel] / 16.0;
            }
        }
    }
    return result;
}
inline bool Window(
    int height, double horizon, double begin_fraction, double end_fraction, int& begin, int& end) {
    if (!std::isfinite(horizon) || horizon < 0.0 || horizon > height) {
        return false;
    }
    const double first = horizon - begin_fraction * height;
    const double last = horizon - end_fraction * height;
    if (first < 0.0 || last > height) {
        return false;
    }
    begin = static_cast<int>(first / 4.0);
    end = static_cast<int>(last / 4.0);
    return end <= height / 4 && end - begin >= 2;
}
struct Step {
    double excess;
    std::size_t position;
};
// Bounded by 1024 samples; exclude the candidate from its +/-2 neighbours.
inline Step WorstStep(std::span<const double> values, double slack) {
    Step result{-std::numeric_limits<double>::infinity(), 0};
    for (std::size_t i = 1; i < values.size(); ++i) {
        double neighbour = 0.0;
        const auto first = i > kSkyBandStepNeighbourRadius ? i - kSkyBandStepNeighbourRadius : 1;
        const auto last = std::min(i + kSkyBandStepNeighbourRadius, values.size() - 1);
        for (auto j = first; j <= last; ++j) {
            if (j != i) {
                neighbour = std::max(neighbour, std::abs(values[j] - values[j - 1]));
            }
        }
        const double excess = std::abs(values[i] - values[i - 1]) - (2.0 * neighbour + slack);
        if (excess > result.excess) {
            result = {excess, i};
        }
    }
    return result;
}
} // namespace SkyBandDetail

// Perspective eye-level direction: pitch up projects the horizon below centre.
inline double HorizonRowFromTop(int height, double vertical_fov_radians, double pitch_radians) {
    if (height <= 0 || !std::isfinite(vertical_fov_radians) || !std::isfinite(pitch_radians) ||
        vertical_fov_radians <= 0.0 || vertical_fov_radians >= std::acos(-1.0) ||
        std::abs(pitch_radians) >= std::acos(-1.0) / 2) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return height * 0.5 * (1.0 + std::tan(pitch_radians) / std::tan(vertical_fov_radians * 0.5));
}

inline HorizonGlowFrame MeasureHorizonGlow(std::span<const unsigned char> pixels,
                                           int width,
                                           int height,
                                           double horizon_row_from_top) {
    using namespace SkyBandDetail;
    int begin = 0;
    int end = 0;
    if (!Valid(pixels, width, height) || !Window(height,
                                                 horizon_row_from_top,
                                                 kHorizonBandTopFraction,
                                                 kHorizonGlowBottomFraction,
                                                 begin,
                                                 end)) {
        return {};
    }
    const int columns = width / 4;
    const int window = columns / kHorizonGlowWindowDivisor;
    if (window == 0) {
        return {};
    }
    // At most 1024 RGB columns plus one median scratch row; no full-frame copy.
    std::vector<std::array<double, 3>> means(static_cast<std::size_t>(columns));
    std::array<double, 3> reference{};
    std::vector<double> scratch(static_cast<std::size_t>(columns));
    for (int column = 0; column < columns; ++column) {
        for (int row = begin; row < end; ++row) {
            const auto block = Block(pixels, width, height, row, column);
            for (std::size_t c = 0; c < 3; ++c) {
                means[static_cast<std::size_t>(column)][c] += block[c];
            }
        }
    }
    for (auto& mean : means) {
        for (auto& channel : mean) {
            channel /= end - begin;
        }
    }
    for (std::size_t c = 0; c < 3; ++c) {
        for (std::size_t column = 0; column < means.size(); ++column) {
            scratch[column] = means[column][c];
        }
        reference[c] = Median(scratch);
    }
    std::array<double, 3> sum{};
    std::array<double, 3> peak{};
    double best = -1.0;
    int position = 0;
    for (int column = 0; column < columns; ++column) {
        for (std::size_t c = 0; c < 3; ++c) {
            sum[c] += means[static_cast<std::size_t>(column)][c];
            if (column >= window) {
                sum[c] -= means[static_cast<std::size_t>(column - window)][c];
            }
        }
        if (column + 1 >= window && Luma(sum) > best) {
            best = Luma(sum);
            peak = sum;
            position = column + 1 - window;
        }
    }
    HorizonGlowFrame result;
    result.judged = true;
    for (std::size_t c = 0; c < 3; ++c) {
        result.excess_rgb[c] = peak[c] / window - reference[c];
    }
    result.excess_luma = Luma(result.excess_rgb);
    result.chroma_ratio = (*std::max_element(result.excess_rgb.begin(), result.excess_rgb.end()) -
                           *std::min_element(result.excess_rgb.begin(), result.excess_rgb.end())) /
                          std::max(std::abs(result.excess_luma), kHorizonGlowChromaLumaFloor);
    result.peak_column_fraction = static_cast<double>(position) / columns;
    return result;
}
inline HorizonRowStepMetrics MeasureHorizonRowStep(std::span<const unsigned char> pixels,
                                                   int width,
                                                   int height,
                                                   double horizon_row_from_top) {
    using namespace SkyBandDetail;
    int begin = 0;
    int end = 0;
    if (!Valid(pixels, width, height) ||
        !Window(height, horizon_row_from_top, kHorizonBandTopFraction, 0.0, begin, end)) {
        return {};
    }
    std::vector<double> values;
    values.reserve(static_cast<std::size_t>(end - begin));
    std::vector<double> columns(static_cast<std::size_t>(width / 4));
    for (int row = begin; row < end; ++row) {
        for (int column = 0; column < width / 4; ++column) {
            columns[static_cast<std::size_t>(column)] =
                Luma(Block(pixels, width, height, row, column));
        }
        values.push_back(Median(columns));
    }
    const double excess = WorstStep(values, kHorizonStepSlack).excess;
    const double bottom = *std::max_element(
        values.end() - static_cast<std::ptrdiff_t>(std::min(
                           static_cast<std::size_t>(kHorizonBrightBandRows), values.size())),
        values.end());
    values.resize(values.size() / 2);
    return {true, excess, bottom - Median(values)};
}
inline AuroraColumnMetrics
MeasureAuroraColumnSteps(std::span<const unsigned char> pixels, int width, int height) {
    using namespace SkyBandDetail;
    if (!Valid(pixels, width, height)) {
        return {};
    }
    const int rows = height / 4;
    const int begin = rows * kAuroraBandTopPercent / 100;
    const int end = rows * kAuroraBandBottomPercent / 100;
    if (end <= begin) {
        return {};
    }
    std::vector<double> values(static_cast<std::size_t>(width / 4));
    for (int column = 0; column < width / 4; ++column) {
        for (int row = begin; row < end; ++row) {
            values[static_cast<std::size_t>(column)] +=
                Luma(Block(pixels, width, height, row, column));
        }
    }
    for (auto& value : values) {
        value /= end - begin;
    }
    const auto step = WorstStep(values, kAuroraStepSlack);
    return {
        true, step.excess, static_cast<double>(step.position) / static_cast<double>(values.size())};
}
} // namespace Luminumbra::Rendering
