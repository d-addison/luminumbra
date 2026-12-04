#include "luminumbra_client/rendering/SkyDeckMetrics.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;

constexpr int kWidth = 3840;
constexpr int kHeight = 1600;
enum class Deck {
    Flat,
    Bars,
    Structured
};

double NoiseLattice(std::uint32_t x, std::uint32_t y) {
    std::uint32_t bits = x * 374761393u + y * 668265263u + 0x1519u;
    bits = (bits ^ (bits >> 13u)) * 1274126177u;
    bits ^= bits >> 16u;
    return static_cast<double>(bits & 0xffffu) / 32767.5 - 1.0;
}

double ValueNoise(double x, double y) {
    const auto ix = static_cast<std::uint32_t>(x);
    const auto iy = static_cast<std::uint32_t>(y);
    const double fx = x - ix;
    const double fy = y - iy;
    const double sx = fx * fx * (3.0 - 2.0 * fx);
    const double sy = fy * fy * (3.0 - 2.0 * fy);
    const double top = std::lerp(NoiseLattice(ix, iy), NoiseLattice(ix + 1u, iy), sx);
    const double bottom = std::lerp(NoiseLattice(ix, iy + 1u), NoiseLattice(ix + 1u, iy + 1u), sx);
    return std::lerp(top, bottom, sy);
}

// Seeded four-octave fbm, 480px x wavelength versus 120px y wavelength.
double DeckNoise(int x, int y) {
    double value = 0.0;
    double amplitude = 1.0;
    double frequency = 1.0;
    for (int octave = 0; octave < 4; ++octave) {
        value += amplitude * ValueNoise(x * frequency / 480.0, y * frequency / 120.0);
        amplitude *= 0.5;
        frequency *= 2.0;
    }
    return value;
}

// Native RGB memory order, with the horizon at top-down row 800. Each 4x4
// block contains balanced 1-LSB dither. The bright ground also detects an
// accidental bottom-up interpretation of the calibrated sky bands.
std::vector<unsigned char> Frame(Deck deck) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(kWidth) * kHeight * 3u);
    for (int y = 0; y < kHeight; y += 4) {
        for (int x = 0; x < kWidth; x += 4) {
            int level = y < kHeight / 2 ? 96 : 220;
            if (y < kHeight / 2 && deck == Deck::Structured) {
                level = static_cast<int>(std::lround(96.0 + 50.0 * DeckNoise(x, y)));
            }
            if (deck == Deck::Bars && y >= kHeight * 36 / 100 && y < kHeight * 49 / 100) {
                level += ((x / 120) % 2) * 15;
            }
            for (int dy = 0; dy < 4; ++dy) {
                for (int dx = 0; dx < 4; ++dx) {
                    const auto offset = (static_cast<std::size_t>(kHeight - 1 - y - dy) * kWidth +
                                         static_cast<std::size_t>(x + dx)) *
                                        3u;
                    const auto value =
                        static_cast<unsigned char>(std::clamp(level + ((dx + dy) % 2), 0, 255));
                    std::fill_n(pixels.begin() + static_cast<std::ptrdiff_t>(offset), 3, value);
                }
            }
        }
    }
    return pixels;
}

TEST(SkyDeckMetrics, FlatDitheredStormIsFlatWithoutStreaks) {
    const auto pixels = Frame(Deck::Flat);
    for (const std::string_view angle : {"yaw120", "yaw240"}) {
        const auto score = MeasureSkyDeck(pixels, kWidth, kHeight, true, angle, 0.85);
        EXPECT_TRUE(score.judged);
        EXPECT_TRUE(score.flat());
        EXPECT_FALSE(score.streaks());
        EXPECT_NEAR(score.high_cv, 0.0, 1e-10);
        EXPECT_NEAR(score.low_aniso, 0.0, 1e-10);
    }
}

TEST(SkyDeckMetrics, VerticalBarsAboveHorizonAreStreaks) {
    const auto pixels = Frame(Deck::Bars);
    const auto score = MeasureSkyDeck(pixels, kWidth, kHeight, true, "yaw120", 0.85);
    EXPECT_TRUE(score.judged);
    EXPECT_TRUE(score.streaks()) << score.low_aniso;
    EXPECT_NEAR(score.low_aniso, 24.244004171, 1e-8);
    EXPECT_TRUE(score.flat()); // The high band is still the same featureless deck.
}

