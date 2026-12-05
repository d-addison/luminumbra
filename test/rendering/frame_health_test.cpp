#include "luminumbra_client/rendering/CaptureVerdict.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

struct Image {
    int width;
    int height;
    int factor;
    std::vector<unsigned char> rgb;

    Image(int columns, int rows, unsigned char background)
        : width(columns)
        , height(rows)
        , factor(rows == 1600 ? 2 : 1)
        , rgb(static_cast<std::size_t>(columns) * static_cast<std::size_t>(rows) * 3, background) {}

    void pixel(int x, int y, unsigned char value) {
        for (int dy = 0; dy < factor; ++dy) {
            for (int dx = 0; dx < factor; ++dx) {
                const auto index =
                    (static_cast<std::size_t>(y * factor + dy) * static_cast<std::size_t>(width) +
                     static_cast<std::size_t>(x * factor + dx)) *
                    3;
                std::fill_n(rgb.begin() + static_cast<std::ptrdiff_t>(index), 3, value);
            }
        }
    }

    FrameHealthReport analyze() const {
        return AnalyzeFrameHealth(width, height, rgb);
    }

    void triangle(int tip, int center, bool edge = true) {
        const int last = edge ? width / factor - 1 : tip + 19;
        for (int x = tip; x <= last; ++x) {
            const int radius = (x - tip) / 2;
            for (int y = center - radius; y <= center + radius; ++y) {
                pixel(x, y, 0);
            }
        }
    }
};

void ExpectNoEdge(const FrameHealthReport& report) {
    const auto& edge = report.defects.edge_black;
    EXPECT_FALSE(report.defects.likely_edge_black_wedge());
    EXPECT_EQ(edge.pixels, 0);
    EXPECT_DOUBLE_EQ(edge.fraction, 0.0);
    EXPECT_DOUBLE_EQ(edge.ring_luma, 0.0);
    EXPECT_EQ((std::array{edge.x0, edge.y0, edge.x1, edge.y1}), (std::array{0, 0, 0, 0}));
    EXPECT_FALSE(edge.left || edge.right || edge.top || edge.bottom);
}

TEST(FrameHealth, EdgeTriangleAndDarkGroundExclusionsAtBothAnalysisScales) {
    for (const auto dimensions : {std::array{960, 400}, std::array{3840, 1600}}) {
        Image image(dimensions[0], dimensions[1], 100);
        SCOPED_TRACE(image.width);
        ExpectNoEdge(image.analyze());
        const int columns = image.width / image.factor;
        const int center = image.height / image.factor / 2;
        image.triangle(columns - 20, center);
        const auto report = image.analyze();
        ASSERT_TRUE(report.ok);
        const auto& metrics = report.defects;
        const auto& edge = metrics.edge_black;
        EXPECT_TRUE(metrics.likely_edge_black_wedge());
        EXPECT_EQ(edge.pixels, 200);
        EXPECT_DOUBLE_EQ(edge.fraction, 200.0 / (metrics.analysis_width * metrics.analysis_height));
        EXPECT_EQ(edge.x0, columns - 20);
        EXPECT_EQ(edge.x1, columns - 1);
        EXPECT_EQ(edge.y0, center - 9);
        EXPECT_EQ(edge.y1, center + 9);
        EXPECT_TRUE(edge.right);
        EXPECT_FALSE(edge.left || edge.top || edge.bottom);
        EXPECT_NEAR(edge.ring_luma, 100.0 / 255.0, 1e-12);
        EXPECT_FALSE(report.verdict.anomalous);
        EXPECT_EQ(FrameHealthToJson(report), FrameHealthToJson(image.analyze()));
        const auto json = nlohmann::json::parse(FrameHealthToJson(report));
        EXPECT_EQ(json.at("schema"), "luminumbra.frame_health.v1");
        EXPECT_EQ(json.at("edge_black").at("pixels"), 200);
        EXPECT_TRUE(json.at("verdict").at("likely_edge_black_wedge"));

        Image interior(image.width, image.height, 100);
        interior.triangle(columns / 2, center, false);
        ExpectNoEdge(interior.analyze());
        Image dark(image.width, image.height, 10);
        for (int y = dark.height / dark.factor - 10; y < dark.height / dark.factor; ++y) {
            for (int x = columns / 2; x < columns / 2 + 20; ++x) {
                dark.pixel(x, y, 0);
            }
        }
        ExpectNoEdge(dark.analyze());
        Image night(image.width, image.height, 100);
        for (int y = center; y < night.height / night.factor; ++y) {
            for (int x = 0; x < columns; ++x) {
                night.pixel(x, y, 0);
            }
        }
        ExpectNoEdge(night.analyze());
        Image tiny(image.width, image.height, 100);
        tiny.pixel(columns - 1, center, 0);
        ExpectNoEdge(tiny.analyze());
    }
}

