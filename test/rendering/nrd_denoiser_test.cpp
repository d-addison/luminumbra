#include "luminumbra_client/rendering/HybridRtReflections.h"
#include "luminumbra_client/rendering/HybridRtShadows.h"
#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/NrdDenoiser.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <random>
#include <vector>

#include <glm/geometric.hpp>

namespace {

using namespace Luminumbra::Rendering;

NrdPixel Sample(float value) {
    NrdPixel sample;
    sample.value = glm::vec3(value);
    sample.surface.depth = 0.5F;
    sample.surface.roughness = 0.3F;
    sample.surface.penumbra_px = 2.0F;
    sample.history_valid = true;
    return sample;
}

// A foreground receiver moves one pixel right per frame. The uncovered strip has
// no correspondence, while the leading edge must fetch the old foreground by motion.
void CheckMovingCapture(NrdSignal signal) {
    constexpr int kWidth = 40;
    constexpr int kHeight = 64;
    constexpr int kFrames = 16;
    constexpr int kBarWidth = 12;
    constexpr double kNoiseLimit = 0.10;
    constexpr double kTrailLimit = 0.04;
    constexpr std::size_t kPixels = kWidth * kHeight;
    const bool shadow = signal == NrdSignal::Shadow;
    NrdDenoiser filtered(signal);
    NrdDenoiser bypass(signal);
    std::minstd_rand noise(973U);
    std::vector<NrdPixel> samples(kPixels);
    std::vector<glm::vec3> truth(kPixels);
    double raw_error = 0.0;
    double filtered_error = 0.0;
    double frame_only_error = 0.0;
    double trail = 0.0;
    for (int t = 0; t < kFrames; ++t) {
        const int left = 4 + t;
        const auto jitter = Motion::JitterPixels(static_cast<unsigned>(t));
        const auto previous_jitter =
            Motion::JitterPixels(static_cast<unsigned>(std::max(t - 1, 0)));
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                const auto index = static_cast<std::size_t>(y * kWidth + x);
                const bool moving = x >= left && x < left + kBarWidth;
                auto& sample = samples[index];
                sample = Sample(0.0F);
                sample.surface.depth = moving ? 0.8F : 0.4F;
                sample.history_valid = t > 0 && x != left - 1;
                const glm::dvec2 current(x + 0.5, y + 0.5);
                const auto previous = current - glm::dvec2(moving ? 1.0 : 0.0, 0.0);
                sample.motion_px = Motion::VectorPixels(
                    {current + jitter, jitter}, {previous + previous_jitter, previous_jitter});
                truth[index] =
                    shadow ? glm::vec3(moving ? 0.25F : 0.75F)
                           : (moving ? glm::vec3(1.8F, 0.6F, 0.4F) : glm::vec3(0.3F, 0.8F, 1.2F));
                const float perturbation = (noise() & 1U) == 0U ? -0.2F : 0.2F;
                const auto noisy = truth[index] + perturbation;
                if (shadow) {
                    HybridShadowResult result;
                    result.source = ShadowSource::ReferenceRay;
                    result.transmission = noisy;
                    sample.SetShadow(result, 2.0F);
                } else {
                    HybridReflectionResult result;
                    result.rt_weight = 0.75F;
                    result.color = noisy;
                    sample.SetReflection(result);
                }
            }
        }

        const NrdFrame frame{{kWidth, kHeight}, samples};
        const auto raw = bypass.Resolve({frame.size, samples, {}, true});
        const auto denoised = filtered.Resolve(frame);
        const auto cold = NrdDenoiser(signal).Resolve(frame);
        ASSERT_EQ(raw.pixels.size(), kPixels);
        ASSERT_EQ(denoised.pixels.size(), kPixels);
        ASSERT_EQ(cold.pixels.size(), kPixels);
        EXPECT_DOUBLE_EQ(raw.metrics.input_variance, raw.metrics.output_variance);
        EXPECT_DOUBLE_EQ(denoised.metrics.input_variance, raw.metrics.input_variance);
        EXPECT_LT(denoised.metrics.output_variance, raw.metrics.output_variance);
        EXPECT_EQ(denoised.metrics.disoccluded_pixels, t == 0 ? 0U : kHeight);
        glm::dvec3 strip_error(0.0);
        for (std::size_t i = 0; i < kPixels; ++i) {
            const auto squared_error = [&](const glm::vec3& value) {
                const auto error = glm::dvec3(value) - glm::dvec3(truth[i]);
                return glm::dot(error, error) / 3.0;
            };
            raw_error += squared_error(raw.pixels[i]);
            filtered_error += squared_error(denoised.pixels[i]);
            frame_only_error += squared_error(cold.pixels[i]);
            if (t > 0 && !samples[i].history_valid) {
                // The fresh estimate must match a completely empty history pixel for pixel.
                EXPECT_EQ(denoised.pixels[i], cold.pixels[i]);
                strip_error += glm::dvec3(denoised.pixels[i] - truth[i]);
            }
        }
        // Measure the worst channel of the strip in each frame before averaging over time.
        trail +=
            std::max({std::abs(strip_error.r), std::abs(strip_error.g), std::abs(strip_error.b)});
    }
    constexpr double kTotal = kFrames * kPixels;
    EXPECT_GT(std::sqrt(raw_error / kTotal), kNoiseLimit);
    EXPECT_LT(std::sqrt(filtered_error / kTotal), kNoiseLimit);
    EXPECT_LT(filtered_error, 0.5 * frame_only_error);
    EXPECT_LT(trail / ((kFrames - 1) * kHeight), kTrailLimit);
}