TEST(SkyDeckMetrics, HorizontallyStretchedFbmPassesBothChecks) {
    const auto pixels = Frame(Deck::Structured);
    const auto score = MeasureSkyDeck(pixels, kWidth, kHeight, true, "yaw240", 0.85);
    EXPECT_TRUE(score.judged);
    EXPECT_FALSE(score.flat()) << score.high_cv;
    EXPECT_FALSE(score.streaks()) << score.low_aniso;
    EXPECT_NEAR(score.high_cv, 0.238954404, 1e-4);
    EXPECT_NEAR(score.low_aniso, 0.267713972, 1e-4);
}

TEST(SkyDeckMetrics, ContrastUsesRec709DisplayByteLuminance) {
    auto pixels = Frame(Deck::Flat);
    for (std::size_t offset = 0; offset < pixels.size(); offset += 3u) {
        const bool left = (offset / 3u) % kWidth < kWidth / 2;
        pixels[offset] = left ? 128 : 0;
        pixels[offset + 1u] = left ? 0 : 128;
        pixels[offset + 2u] = 0;
    }
    const auto score = MeasureSkyDeck(pixels, kWidth, kHeight, true, "yaw120", 0.85);
    const double red_luma = 0.2126 * 128.0;
    const double green_luma = 0.7152 * 128.0;
    const double expected = (green_luma - red_luma) / (green_luma + red_luma + 2.0);
    EXPECT_TRUE(score.judged);
    EXPECT_NEAR(score.high_cv, expected, 1e-10);
}

TEST(SkyDeckMetrics, Up25UsesTheExtendedHighBandAndNeverFlagsStreaks) {
    auto pixels = Frame(Deck::Bars);
    // Low bars must not be streak-judged in this pitched-up framing.
    const auto extended = MeasureSkyDeck(pixels, kWidth, kHeight, true, "up25", 0.85);
    EXPECT_TRUE(extended.judged);
    EXPECT_FALSE(extended.horizon);
    EXPECT_FALSE(extended.flat()); // Bright rows 0.50-0.60h enter the extended band.
    EXPECT_FALSE(extended.streaks());
    std::fill(pixels.begin(), pixels.end(), 96);
    const auto flat = MeasureSkyDeck(pixels, kWidth, kHeight, true, "up25", 0.85);
    EXPECT_TRUE(flat.judged);
    EXPECT_TRUE(flat.flat());
    EXPECT_FALSE(flat.streaks());
}

TEST(SkyDeckMetrics, BoundsAreStrictAndUnjudgedMetricsCannotFail) {
    SkyDeckMetrics score{.judged = true,
                         .horizon = true,
                         .low_aniso = kSkyDeckMaxLowAnisotropy,
                         .high_cv = kSkyDeckMinHighContrast};
    EXPECT_FALSE(score.streaks());
    EXPECT_FALSE(score.flat());
    score.low_aniso = std::nextafter(kSkyDeckMaxLowAnisotropy, 1.0);
    score.high_cv = std::nextafter(kSkyDeckMinHighContrast, 0.0);
    EXPECT_TRUE(score.streaks());
    EXPECT_TRUE(score.flat());
    score.horizon = false;
    EXPECT_FALSE(score.streaks());
    score.judged = false;
    EXPECT_FALSE(score.streaks());
    EXPECT_FALSE(score.flat());
}

TEST(SkyDeckMetrics, OnlyCoveredStormCellsAtSelectedAnglesAreJudged) {
    static_assert(SkyDeckExpected(true, "yaw120", 0.85));
    static_assert(!SkyDeckExpected(true, "yaw120", std::numeric_limits<double>::infinity()));
    const auto pixels = Frame(Deck::Flat);
    for (const std::string_view angle :
         {"yaw000", "yaw120", "yaw240", "up25", "down35", "water", "unknown", ""}) {
        SCOPED_TRACE(angle);
        const bool selected = angle == "yaw120" || angle == "yaw240" || angle == "up25";
        for (const bool storm : {false, true}) {
            for (const double coverage : {-0.1,
                                          0.0,
                                          0.74,
                                          std::nextafter(0.75, 0.0),
                                          0.75,
                                          0.85,
                                          1.0,
                                          1.01,
                                          std::numeric_limits<double>::quiet_NaN(),
                                          std::numeric_limits<double>::infinity()}) {
                SCOPED_TRACE(coverage);
                const auto score = MeasureSkyDeck(pixels, kWidth, kHeight, storm, angle, coverage);
                const bool expected =
                    storm && selected && std::isfinite(coverage) && coverage >= 0.75;
                EXPECT_EQ(SkyDeckExpected(storm, angle, coverage), expected);
                EXPECT_EQ(score.judged, expected);
                EXPECT_FALSE(SkyDeckMissed(score, storm, angle, coverage));
                if (!expected) {
                    EXPECT_FALSE(score.streaks());
                    EXPECT_FALSE(score.flat());
                }
            }
        }
    }
}

