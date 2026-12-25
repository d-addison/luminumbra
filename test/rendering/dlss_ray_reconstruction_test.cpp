#include "rendering/DlssRayReconstruction.h"
#include "rendering/MotionVectors.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;

HardwareCapabilities RayHardware() {
    return {.vendor = GpuVendor::Nvidia,
            .vram_mib = kRtVramMinMiB,
            .has_acceleration_structures = true,
            .has_inline_ray_query = true,
            .supports_compute = true};
}

HistoryWrites RequiredPlanes() {
    HistoryWrites writes;
    writes.set(static_cast<std::size_t>(HistoryResource::Color));
    writes.set(static_cast<std::size_t>(HistoryResource::Motion));
    writes.set(static_cast<std::size_t>(HistoryResource::Depth));
    return writes;
}

class MockDlssRrAdapter final : public DlssRrSdkAdapter {
public:
    int calls = 0;
    bool succeed = true;
    DlssRrRuntime runtime{&succeed, &calls, 55000U, true};
    bool skip_write = false;
    float bias = 0.0F;

    HistoryKey key{};
    bool reset = false;
    glm::dvec2 jitter{0.0};
    glm::dvec2 previous_jitter{0.0};
    glm::dvec2 motion_to_uv{0.0};
    DlssRrPixel first{};
    float exposure = 0.0F;

    DlssRrRuntime Runtime() const noexcept override {
        return runtime;
    }

    bool Evaluate(const DlssRrEvaluation& evaluation,
                  std::span<glm::vec3> output) noexcept override {
        ++calls;
        key = evaluation.key;
        reset = evaluation.reset_history;
        jitter = evaluation.frame.jitter_px;
        previous_jitter = evaluation.previous_jitter_px;
        motion_to_uv = evaluation.motion_to_uv;
        first = evaluation.frame.pixels.front();
        exposure = evaluation.frame.exposure;
        if (!skip_write) {
            // The shadow palette uses multiples of sixteen. Remove smaller injected noise.
            auto destination = output.begin();
            for (const auto& pixel : evaluation.frame.pixels) {
                const float clean = std::round(pixel.noisy_radiance.r / 16.0F) * 16.0F;
                *destination++ = glm::vec3(clean + bias);
            }
        }
        return succeed;
    }
};

void ExpectFallback(const DlssRrResult& result, SelectionReason reason) {
    EXPECT_EQ(result.Backend(), DenoiserBackend::Nrd);
    EXPECT_EQ(result.reason, reason);
    EXPECT_FALSE(SelectionReasonText(result.reason).empty());
    EXPECT_TRUE(result.output.empty());
}

class DlssRayReconstruction : public testing::Test {
protected:
    MockDlssRrAdapter sdk;
    DlssRrSelector selector{&sdk};
    LightingTierPlan plan = ResolveLightingTier(RayHardware(), LightingTier::UltraRt);
    DlssRrCapabilities capabilities{true, true, 55000U};
    RenderHistory history{42};
    DlssRrPixel pixel{
        .noisy_radiance = glm::vec3(35.0F),
        .motion_px = {-4.0F, 2.0F},
        .reversed_depth = 0.75F,
        .world_normal = {0.0F, 1.0F, 0.0F},
        .roughness = 0.625F,
        .albedo = {0.75F, 0.25F, 0.125F},
        .reactive = 32,
        .composition = 64,
        .disocclusion = 255,
    };
    DlssRrFrame frame{{1, 1}, std::span(&pixel, 1), Motion::JitterPixels(0), 0.1F, 500.0F, 2.0F};
    DenoiserQualityGate gate{
        .limits = {1.0, {0, 8}},
        .measure =
            [](std::span<const glm::vec3> output) {
                const double error = std::abs(static_cast<double>(output.front().r) - 32.0);
                return DenoiserQuality{error, {0, static_cast<int>(error)}};
            },
    };

    DlssRrResult Evaluate() {
        return selector.Evaluate(plan, capabilities, history, frame, gate);
    }
};

