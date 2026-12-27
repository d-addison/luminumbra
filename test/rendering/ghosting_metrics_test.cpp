#include "luminumbra_client/rendering/GhostingMetrics.h"
#include "motion_capture.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <fstream>
#include <stdexcept>

namespace {
using namespace Luminumbra::Rendering::Motion;

GhostingMetrics Limits(Fixture fixture) {
    static const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& row = manifest.at("fixtures").at(fixture.name);
    return {row.at("trail_px").get<int>(), row.at("max_error").get<int>()};
}

Reference WithLateMotion(const Reference& frames) {
    auto late = frames;
    for (std::size_t i = 1; i < frames.size(); ++i) {
        if (frames[i].reset) {
            continue;
        }
        for (std::size_t j = 0; j < frames[i].pixels.size(); ++j) {
            late[i].pixels[j].motion = frames[i - 1].pixels[j].motion;
        }
    }
    return late;
}

template<class Candidate>
GhostingMetrics Measured(const Reference& truth, const Candidate& candidate) {
    const auto metrics = MeasureGhosting(truth, candidate);
    if (!metrics.has_value()) {
        throw std::runtime_error("MeasureGhosting rejected the inputs");
    }
    return *metrics;
}

TEST(GhostingMetrics, ReferenceResolveMeetsEveryFixtureLimit) {
    const auto root = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_MOTION_CAPTURE");
    for (const auto fixture : kFixtures) {
        const auto reference = Rasterize(MakeScript(fixture));
        const auto candidate = Resolve(reference);
        const auto metrics = Measured(reference, candidate);
        const auto limits = Limits(fixture);
        if (root) {
            const auto before = Resolve(reference, false);
            for (std::size_t i = 0; i < reference.size(); ++i) {
                const auto& frame = reference[i];
                const auto w = static_cast<unsigned>(frame.size.x);
                const auto h = static_cast<unsigned>(frame.size.y);
                const auto prefix = "cpu-" + std::string(fixture.name) + "-" + std::to_string(i);
                std::vector<std::uint8_t> truth;
                for (const auto& pixel : frame.pixels)
                    truth.push_back(static_cast<std::uint8_t>(pixel.luma));
                ASSERT_TRUE(SavePlane(*root, prefix + "-reference", w, h, truth));
                ASSERT_TRUE(SavePlane(*root, prefix + "-before", w, h, before[i]));
                ASSERT_TRUE(SavePlane(*root, prefix + "-after", w, h, candidate[i]));
            }
        }
        EXPECT_TRUE(metrics.within(limits))
            << fixture.name << " trail_px " << metrics.trail_px << " limit " << limits.trail_px
            << " max_error " << metrics.max_error << " limit " << limits.max_error;
    }
}

TEST(GhostingMetrics, UnclampedShadowAndLateMotionBreachCommittedLimits) {
    const Fixture occluder{"occluder", Scene::Occluder};
    const auto wall = Rasterize(MakeScript(occluder));
    const auto unclamped = Measured(wall, Resolve(wall, false));
    EXPECT_GT(unclamped.trail_px, Limits(occluder).trail_px);
    EXPECT_FALSE(unclamped.within(Limits(occluder)));

    const Fixture quads{"quads", Scene::Quads};
    const auto moving = Rasterize(MakeScript(quads));
    const auto late = Measured(moving, Resolve(WithLateMotion(moving)));
    EXPECT_GT(late.max_error, Limits(quads).max_error);
    EXPECT_FALSE(late.within(Limits(quads)));
}

TEST(GhostingMetrics, RejectsMismatchedExtentsAndMissingResizeReset) {
    auto frames = Rasterize(MakeScript({"render_scale_change",
                                        Scene::Reset,
                                        Luminumbra::Rendering::HistoryReset::RenderScaleChange}));
    const auto resolved = Resolve(frames);
    ASSERT_TRUE(MeasureGhosting(frames, resolved));
    frames[kResetFrame].reset.reset();
    EXPECT_FALSE(MeasureGhosting(frames, resolved));
    EXPECT_THROW(Resolve(frames), std::invalid_argument);
    frames[kResetFrame].reset = Luminumbra::Rendering::HistoryReset::RenderScaleChange;
    --frames.back().size.y;
    EXPECT_FALSE(MeasureGhosting(frames, resolved));
    EXPECT_THROW(Resolve(frames), std::invalid_argument);
}

TEST(GhostingMetrics, TemporalResidualCountsRunsAndPeakErrorIndependently) {
    const auto frames = Rasterize(MakeScript({"quads", Scene::Quads}));
    auto candidate = Resolve(frames);
    candidate[0][0] = 24;
    EXPECT_EQ(Measured(frames, candidate).trail_px, 0);
    candidate[0][0] = 25;
    EXPECT_EQ(Measured(frames, candidate).trail_px, 1);
    candidate[0][0] = 16;
    // Static background. Two individually small opposite errors have a
    // temporal residual of twelve. A gap splits runs of three and two.
    for (int x : {1, 2, 3, 5, 6}) {
        const auto offset = frames[0].index({x, 0});
        candidate[0][offset] = 10;
        candidate[1][offset] = 22;
    }
    auto metrics = Measured(frames, candidate);
    EXPECT_EQ(metrics.trail_px, 3);
    EXPECT_EQ(metrics.max_error, 6);
    EXPECT_TRUE(metrics.within({3, 6}));
    EXPECT_FALSE(metrics.within({2, 6}));
    EXPECT_FALSE(metrics.within({3, 5}));
    for (int y = 0; y < 5; ++y) {
        candidate[3][frames[3].index({0, y})] = 40;
    }
    metrics = Measured(frames, candidate);
    EXPECT_EQ(metrics.trail_px, 5);
    EXPECT_EQ(metrics.max_error, 24);
    candidate[2].pop_back();
    EXPECT_FALSE(MeasureGhosting(frames, candidate));
}
} // namespace
