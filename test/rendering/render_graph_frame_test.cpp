#include "rendering/RenderGraph.h"
#include "rendering/TransientTargetPool.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

TransientTargetDesc Attachment(const std::string& name) {
    return {.resource = name,
            .shape = {.width = 64, .height = 32, .format = Rhi::StorageFormat::R16F},
            .bytes = 64u * 32u * 2u,
            .history = false};
}

RenderGraph FrameWithOptionalReader() {
    RenderGraph graph;
    graph.add({"draw", {}, {"raw"}, {}, false});
    graph.add({"extract", {"raw"}, {"unused"}, {}, false});
    graph.add({"filter", {"raw"}, {"filtered"}, {}, false});
    graph.add({"classify", {"unused"}, {"class"}, {}, false});
    graph.add({"compose", {"filtered"}, {"color"}, {}, false});
    graph.add({"inspect", {"class", "color"}, {"overlay"}, {"raw"}, true});
    graph.add({"present", {"color"}, {"screen"}, {}, false});
    graph.declare_output("screen");
    return graph;
}

TEST(RenderGraphFrame, TerminalOutputPrunesAnInterleavedChainInScheduleOrder) {
    auto graph = FrameWithOptionalReader();
    ASSERT_TRUE(graph.validate().empty());
    EXPECT_FALSE(graph.declare_output("missing"));
    const auto frame = graph.plan_frame({});
    EXPECT_EQ(frame.live, (std::vector<std::string>{"draw", "filter", "compose", "present"}));
    EXPECT_EQ(frame.pruned, (std::vector<std::string>{"extract", "classify", "inspect"}));
    EXPECT_EQ(frame.describe_pruned(), "extract, classify, inspect");
    EXPECT_TRUE(frame.idle.empty());

    ASSERT_TRUE(graph.declare_output("overlay"));
    EXPECT_EQ(graph.plan_frame({}).live, graph.schedule());
    const auto disabled = graph.plan_frame({.idle_nodes = {"inspect"}, .externally_consumed = {}});
    EXPECT_EQ(disabled.live, frame.live);
    EXPECT_EQ(disabled.pruned, (std::vector<std::string>{"extract", "classify"}));
}

TEST(RenderGraphFrame, PrunedReaderReleasesStorageAndCaptureRestoresOverlap) {
    const auto graph = FrameWithOptionalReader();
    const std::vector<TransientTargetDesc> targets{
        Attachment("color"), Attachment("unused"), Attachment("raw")};
    const auto frame = graph.plan_frame({});
    const auto spans = DeriveTransientLifetimes(graph, frame.live, {"raw", "color"});
    ASSERT_EQ(spans.size(), 2u);
    EXPECT_EQ(spans.front().first, 0);
    EXPECT_EQ(spans.front().last, 1);
    EXPECT_EQ(spans.back().first, 2);
    EXPECT_EQ(spans.back().last, 3);

    const auto shared = PlanFrameTransientTargets(graph, frame, targets);
    ASSERT_TRUE(shared.violations.empty());
    ASSERT_EQ(shared.slots.size(), 1u);
    EXPECT_EQ(shared.donor_of("color"), "raw");
    EXPECT_EQ(shared.slot_of("unused"), -1);
    EXPECT_EQ(shared.stats().declared_targets, 2u);
    EXPECT_EQ(shared.stats().physical_objects, 1u);
    EXPECT_EQ(shared.stats().saved_bytes, targets.front().bytes);

    // Capturing a live producer can extend its lifetime without changing the pass order.
    const auto readback = graph.plan_frame({.idle_nodes = {}, .externally_consumed = {"draw"}});
    EXPECT_EQ(readback.live, frame.live);
    EXPECT_EQ(readback.external_outputs, (std::vector<std::string>{"raw"}));
    EXPECT_EQ(PlanFrameTransientTargets(graph, readback, targets).slots.size(), 2u);

    const auto capture = graph.plan_frame({.idle_nodes = {}, .externally_consumed = {"inspect"}});
    const auto separate = PlanFrameTransientTargets(graph, capture, targets);
    ASSERT_TRUE(separate.violations.empty());
    EXPECT_NE(separate.slot_of("raw"), separate.slot_of("color"));
    EXPECT_EQ(separate.donor_of("color"), "unused");
    TransientPoolTracker tracker;
    tracker.record(separate);
    tracker.record(shared);
    EXPECT_EQ(tracker.stats().physical_objects, 1u);
    EXPECT_EQ(tracker.stats().declared_targets, 2u);
    EXPECT_EQ(tracker.stats().peak_allocations, 2u);
    EXPECT_EQ(tracker.stats().peak_unaliased_targets, 3u);
}

TEST(RenderGraphFrame, InclusiveEndpointsAndDifferentDescriptorsRequireSeparateStorage) {
    auto graph = FrameWithOptionalReader();
    const auto frame = graph.plan_frame({});
    const auto raw = Attachment("raw");
    auto color = Attachment("color");
    const auto expect_separate = [&](const TransientTargetDesc& other) {
        const auto plan = PlanFrameTransientTargets(graph, frame, {raw, other});
        ASSERT_TRUE(plan.violations.empty());
        EXPECT_EQ(plan.slots.size(), 2u);
        EXPECT_EQ(plan.stats().saved_bytes, 0u);
    };
    expect_separate(Attachment("filtered")); // reads raw and writes filtered in one pass
    color.shape.format = Rhi::StorageFormat::RG16F;
    expect_separate(color);
    color = Attachment("color");
    ++color.shape.width;
    expect_separate(color);
    color = Attachment("color");
    ++color.shape.height;
    expect_separate(color);

    ASSERT_TRUE(graph.declare_output("raw"));
    const auto exported =
        PlanFrameTransientTargets(graph, graph.plan_frame({}), {raw, Attachment("color")});
    EXPECT_EQ(exported.slots.size(), 2u);
}