TEST_F(DlssRayReconstruction, RejectsIneligibleHardwareAndStalePlansBeforeDispatch) {
    plan.capabilities.vendor = GpuVendor::Amd;
    ExpectFallback(Evaluate(), SelectionReason::NonNvidiaAdapter);
    plan.capabilities = RayHardware();
    capabilities.rtx_device = false;
    ExpectFallback(Evaluate(), SelectionReason::UnsupportedDevice);
    capabilities.rtx_device = true;
    capabilities.ray_reconstruction_supported = false;
    ExpectFallback(Evaluate(), SelectionReason::UnsupportedDevice);
    capabilities.ray_reconstruction_supported = true;
    plan.capabilities.supports_compute = false;
    ExpectFallback(Evaluate(), SelectionReason::UnsupportedDevice);
    plan.capabilities = RayHardware();
    plan.capabilities.has_acceleration_structures = false;
    ExpectFallback(Evaluate(), SelectionReason::UnsupportedDevice);
    plan = ResolveLightingTier(RayHardware(), LightingTier::High);
    ExpectFallback(Evaluate(), SelectionReason::DisabledByTier);
    plan = ResolveLightingTier(RayHardware(), LightingTier::UltraRt, true);
    ExpectFallback(Evaluate(), SelectionReason::DisabledByTier);
    EXPECT_EQ(sdk.calls, 0);
}

TEST_F(DlssRayReconstruction, HardwareClaimsCannotSubstituteForAnInitializedLibrary) {
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));
    ASSERT_TRUE(plan.all_rt_effective());
    DlssRrSelector unlinked;
    EXPECT_EQ(unlinked.Select(plan, capabilities), SelectionReason::SdkNotLinked);
    ExpectFallback(unlinked.Evaluate(plan, capabilities, history, frame, gate),
                   SelectionReason::SdkNotLinked);

    ASSERT_EQ(selector.Select(plan, capabilities), SelectionReason::Ready);
    sdk.runtime.library = nullptr;
    ExpectFallback(Evaluate(), SelectionReason::SdkNotLinked);
    sdk.runtime.library = &sdk;
    sdk.runtime.feature = nullptr;
    ExpectFallback(Evaluate(), SelectionReason::SdkNotLinked);
    sdk.runtime = {};
    ExpectFallback(Evaluate(), SelectionReason::SdkNotLinked);
    EXPECT_EQ(sdk.calls, 0);
}

TEST_F(DlssRayReconstruction, RequiresReviewAndAKnownSupportedDriver) {
    sdk.runtime.license_reviewed = false;
    ExpectFallback(Evaluate(), SelectionReason::LicenseNotCleared);
    sdk.runtime.license_reviewed = true;
    plan.capabilities.driver_rt_blocklisted = true;
    ExpectFallback(Evaluate(), SelectionReason::DriverUnsupported);
    plan.capabilities.driver_rt_blocklisted = false;
    capabilities.driver_version = 0;
    ExpectFallback(Evaluate(), SelectionReason::DriverUnsupported);
    capabilities.driver_version = sdk.runtime.minimum_driver_version - 1;
    ExpectFallback(Evaluate(), SelectionReason::DriverUnsupported);
    sdk.runtime.minimum_driver_version = 0;
    ExpectFallback(Evaluate(), SelectionReason::DriverUnsupported);
    EXPECT_EQ(sdk.calls, 0);
}

