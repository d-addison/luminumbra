#include "luminumbra_client/rendering/SkyBandMetrics.h"

#include <gtest/gtest.h>

namespace Luminumbra::Rendering {
namespace {
constexpr int kWidth = 3840;
constexpr int kHeight = 1600;
// Ordered 4x4 dithering retains fractional display levels in RGB8 fixtures.
template<class Pixel>
std::vector<unsigned char> Frame(Pixel pixel) {
    std::vector<unsigned char> bytes(static_cast<std::size_t>(kWidth * kHeight * 3));
    for (int row = 0; row < kHeight; ++row) {
        for (int column = 0; column < kWidth; ++column) {
            const auto rgb = pixel(row / 4, column / 4);
            const double threshold = ((row % 4) * 4 + column % 4 + 0.5) / 16.0;
            for (std::size_t c = 0; c < 3; ++c) {
                const double value =
                    std::floor(rgb[c]) + (rgb[c] - std::floor(rgb[c]) > threshold ? 1 : 0);
                bytes[(static_cast<std::size_t>(kHeight - 1 - row) * kWidth +
                       static_cast<std::size_t>(column)) *
                          3 +
                      c] = static_cast<unsigned char>(value);
            }
        }
    }
    return bytes;
}
TEST(SkyBandMetrics, AuditGlowAndColouredTwilight) {
    const std::array<std::array<double, 3>, 6> excesses{
        {{0, 0, 0}, {1, 1, 0}, {3.5, 3.4, 2.6}, {8.7, 9.1, 8.5}, {17.2, 18.0, 17.1}, {20, 8, 2}}};
    for (std::size_t i = 0; i < excesses.size(); ++i) {
        const auto pixels = Frame([&](int row, int column) {
            std::array<double, 3> rgb{18.1, 23.9, 38.3};
            if (row >= 120 && row < 168 && column >= 360 && column < 480) {
                for (std::size_t c = 0; c < 3; ++c) {
                    rgb[c] += excesses[i][c];
                }
            }
            return rgb;
        });
        const auto result = MeasureHorizonGlow(pixels, kWidth, kHeight, 800);
        ASSERT_TRUE(result.judged);
        if (i >= 2) {
            EXPECT_TRUE(result.glow());
        } else {
            EXPECT_FALSE(result.glow());
        }
        if (i >= 2 && i <= 4) {
            EXPECT_TRUE(result.achromatic());
        } else {
            EXPECT_FALSE(result.achromatic());
        }
        for (std::size_t c = 0; c < 3; ++c) {
            EXPECT_NEAR(result.excess_rgb[c], excesses[i][c], 0.063);
        }
        EXPECT_NEAR(result.excess_luma, SkyBandDetail::Luma(excesses[i]), 0.063);
        if (i > 0) {
            EXPECT_DOUBLE_EQ(result.peak_column_fraction, 0.375);
        }
    }
}
TEST(SkyBandMetrics, SmoothRampHardStepAndBrightDeck) {
    for (const double jump : {0.0, 2.0, 12.0}) {
        const auto pixels = Frame([jump](int row, int) {
            const double value = 30.0 + 0.2 * (row - 120) + (row >= 180 ? jump : 0.0);
            return std::array<double, 3>{value, value, value};
        });
        const auto result = MeasureHorizonRowStep(pixels, kWidth, kHeight, 800);
        ASSERT_TRUE(result.judged);
        if (jump > 0.0) {
            EXPECT_TRUE(result.hard_step());
        } else {
            EXPECT_FALSE(result.hard_step());
        }
        if (jump == 0.0) {
            EXPECT_LE(result.worst_step_excess, 0.0);
        }
        if (jump == 2.0) {
            EXPECT_GT(result.worst_step_excess, 1.0);
        }
    }
    for (const double band : {0.0, 12.0}) {
        const auto pixels = Frame([band](int row, int) {
            const double value = 40.0 + (row >= 192 && row < 200 ? band : 0.0);
            return std::array<double, 3>{value, value, value};
        });
        const auto result = MeasureHorizonRowStep(pixels, kWidth, kHeight, 800);
        ASSERT_TRUE(result.judged);
        EXPECT_DOUBLE_EQ(result.bright_band_excess, band);
        if (band > 0.0) {
            EXPECT_TRUE(result.bright_band());
        } else {
            EXPECT_FALSE(result.bright_band());
        }
    }
}
TEST(SkyBandMetrics, RowMedianIgnoresPartialTerrain) {
    const auto pixels = Frame([](int row, int column) {
        const double value = column < 320 ? (row % 2 == 0 ? 10.0 : 100.0) : 40.0;
        return std::array<double, 3>{value, value, value};
    });
    const auto result = MeasureHorizonRowStep(pixels, kWidth, kHeight, 800);
    ASSERT_TRUE(result.judged);
    EXPECT_FALSE(result.hard_step());
    EXPECT_FALSE(result.bright_band());
    EXPECT_NEAR(result.worst_step_excess, -0.25, 1e-12);
    EXPECT_DOUBLE_EQ(result.bright_band_excess, 0.0);
}
TEST(SkyBandMetrics, AuroraSmoothPanelAndExactBound) {
    for (const double jump : {0.0, 6.0}) {
        const auto pixels = Frame([jump](int, int column) {
            const double value =
                40.0 + 3.0 * std::sin(column * 0.01) + (column >= 480 ? jump : 0.0);
            return std::array<double, 3>{value, value, value};
        });
        const auto result = MeasureAuroraColumnSteps(pixels, kWidth, kHeight);
        ASSERT_TRUE(result.judged);
        if (jump > 0.0) {
            EXPECT_TRUE(result.panel_steps());
        } else {
            EXPECT_FALSE(result.panel_steps());
        }
        if (jump > 0.0) {
            EXPECT_DOUBLE_EQ(result.worst_column_fraction, 0.5);
            EXPECT_GT(result.worst_step_excess, 4.0);
        } else {
            EXPECT_LE(result.worst_step_excess, 0.0);
        }
    }
    const auto pixels = Frame([](int, int column) {
        const double value = column >= 480 ? 41.5 : 40.0;
        return std::array<double, 3>{value, value, value};
    });
    const auto bound = MeasureAuroraColumnSteps(pixels, kWidth, kHeight);
    EXPECT_NEAR(bound.worst_step_excess, 1.0, 1e-12);
    EXPECT_FALSE(bound.panel_steps());
}
TEST(SkyBandMetrics, InputBoundsAndPerspectiveHorizon) {
    const std::vector<unsigned char> pixels(8 * 8 * 3, 10);
    for (const auto dimensions : {std::array{7, 8},
                                  std::array{8, 7},
                                  std::array{4097, 8},
                                  std::array{8, 4097},
                                  std::array{9, 8}}) {
        EXPECT_EQ(SkyBandDimensionsSupported(dimensions[0], dimensions[1]),
                  dimensions[0] == 9 && dimensions[1] == 8);
        EXPECT_FALSE(MeasureHorizonGlow(pixels, dimensions[0], dimensions[1], 4).judged);
        EXPECT_FALSE(MeasureHorizonRowStep(pixels, dimensions[0], dimensions[1], 4).judged);
        EXPECT_FALSE(MeasureAuroraColumnSteps(pixels, dimensions[0], dimensions[1]).judged);
    }
    const auto frame = Frame([](int, int) { return std::array<double, 3>{40, 40, 40}; });
    for (const double horizon : {-1.0, 0.0, 1601.0, std::numeric_limits<double>::quiet_NaN()}) {
        EXPECT_FALSE(MeasureHorizonGlow(frame, kWidth, kHeight, horizon).judged);
        EXPECT_FALSE(MeasureHorizonRowStep(frame, kWidth, kHeight, horizon).judged);
    }
    EXPECT_FALSE(
        MeasureHorizonGlow(std::span(frame.data(), frame.size() - 1), kWidth, kHeight, 800).judged);
    EXPECT_FALSE(
        MeasureHorizonRowStep(std::span(frame.data(), frame.size() - 1), kWidth, kHeight, 800)
            .judged);
    EXPECT_FALSE(
        MeasureAuroraColumnSteps(std::span(frame.data(), frame.size() - 1), kWidth, kHeight)
            .judged);
    auto extra = frame;
    extra.push_back(0);
    EXPECT_FALSE(MeasureHorizonGlow(extra, kWidth, kHeight, 800).judged);
    EXPECT_FALSE(MeasureHorizonRowStep(extra, kWidth, kHeight, 800).judged);
    EXPECT_FALSE(MeasureAuroraColumnSteps(extra, kWidth, kHeight).judged);
    const double pi = std::acos(-1.0);
    EXPECT_DOUBLE_EQ(HorizonRowFromTop(1600, pi / 2, 0), 800);
    EXPECT_NEAR(HorizonRowFromTop(1600, pi / 2, pi / 4), 1600, 1e-10);
    EXPECT_GT(HorizonRowFromTop(1600, pi / 2, pi / 3), 1600);
    EXPECT_TRUE(std::isnan(HorizonRowFromTop(1600, 0, 0)));
}
TEST(SkyBandMetrics, IncompleteRightAndBottomBlocksAreDiscarded) {
    constexpr int width = 65;
    constexpr int height = 83;
    std::vector<unsigned char> pixels(width * height * 3, 40);
    for (int row = 0; row < height; ++row) {
        for (int column = 0; column < width; ++column) {
            if (row >= 80 || column == 64) {
                const auto offset =
                    static_cast<std::size_t>(((height - 1 - row) * width + column) * 3);
                std::fill_n(pixels.begin() + static_cast<std::ptrdiff_t>(offset), 3, 255);
            }
        }
    }
    const auto glow = MeasureHorizonGlow(pixels, width, height, height);
    const auto step = MeasureHorizonRowStep(pixels, width, height, height);
    const auto aurora = MeasureAuroraColumnSteps(pixels, width, height);
    ASSERT_TRUE(glow.judged);
    ASSERT_TRUE(step.judged);
    ASSERT_TRUE(aurora.judged);
    EXPECT_FALSE(glow.glow());
    EXPECT_FALSE(step.hard_step());
    EXPECT_FALSE(step.bright_band());
    EXPECT_FALSE(aurora.panel_steps());
    EXPECT_DOUBLE_EQ(glow.excess_luma, 0.0);
    EXPECT_DOUBLE_EQ(step.bright_band_excess, 0.0);
}
} // namespace
} // namespace Luminumbra::Rendering