TEST(SkyDeckMetrics, InvalidDimensionsAndPartialOrExtraBuffersAreNotJudged) {
    const std::array<unsigned char, 192> tiny{};
    const auto check = [](std::span<const unsigned char> pixels, int width, int height) {
        const auto score = MeasureSkyDeck(pixels, width, height, true, "yaw120", 0.85);
        EXPECT_FALSE(score.judged);
        EXPECT_TRUE(SkyDeckMissed(score, true, "yaw120", 0.85));
        EXPECT_FALSE(score.streaks());
        EXPECT_FALSE(score.flat());
    };
    check({}, kWidth, kHeight);
    check(tiny, kWidth, kHeight);
    check(tiny, 8, 8); // Complete RGB, too few downsampled band rows.
    EXPECT_FALSE(MeasureSkyDeck(tiny, 8, 8, true, "up25", 0.85).judged);
    const std::array<unsigned char, 8 * 28 * 3> short_band{};
    check(short_band, 8, 28); // High band fits, but low band has only one row.
    check(tiny, 0, 8);
    check(tiny, 8, 0);
    check(tiny, -1, 8);
    check(tiny, 8, -1);
    check(tiny, 7, 8);
    check(tiny, 8, 7);
    check(tiny, kSkyDeckMaxDimension + 1, 8);
    check(tiny, 8, kSkyDeckMaxDimension + 1);
    check(tiny, std::numeric_limits<int>::max(), std::numeric_limits<int>::max());
    auto pixels = Frame(Deck::Flat);
    pixels.pop_back();
    check(pixels, kWidth, kHeight);
    pixels.push_back(96);
    pixels.push_back(96);
    check(pixels, kWidth, kHeight);
}

TEST(SkyDeckMetrics, ExpectedCellsWithOversizedOrMismatchedFramesAreMissed) {
    // Bound the test buffer to 4100 x 64 RGB pixels for both orientations.
    const std::vector<unsigned char> pixels(4100u * 64u * 3u, 96);
    for (const auto dimensions : {std::array{4100, 64}, std::array{64, 4100}, std::array{64, 64}}) {
        const auto score =
            MeasureSkyDeck(pixels, dimensions[0], dimensions[1], true, "yaw120", 0.85);
        EXPECT_FALSE(score.judged);
        EXPECT_TRUE(SkyDeckExpected(true, "yaw120", 0.85));
        EXPECT_TRUE(SkyDeckMissed(score, true, "yaw120", 0.85));
    }
    for (const bool storm : {false, true}) {
        for (const std::string_view angle : {"yaw120", "down35"}) {
            for (const double coverage : {0.74, 0.85}) {
                const auto score = MeasureSkyDeck(pixels, 4100, 64, storm, angle, coverage);
                const bool expected = storm && angle == "yaw120" && coverage >= 0.75;
                EXPECT_EQ(SkyDeckMissed(score, storm, angle, coverage), expected);
            }
        }
    }
}

TEST(SkyDeckMetrics, NonMultipleDimensionsDiscardIncompleteBlocks) {
    constexpr int width = 11;
    constexpr int height = 103;
    std::vector<unsigned char> pixels(width * height * 3u, 96);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (x >= 8 || y < 3) { // Discarded right columns and bottom-up bottom rows.
                const auto offset = static_cast<std::size_t>((y * width + x) * 3);
                std::fill_n(pixels.begin() + static_cast<std::ptrdiff_t>(offset), 3, 255);
            }
        }
    }
    const auto score = MeasureSkyDeck(pixels, width, height, true, "yaw120", 0.85);
    EXPECT_TRUE(score.judged);
    EXPECT_TRUE(score.flat());
    EXPECT_FALSE(score.streaks());
    EXPECT_NEAR(score.high_cv, 0.0, 1e-10);
}

} // namespace