TEST(FrameHealth, ConnectivityRingAndLargestComponentUseSpecifiedRules) {
    Image image(100, 100, 51);
    image.pixel(99, 30, 8);
    image.pixel(98, 30, 8);
    image.pixel(0, 70, 0);
    const auto report = image.analyze();
    EXPECT_EQ(report.defects.edge_black.pixels, 2);
    EXPECT_TRUE(report.defects.edge_black.right);
    // A single border pixel has exactly fifteen pixels in its clipped three-step ring.
    Image ring(100, 100, 0);
    for (int y = 47; y <= 53; ++y) {
        for (int x = 96; x < 100; ++x) {
            ring.pixel(x, y, 255);
        }
    }
    ring.pixel(99, 50, 0);
    const auto measured = ring.analyze();
    EXPECT_EQ(measured.defects.edge_black.pixels, 1);
    EXPECT_DOUBLE_EQ(measured.defects.edge_black.ring_luma, 1.0);
    Image diagonal(100, 100, 100);
    diagonal.pixel(99, 50, 0);
    diagonal.pixel(98, 51, 0);
    EXPECT_EQ(diagonal.analyze().defects.edge_black.pixels, 1);
}

TEST(FrameHealth, EdgeBordersAndAveragedChannelThreshold) {
    for (const auto point :
         {std::array{0, 50}, std::array{99, 50}, std::array{50, 0}, std::array{50, 99}}) {
        Image image(100, 100, 100);
        image.pixel(point[0], point[1], 0);
        const auto report = image.analyze();
        const auto& edge = report.defects.edge_black;
        EXPECT_EQ(edge.pixels, 1);
        EXPECT_EQ(edge.left, point[0] == 0);
        EXPECT_EQ(edge.right, point[0] == 99);
        EXPECT_EQ(edge.top, point[1] == 0);
        EXPECT_EQ(edge.bottom, point[1] == 99);
    }
    Image averaged(960, 1600, 100);
    // Two source pixels at 0 and two at 16 average to the inclusive byte threshold.
    for (int y = 600; y < 620; ++y) {
        for (int x = 940; x < 960; ++x) {
            const auto index =
                (static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)) * 3;
            std::fill_n(
                averaged.rgb.begin() + static_cast<std::ptrdiff_t>(index), 3, y % 2 == 0 ? 0 : 16);
        }
    }
    EXPECT_EQ(averaged.analyze().defects.edge_black.pixels, 100);
    for (int y = 601; y < 620; y += 2) {
        for (int x = 940; x < 960; ++x) {
            const auto index =
                (static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)) * 3;
            averaged.rgb[index] = 17;
        }
    }
    ExpectNoEdge(averaged.analyze());
}