TEST(RenderGraphFrame, UnknownInputsDisablePruningAndBorrowing) {
    const auto graph = FrameWithOptionalReader();
    const auto frame = graph.plan_frame({.idle_nodes = {"typo"}, .externally_consumed = {}});
    EXPECT_EQ(frame.unknown_inputs, (std::vector<std::string>{"typo"}));
    EXPECT_EQ(frame.live, graph.schedule());
    const auto plan =
        PlanFrameTransientTargets(graph, frame, {Attachment("raw"), Attachment("color")});
    EXPECT_TRUE(plan.stats().refused);
    EXPECT_TRUE(plan.slots.empty());
}

TEST(RenderGraphFrame, GlassSharesRawOcclusionOnlyWhileTheAccumulationIsLive) {
    const auto graph = BuildLuminumbraFrameGraph();
    const std::vector<TransientTargetDesc> targets{
        Attachment("ssao.raw"), Attachment("ssao.blur"), Attachment("oit.reveal")};
    FrameGraphFacts facts;
    facts.glass_has_work = true;
    const auto compile = [&] {
        const auto frame = graph.plan_frame(BuildFrameGraphInputs(facts));
        return PlanFrameTransientTargets(graph, frame, targets);
    };
    const auto live = compile();
    EXPECT_EQ(live.donor_of("oit.reveal"), "ssao.raw");
    EXPECT_NE(live.slot_of("ssao.raw"), live.slot_of("ssao.blur"));
    EXPECT_EQ(live.stats().declared_targets, 3u);
    EXPECT_EQ(live.stats().physical_objects, 2u);

    facts.glass_can_resolve = false;
    const auto pruned = compile();
    EXPECT_EQ(pruned.slot_of("oit.reveal"), -1);
    EXPECT_EQ(pruned.stats().declared_targets, 2u);
    EXPECT_EQ(pruned.stats().saved_bytes, 0u);

    facts.glass_capture_active = true;
    EXPECT_EQ(compile().donor_of("oit.reveal"), "ssao.raw");
}

TEST(RenderGraphFrame, ConsumerCombinationsPreserveTheCompleteActiveOrder) {
    const auto graph = BuildLuminumbraFrameGraph();
    const auto order = graph.schedule();
    for (unsigned mask = 0; mask < 4096u; ++mask) {
        SCOPED_TRACE(mask);
        const FrameGraphFacts facts{.water_has_draws = (mask & 1u) != 0,
                                    .glass_has_work = (mask & 2u) != 0,
                                    .glass_can_resolve = (mask & 4u) != 0,
                                    .glass_capture_active = (mask & 8u) != 0,
                                    .snapshot_read_outside = (mask & 16u) != 0,
                                    .weather_overlay_runs = (mask & 32u) != 0,
                                    .god_rays_run = (mask & 64u) != 0,
                                    .aerial_runs = (mask & 128u) != 0,
                                    .froxels_enabled = (mask & 256u) != 0,
                                    .lighting_readback = (mask & 512u) != 0,
                                    .force_snapshot = (mask & 1024u) != 0,
                                    .deferred_only = (mask & 2048u) != 0};
        const auto frame = graph.plan_frame(order, BuildFrameGraphInputs(facts));
        ASSERT_TRUE(frame.unknown_inputs.empty());
        const bool forward = !facts.deferred_only;
        const bool water = forward && facts.water_has_draws;
        const bool resolve = forward && facts.glass_has_work && facts.glass_can_resolve;
        const bool glass =
            resolve || (forward && facts.glass_has_work && facts.glass_capture_active);
        const bool weather = forward && facts.weather_overlay_runs;
        const bool volume = facts.froxels_enabled && (facts.aerial_runs || facts.lighting_readback);
        auto expected = order;
        const auto retain = [&](const char* name, bool enabled) {
            if (!enabled)
                std::erase(expected, name);
        };
        for (const auto* name :
             {"plant_procgen", "ground_decals", "waterfall", "foliage", "particles"})
            retain(name, forward);
        retain("water", water);
        retain("glass_oit_accum", glass);
        retain("glass_oit_resolve", resolve);
        retain("opaque_snapshot",
               water || glass || facts.snapshot_read_outside || facts.force_snapshot);
        retain("god_rays_opaque_snapshot", facts.god_rays_run);
        retain("god_rays", facts.god_rays_run);
        retain("weather_opaque_snapshot", weather);
        retain("weather_overlay", weather);
        retain("aerial", facts.aerial_runs);
        retain("froxel_inject", volume);
        retain("froxel_integrate", volume);
        EXPECT_EQ(frame.live, expected);
        EXPECT_EQ(frame.prunes("god_rays_opaque_snapshot"), !facts.god_rays_run);
        EXPECT_EQ(frame.prunes("froxel_inject"), facts.froxels_enabled && !volume);
        EXPECT_EQ(frame.prunes("froxel_integrate"), facts.froxels_enabled && !volume);
    }
}

} // namespace
} // namespace Luminumbra::Rendering