TEST_F(DlssRayReconstruction, MapsGuidesAndResetsOnlyOnDiscontinuity) {
    const auto first = Evaluate();
    ASSERT_EQ(first.Backend(), DenoiserBackend::DlssRr);
    ASSERT_EQ(first.reason, SelectionReason::Evaluated);
    ASSERT_EQ(first.output.size(), 1U);
    EXPECT_EQ(first.output.front(), glm::vec3(32.0F));
    EXPECT_EQ(sdk.key, history.next_write());
    EXPECT_TRUE(sdk.reset);
    EXPECT_EQ(sdk.previous_jitter, glm::dvec2(0.0));
    EXPECT_EQ(sdk.jitter, Motion::JitterPixels(0));
    EXPECT_EQ(sdk.exposure, frame.exposure);
    EXPECT_EQ(sdk.first.motion_px, pixel.motion_px);
    EXPECT_EQ(sdk.first.reversed_depth, pixel.reversed_depth);
    EXPECT_EQ(sdk.first.world_normal, pixel.world_normal);
    EXPECT_EQ(sdk.first.roughness, pixel.roughness);
    EXPECT_EQ(sdk.first.albedo, pixel.albedo);
    EXPECT_EQ(sdk.first.reactive, pixel.reactive);
    EXPECT_EQ(sdk.first.composition, pixel.composition);
    EXPECT_EQ(sdk.first.disocclusion, pixel.disocclusion);
    ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    frame.jitter_px = Motion::JitterPixels(1);
    pixel.motion_px =
        Motion::VectorPixels({glm::dvec2(0.625, 0.375) + frame.jitter_px, frame.jitter_px},
                             {glm::dvec2(0.5, 0.625) + sdk.jitter, sdk.jitter});
    pixel.disocclusion = 0;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    EXPECT_FALSE(sdk.reset);
    EXPECT_EQ(sdk.first.motion_px, glm::vec2(-0.125F, 0.25F));
    EXPECT_EQ(sdk.first.disocclusion, 0);
    EXPECT_EQ(sdk.previous_jitter, Motion::JitterPixels(0));
    EXPECT_EQ(sdk.jitter, Motion::JitterPixels(1));

    auto incomplete = RequiredPlanes();
    incomplete.reset(static_cast<std::size_t>(HistoryResource::Motion));
    ASSERT_TRUE(history.publish(sdk.key, incomplete));
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    EXPECT_TRUE(sdk.reset);
    for (const auto& fixture : Motion::kFixtures) {
        if (fixture.reset) {
            ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
            history.reset(*fixture.reset);
            ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
            EXPECT_TRUE(sdk.reset) << fixture.name;
            EXPECT_EQ(sdk.previous_jitter, glm::dvec2(0.0));
            EXPECT_EQ(sdk.key, history.next_write());
        }
    }
}

TEST_F(DlssRayReconstruction, RechecksLiveFeatureAndRestartsAfterFallback) {
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    sdk.runtime.feature = nullptr;
    ExpectFallback(Evaluate(), SelectionReason::SdkNotLinked);
    EXPECT_EQ(sdk.calls, 1);
    sdk.runtime.feature = &sdk.calls;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    EXPECT_TRUE(sdk.reset);
    ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    sdk.runtime.feature = &sdk.bias;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    EXPECT_TRUE(sdk.reset);
}

TEST_F(DlssRayReconstruction, RejectsInvalidInputsAndDiscardsFailedOrPartialWrites) {
    frame.render_size.x = 2;
    ExpectFallback(Evaluate(), SelectionReason::InvalidInput);
    frame.render_size.x = 1;
    pixel.reversed_depth = -1.0F;
    ExpectFallback(Evaluate(), SelectionReason::InvalidInput);
    pixel.reversed_depth = 1.0F;
    pixel.motion_px.x = std::numeric_limits<float>::quiet_NaN();
    ExpectFallback(Evaluate(), SelectionReason::InvalidInput);
    pixel.motion_px.x = 0.0F;
    EXPECT_EQ(sdk.calls, 0);
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    sdk.succeed = false;
    ExpectFallback(Evaluate(), SelectionReason::EvaluationFailed);
    sdk.succeed = true;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    EXPECT_TRUE(sdk.reset);
    sdk.skip_write = true;
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
    sdk.skip_write = false;
    gate.measure = {};
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
}

TEST_F(DlssRayReconstruction, UsesInclusiveNrdNoiseLimitAndRejectsUnavailableMeasurements) {
    sdk.bias = 1.0F;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    sdk.bias = 2.0F;
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
    gate.limits.noise_rmse = 10.0;
    sdk.bias = 8.0F;
    ASSERT_EQ(Evaluate().reason, SelectionReason::Evaluated);
    sdk.bias = 9.0F;
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
    gate.measure = [](std::span<const glm::vec3>) {
        return std::optional<DenoiserQuality>{};
    };
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
    gate.measure = [](std::span<const glm::vec3>) {
        return DenoiserQuality{std::numeric_limits<double>::quiet_NaN(), {}};
    };
    ExpectFallback(Evaluate(), SelectionReason::QualityRejected);
}