TEST(FrameHealth, BrightComponentsAndWeatherGatingAtBothAnalysisScales) {
    for (const auto dimensions : {std::array{960, 400}, std::array{3840, 1600}}) {
        for (const auto background : std::array<unsigned char, 2>{0, 90}) {
            Image image(dimensions[0], dimensions[1], background);
            EXPECT_EQ(image.analyze().defects.bright_speck_count, 0);
            for (int dot = 0; dot < 20; ++dot) {
                const int extent = 2 + dot % 3;
                for (int dy = 0; dy < extent; ++dy) {
                    for (int dx = 0; dx < extent; ++dx) {
                        image.pixel(20 + dot * 30 + dx, 40 + dy, 255);
                    }
                }
            }
            const auto report = image.analyze();
            EXPECT_EQ(report.defects.bright_speck_count, 20);
            EXPECT_DOUBLE_EQ(report.defects.brightest_speck_luma, 1.0);
            EXPECT_DOUBLE_EQ(report.defects.bright_speck_per_megapixel,
                             20e6 /
                                 (report.defects.analysis_width * report.defects.analysis_height));
            const auto dry_json = nlohmann::json::parse(FrameHealthToJson(report, true));
            EXPECT_TRUE(dry_json.at("verdict").at("likely_bright_specks"));
            const auto unknown_json = nlohmann::json::parse(FrameHealthToJson(report));
            EXPECT_FALSE(unknown_json.at("verdict").at("likely_bright_specks"));
            EXPECT_FALSE(unknown_json.at("bright_specks").at("evaluated"));
            CaptureVerdictFrame frame;
            frame.defects = report.defects;
            EXPECT_TRUE(frame.bright_specks_evaluated());
            EXPECT_TRUE(frame.likely_bright_specks());
            CaptureVerdict dry(CaptureVerdictMode::Survey);
            ASSERT_TRUE(dry.append(frame));
            EXPECT_EQ(dry.evaluate().status, CaptureVerdictStatus::Fail);
            for (int weather = 0; weather < 3; ++weather) {
                auto wet = frame;
                if (weather == 0) {
                    wet.rain_intensity = 0.1;
                } else if (weather == 1) {
                    wet.storm_intensity = 0.1;
                } else {
                    wet.weather_intensity = 0.1;
                }
                EXPECT_FALSE(wet.bright_specks_evaluated());
                EXPECT_FALSE(wet.likely_bright_specks());
                CaptureVerdict rainy(CaptureVerdictMode::Survey);
                ASSERT_TRUE(rainy.append(wet));
                const auto json = nlohmann::json::parse(rainy.evaluate().json);
                const auto& record = json.at("frame_records").at(0);
                EXPECT_EQ(record.at("bright_specks").at("count"), 20);
                EXPECT_FALSE(record.at("bright_specks").at("evaluated"));
                EXPECT_FALSE(record.at("frame_health_flags").at("likely_bright_specks"));
            }
            EXPECT_EQ(FrameHealthToJson(report), FrameHealthToJson(image.analyze()));
        }
    }
}

TEST(FrameHealth, SpecksRejectHardEdgesAndLargeBrightDisc) {
    Image edge(100, 100, 60);
    for (int y = 0; y < 100; ++y) {
        for (int x = 50; x < 100; ++x) {
            edge.pixel(x, y, 140);
        }
    }
    edge.pixel(49, 50, 255);
    EXPECT_EQ(edge.analyze().defects.bright_speck_count, 0);
    // A raised, broad disc has a textured annulus or a component exceeding the area bound.
    Image disc(100, 100, 60);
    for (int y = 30; y <= 70; ++y) {
        for (int x = 30; x <= 70; ++x) {
            if ((x - 50) * (x - 50) + (y - 50) * (y - 50) <= 400) {
                disc.pixel(x, y, 255);
            }
        }
    }
    EXPECT_EQ(disc.analyze().defects.bright_speck_count, 0);
    Image corners(100, 100, 60);
    for (const auto point :
         {std::array{0, 0}, std::array{99, 0}, std::array{0, 99}, std::array{99, 99}}) {
        corners.pixel(point[0], point[1], 255);
    }
    EXPECT_EQ(corners.analyze().defects.bright_speck_count, 4);
}

TEST(FrameHealth, SpecksUseEightConnectivityAndInclusiveLuma) {
    Image image(100, 100, 60);
    image.pixel(40, 40, 153);
    image.pixel(41, 41, 255);
    const auto report = image.analyze();
    EXPECT_EQ(report.defects.bright_speck_count, 1);
    EXPECT_DOUBLE_EQ(report.defects.brightest_speck_luma, 1.0);
    image.pixel(41, 41, 60);
    const auto threshold = image.analyze();
    EXPECT_EQ(threshold.defects.bright_speck_count, 1);
    EXPECT_NEAR(threshold.defects.brightest_speck_luma, 0.6, 1e-12);
    image.pixel(40, 40, 152);
    EXPECT_EQ(image.analyze().defects.bright_speck_count, 0);
}

