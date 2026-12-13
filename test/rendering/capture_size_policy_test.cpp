#include "core/CaptureSizePolicy.h"

#include <gtest/gtest.h>

using namespace Luminumbra::Client::ScenarioHarness;

TEST(CaptureSizePolicy, PinsScenarioAndRenderBenchmark) {
    EXPECT_TRUE(IsCapturePinned(true, false, false, false));
    EXPECT_TRUE(IsCapturePinned(false, true, false, false));
}

TEST(CaptureSizePolicy, PinsTimelapseAndSurveyVerdicts) {
    EXPECT_TRUE(IsCapturePinned(false, false, true, false));
    EXPECT_TRUE(IsCapturePinned(false, false, false, true));
}

TEST(CaptureSizePolicy, LeavesInteractiveRunUnpinned) {
    EXPECT_FALSE(IsCapturePinned(false, false, false, false));
}

TEST(CaptureSizePolicy, AdmitsOnlyMatchingFramebufferInternalAndOutputSizes) {
    const CaptureSize requested{3840, 1600};
    EXPECT_TRUE(JudgeCaptureSize(requested, requested, requested, requested).accepted);
    for (const CaptureSize wrong : {CaptureSize{1028, 749},
                                    CaptureSize{1920, 800},
                                    CaptureSize{3840, 1599},
                                    CaptureSize{3839, 1600},
                                    CaptureSize{7680, 3200},
                                    CaptureSize{0, 0}}) {
        EXPECT_FALSE(JudgeCaptureSize(requested, wrong, requested, requested).accepted);
        EXPECT_FALSE(JudgeCaptureSize(requested, requested, wrong, requested).accepted);
        EXPECT_FALSE(JudgeCaptureSize(requested, requested, requested, wrong).accepted);
    }
    EXPECT_FALSE(JudgeCaptureSize({0, 0}, {0, 0}, {0, 0}, {0, 0}).accepted);
}

TEST(CaptureSizePolicy, NamesRequestedAndAllActualSizesOnRefusal) {
    const auto verdict = JudgeCaptureSize({3840, 1600}, {1028, 749}, {514, 375}, {1028, 749});
    EXPECT_FALSE(verdict.accepted);
    EXPECT_NE(verdict.detail.find("3840x1600"), std::string::npos);
    EXPECT_NE(verdict.detail.find("framebuffer 1028x749"), std::string::npos);
    EXPECT_NE(verdict.detail.find("internal 514x375"), std::string::npos);
    EXPECT_NE(verdict.detail.find("output 1028x749"), std::string::npos);
}