TEST_F(DlssRayReconstruction, MovingShadowRejectsTrailsWithinTheNoiseLimit) {
    const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& limits = manifest.at("fixtures").at("occluder");
    gate.limits = {6.0, {limits.at("trail_px").get<int>(), limits.at("max_error").get<int>()}};

    const auto truth = Motion::Rasterize(Motion::MakeScript({"occluder", Motion::Scene::Occluder}));
    Motion::LumaSequence capture;
    // Unobserved frames start at zero error. Replace each one with actual adapter output.
    for (std::size_t i = 0; i < truth.size(); ++i) {
        for (const auto& sample : truth.at(i).pixels) {
            capture.at(i).push_back(static_cast<std::uint8_t>(sample.luma));
        }
    }
    std::size_t current = 0;
    gate.measure = [&](std::span<const glm::vec3> output) -> std::optional<DenoiserQuality> {
        auto& plane = capture.at(current);
        if (output.size() != plane.size()) {
            return std::nullopt;
        }
        double squared_error = 0.0;
        std::size_t offset = 0;
        for (const auto& rgb : output) {
            if (rgb.r < 0.0F || rgb.r > 255.0F || rgb.r != rgb.g || rgb.r != rgb.b) {
                return std::nullopt;
            }
            const double error =
                static_cast<double>(rgb.r) - truth.at(current).pixels.at(offset).luma;
            squared_error += error * error;
            plane.at(offset++) = static_cast<std::uint8_t>(rgb.r);
        }
        const auto measured = Motion::MeasureGhosting(truth, capture);
        if (!measured) {
            return std::nullopt;
        }
        return DenoiserQuality{std::sqrt(squared_error / static_cast<double>(output.size())),
                               *measured};
    };

    const auto evaluate_shadow = [&]() {
        const auto& reference = truth.at(current);
        std::vector<DlssRrPixel> samples;
        samples.reserve(reference.pixels.size());
        for (const auto& sample : reference.pixels) {
            const int noise = samples.size() % 2 == 0 ? 3 : -3;
            samples.push_back(
                {.noisy_radiance = glm::vec3(static_cast<float>(sample.luma + noise)),
                 .motion_px = sample.motion,
                 .reversed_depth = static_cast<float>(sample.depth) / 255.0F,
                 .disocclusion = static_cast<std::uint8_t>(sample.disoccluded ? 255 : 0)});
        }
        const DlssRrFrame shadow{
            reference.size, samples, Motion::JitterPixels(current), 0.1F, 500.0F};
        return selector.Evaluate(plan, capabilities, history, shadow, gate);
    };
    for (; current < truth.size(); ++current) {
        ASSERT_EQ(evaluate_shadow().reason, SelectionReason::Evaluated);
        EXPECT_EQ(sdk.reset, current == 0);
        EXPECT_EQ(sdk.motion_to_uv, glm::dvec2(1.0 / 40.0, 1.0 / 24.0));
        ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    }
    const auto clean = Motion::MeasureGhosting(truth, capture);
    if (!clean) {
        FAIL() << "ghosting could not be measured";
    }
    EXPECT_EQ(clean->max_error, 0);
    EXPECT_EQ(clean->trail_px, 0);

    // Each error alone passes the peak and noise limits. The temporal jump exceeds eight.
    history.reset(HistoryReset::CameraCut);
    current = truth.size() - 2;
    sdk.bias = 6.0F;
    ASSERT_EQ(evaluate_shadow().reason, SelectionReason::Evaluated);
    ASSERT_TRUE(history.publish(sdk.key, RequiredPlanes()));
    ++current;
    sdk.bias = -6.0F;
    ExpectFallback(evaluate_shadow(), SelectionReason::QualityRejected);
    const auto trail = Motion::MeasureGhosting(truth, capture);
    if (!trail) {
        FAIL() << "ghosting could not be measured";
    }
    EXPECT_LE(trail->max_error, gate.limits.ghosting.max_error);
    EXPECT_GT(trail->trail_px, gate.limits.ghosting.trail_px);
}
} // namespace