TEST(FrameHealth, InvalidBuffersAndDegenerateDimensionsRemainSafe) {
    EXPECT_FALSE(AnalyzeFrameHealth(0, 1, {}).ok);
    EXPECT_FALSE(AnalyzeFrameHealth(1, -1, {}).ok);
    EXPECT_FALSE(AnalyzeFrameHealth(100, 100, {0, 0, 0}).ok);
    EXPECT_FALSE(
        AnalyzeFrameHealth(std::numeric_limits<int>::max(), std::numeric_limits<int>::max(), {})
            .ok);
    const auto narrow_frame = AnalyzeFrameHealth(1, 1600, std::vector<unsigned char>(4800, 100));
    EXPECT_TRUE(narrow_frame.ok);
    EXPECT_EQ(narrow_frame.defects.analysis_width, 0);
    EXPECT_EQ(narrow_frame.defects.analysis_height, 0);
    const auto single = AnalyzeFrameHealth(1, 1, {255, 255, 255});
    EXPECT_TRUE(single.ok);
    EXPECT_EQ(single.defects.bright_speck_count, 0);
    Image remainder(963, 1600, 100);
    for (int y = 0; y < remainder.height; ++y) {
        const auto index =
            (static_cast<std::size_t>(y) * static_cast<std::size_t>(remainder.width) +
             static_cast<std::size_t>(remainder.width) - 1) *
            3;
        std::fill_n(remainder.rgb.begin() + static_cast<std::ptrdiff_t>(index), 3, 0);
    }
    const auto report = remainder.analyze();
    EXPECT_EQ(report.defects.analysis_width, 481);
    EXPECT_EQ(report.defects.analysis_height, 800);
    ExpectNoEdge(report);
}

TEST(FrameHealth, EveryMetricStaysFiniteAndAcceptedOnDegenerateSizes) {
    const auto check = [](int width, int height, const std::vector<unsigned char>& rgb) {
        const auto report = AnalyzeFrameHealth(width, height, rgb);
        ASSERT_TRUE(report.ok);
        for (const double metric : {report.ground_band_mean_luminance,
                                    report.mean_luminance,
                                    report.max_luminance,
                                    report.black_fraction,
                                    report.white_fraction,
                                    report.gbuffer_coverage,
                                    report.albedo_mean_luminance,
                                    report.defects.edge_black.fraction,
                                    report.defects.edge_black.ring_luma,
                                    report.defects.bright_speck_per_megapixel,
                                    report.defects.brightest_speck_luma}) {
            EXPECT_TRUE(std::isfinite(metric));
        }
        for (const auto& bucket : report.histogram) {
            EXPECT_TRUE(std::isfinite(bucket.lo));
            EXPECT_TRUE(std::isfinite(bucket.hi));
            EXPECT_TRUE(std::isfinite(bucket.fraction));
        }
        const auto json = nlohmann::json::parse(FrameHealthToJson(report));
        const auto no_null = [](const auto& self, const nlohmann::json& node) -> void {
            EXPECT_FALSE(node.is_null());
            if (node.is_structured()) {
                for (const auto& child : node) {
                    self(self, child);
                }
            }
        };
        no_null(no_null, json);
        CaptureVerdict verdict(CaptureVerdictMode::Survey);
        ASSERT_TRUE(verdict.append(
            CaptureVerdictFrame{.frame_health = report.verdict, .defects = report.defects}));
    };
    for (const auto size : {std::array{1, 1},
                            std::array{1, 2},
                            std::array{2, 1},
                            std::array{1, 1600},
                            std::array{1600, 1},
                            std::array{2, 1600},
                            std::array{1, 2400},
                            std::array{799, 1},
                            std::array{1, 801},
                            std::array{3, 3},
                            std::array{5, 1601}}) {
        SCOPED_TRACE(::testing::Message() << size[0] << "x" << size[1]);
        // The listed dimensions bound each RGB buffer to 24,015 bytes.
        std::vector<unsigned char> rgb(static_cast<std::size_t>(size[0]) *
                                       static_cast<std::size_t>(size[1]) * 3);
        for (std::size_t index = 0; index < rgb.size(); ++index) {
            rgb[index] = static_cast<unsigned char>((index * 73 + 19) % 256);
        }
        check(size[0], size[1], rgb);
        for (const unsigned char value : std::array<unsigned char, 2>{255, 0}) {
            std::fill(rgb.begin(), rgb.end(), value);
            check(size[0], size[1], rgb);
        }
    }
}

} // namespace
} // namespace Luminumbra::Rendering