TEST(NrdDenoiserTest, MovingShadowCrossesNoiseThresholdWithoutLeavingATrail) {
    CheckMovingCapture(NrdSignal::Shadow);
}

TEST(NrdDenoiserTest, MovingHdrReflectionCrossesNoiseThresholdWithoutLeavingATrail) {
    CheckMovingCapture(NrdSignal::Reflection);
}

TEST(NrdDenoiserTest, RadianceWeightsTrackLocalVarianceAndExcludeRasterFallback) {
    NrdDenoiser denoiser(NrdSignal::Reflection);
    auto pixels = std::to_array({Sample(0.0F), Sample(2.0F), Sample(0.0F)});
    HybridReflectionResult raster;
    raster.color = {5.0F, 0.1F, 0.3F};
    pixels.back().SetReflection(raster);
    const auto capture = denoiser.Resolve({{3, 1}, pixels});
    ASSERT_EQ(capture.pixels.size(), pixels.size());
    // For two equally frequent levels their separation is two standard deviations.
    // The range weight is half the center weight, even above unit radiance.
    EXPECT_FLOAT_EQ(capture.pixels[0].r, 2.0F / 3.0F);
    EXPECT_FLOAT_EQ(capture.pixels[1].r, 4.0F / 3.0F);
    EXPECT_EQ(capture.pixels.back(), raster.color);
}

TEST(NrdDenoiserTest, AllRenderHistoryResetsFlushBeforeSampling) {
    constexpr auto reasons = std::to_array<HistoryReset>({
        HistoryReset::FirstVisibility,
        HistoryReset::Reuse,
        HistoryReset::MeshChange,
        HistoryReset::SkeletonChange,
        HistoryReset::Teleport,
        HistoryReset::CameraCut,
        HistoryReset::Resize,
        HistoryReset::RenderScaleChange,
        HistoryReset::WindowModeChange,
        HistoryReset::DeviceReset,
    });
    for (const auto reason : reasons) {
        SCOPED_TRACE(static_cast<int>(reason));
        NrdDenoiser denoiser(NrdSignal::GlobalIllumination);
        auto pixels = std::to_array({Sample(0.48F)});
        const NrdFrame frame{{1, 1}, pixels};
        const auto first = denoiser.Resolve(frame);
        EXPECT_EQ(first.metrics.reset_reason, HistoryReset::FirstVisibility);
        pixels.front() = Sample(0.52F);
        const auto accumulated = denoiser.Resolve(frame);
        ASSERT_EQ(accumulated.pixels.size(), 1U);
        EXPECT_NEAR(accumulated.pixels.front().r, 0.5F, 1.0e-6F);
        EXPECT_EQ(accumulated.metrics.history_resets, 0U);
        const auto reset = denoiser.Resolve({frame.size, pixels, reason});
        ASSERT_EQ(reset.pixels.size(), 1U);
        EXPECT_EQ(reset.metrics.history_resets, 1U);
        EXPECT_EQ(reset.metrics.reset_reason, reason);
        EXPECT_EQ(reset.pixels.front(), pixels.front().value);
        pixels.front() = Sample(0.48F);
        const auto resumed = denoiser.Resolve(frame);
        ASSERT_EQ(resumed.pixels.size(), 1U);
        EXPECT_NEAR(resumed.pixels.front().r, 0.5F, 1.0e-6F);
    }
}

TEST(NrdDenoiserTest, ReprojectsBothAxesAndRejectsOutOfBoundsAndInvalidHistoryLocally) {
    NrdDenoiser denoiser(NrdSignal::Reflection);
    auto pixels = std::to_array({Sample(0.46F), Sample(0.48F), Sample(0.52F), Sample(0.54F)});
    // Isolate each surface so only the reprojected history can affect its value.
    pixels[0].surface.depth = 0.1F;
    pixels[1].surface.depth = 0.2F;
    pixels[2].surface.depth = 0.3F;
    const NrdFrame frame{{2, 2}, pixels};
    ASSERT_EQ(denoiser.Resolve(frame).pixels.size(), pixels.size());
    std::reverse(pixels.begin(), pixels.end());
    for (auto& pixel : pixels) {
        pixel.value = glm::vec3(0.5F);
    }
    pixels[0].motion_px = {1.0F, 1.0F};
    pixels[1].motion_px = {0.5F, 0.0F};
    pixels[2].motion_px = {1.0F, -1.0F};
    pixels[2].history_valid = false;
    pixels[3].motion_px = {-1.0F, -1.0F};
    const auto capture = denoiser.Resolve(frame);
    ASSERT_EQ(capture.pixels.size(), pixels.size());
    EXPECT_EQ(capture.metrics.disoccluded_pixels, 2U);
    EXPECT_EQ(capture.metrics.history_resets, 0U);
    EXPECT_FLOAT_EQ(capture.pixels[0].r, 0.52F);
    EXPECT_FLOAT_EQ(capture.pixels[1].r, 0.5F);
    EXPECT_FLOAT_EQ(capture.pixels[2].r, 0.5F);
    EXPECT_FLOAT_EQ(capture.pixels[3].r, 0.48F);
}

TEST(NrdDenoiserTest, SurfaceChangesRejectHistoryAndPreventSpatialBleeding) {
    auto pixels = std::to_array({Sample(0.48F), Sample(0.48F), Sample(0.48F), Sample(0.48F)});
    NrdDenoiser denoiser(NrdSignal::Reflection);
    const NrdFrame frame{{4, 1}, pixels};
    ASSERT_EQ(denoiser.Resolve(frame).pixels.size(), pixels.size());
    pixels[0] = Sample(0.51F);
    pixels[0].surface.normal = {1.0F, 0.0F, 0.0F};
    pixels[1] = Sample(0.52F);
    pixels[1].surface.roughness = 0.7F;
    pixels[2] = Sample(0.50F);
    pixels[2].surface.depth = 0.8F;
    pixels[3] = Sample(0.49F);
    pixels[3].motion_px.x = std::numeric_limits<float>::quiet_NaN();
    const auto capture = denoiser.Resolve(frame);
    ASSERT_EQ(capture.pixels.size(), pixels.size());
    EXPECT_EQ(capture.metrics.disoccluded_pixels, pixels.size());
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        EXPECT_EQ(capture.pixels[i], pixels[i].value);
    }
}

TEST(NrdDenoiserTest, PenumbraAveragesBinaryVisibilityButPreservesHardEdgesAndFallbacks) {
    NrdDenoiser denoiser(NrdSignal::Shadow);
    auto pixels = std::to_array({Sample(0.0F), Sample(1.0F), Sample(0.0F), Sample(1.0F)});
    HybridShadowResult hard;
    hard.source = ShadowSource::ReferenceRay;
    hard.transmission = glm::vec3(0.0F);
    pixels[2].SetShadow(hard, 0.0F);
    pixels[3].SetShadow(HybridShadowResult{}, 2.0F);
    const NrdFrame frame{{4, 1}, pixels};
    const auto capture = denoiser.Resolve(frame);
    ASSERT_EQ(capture.pixels.size(), pixels.size());
    EXPECT_DOUBLE_EQ(capture.metrics.input_variance, 0.25);
    EXPECT_DOUBLE_EQ(capture.metrics.output_variance, 0.125);
    EXPECT_EQ(capture.pixels[0], glm::vec3(0.5F));
    EXPECT_EQ(capture.pixels[1], glm::vec3(0.5F));
    EXPECT_EQ(capture.pixels[2], pixels[2].value);
    EXPECT_EQ(capture.pixels[3], pixels[3].value);
    // The occluder moves while the receiver and its motion vector remain stationary.
    pixels.fill(Sample(1.0F));
    const auto lit = denoiser.Resolve(frame);
    ASSERT_EQ(lit.pixels.size(), pixels.size());
    EXPECT_EQ(lit.metrics.disoccluded_pixels, 2U);
    for (const auto& pixel : lit.pixels) {
        EXPECT_EQ(pixel, glm::vec3(1.0F));
    }
}

TEST(NrdDenoiserTest, ResizeBypassAndMalformedFramesBreakContinuity) {
    NrdDenoiser denoiser(NrdSignal::GlobalIllumination);
    auto pixels = std::to_array({Sample(0.48F), Sample(0.48F)});
    ASSERT_EQ(denoiser.Resolve({{2, 1}, pixels}).pixels.size(), pixels.size());
    pixels.fill(Sample(0.52F));
    const NrdFrame frame{{1, 2}, pixels};
    const auto resized = denoiser.Resolve(frame);
    ASSERT_EQ(resized.pixels.size(), pixels.size());
    EXPECT_EQ(resized.metrics.reset_reason, HistoryReset::Resize);
    EXPECT_EQ(resized.pixels.front(), pixels.front().value);
    pixels.front() = Sample(0.48F);
    const auto raw = denoiser.Resolve({frame.size, pixels, {}, true});
    ASSERT_EQ(raw.pixels.size(), pixels.size());
    EXPECT_EQ(raw.pixels.front(), pixels.front().value);
    EXPECT_EQ(raw.pixels.back(), pixels.back().value);
    pixels.fill(Sample(0.49F));
    const auto resumed = denoiser.Resolve(frame);
    ASSERT_EQ(resumed.pixels.size(), pixels.size());
    EXPECT_EQ(resumed.metrics.reset_reason, HistoryReset::FirstVisibility);
    EXPECT_EQ(resumed.pixels.front(), pixels.front().value);
    EXPECT_TRUE(denoiser.Resolve({{2, 2}, pixels}).pixels.empty());
    EXPECT_EQ(denoiser.Resolve(frame).metrics.reset_reason, HistoryReset::FirstVisibility);
}

} // namespace
