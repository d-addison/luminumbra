#include "app/TraceEvents.h"
#include "luminumbra_common/props/PropCodec.h"
#include "rendering/LandmarkVolumes.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Luminumbra::Rendering::LandmarkVolumes;

TEST(LandmarkVolumes, ProtectionIncludesEdgesAndOnlyRejectsAboveTheCeiling) {
    LandmarkVolumes volumes;
    volumes.protect_radius({-3, 4}, 5, 2);
    volumes.protect_cone({{10, 10}, {10, 18}, 0.5f}, 1);
    EXPECT_TRUE(volumes.allows({0, 0}, 2, 0));
    EXPECT_FALSE(volumes.allows({0, 0}, 2.01, 0));
    EXPECT_TRUE(volumes.allows({0, -1}, 3, 0));
    EXPECT_FALSE(volumes.allows({10, 10}, 3, 0));
    EXPECT_FALSE(volumes.allows({6, 18}, 3, 0));
    EXPECT_TRUE(volumes.allows({12, 14}, 1, 0));
    EXPECT_FALSE(volumes.allows({12, 14}, 1.01, 0));
    EXPECT_TRUE(volumes.allows({12.01, 14}, 3, 0));
    EXPECT_TRUE(volumes.allows({10, 19}, 3, 0));
    EXPECT_TRUE(volumes.allows({10, 9}, 3, 0));
}

TEST(LandmarkVolumes, FrameRetainsIncreasingCountsAcrossVistaBandsInEitherVisitOrder) {
    LandmarkVolumes volumes;
    volumes.frame({{0, 0}, {20, 0}, 0.5f});
    const auto counts = [&](bool reverse) {
        std::array<unsigned, 5> result{};
        for (unsigned i = 0; i < 4096; ++i) {
            const auto site = reverse ? 4095 - i : i;
            for (unsigned band = 0; band < result.size(); ++band) {
                const double z = 2.0 * band;
                const bool keep = volumes.allows({16, z}, 8, site);
                EXPECT_EQ(keep, volumes.allows({16, -z}, 8, site));
                result[band] += keep;
            }
        }
        return result;
    };
    const auto bands = counts(false);
    EXPECT_EQ(bands, counts(true));
    EXPECT_EQ(bands.front(), 0u);
    EXPECT_EQ(bands.back(), 4096u);
    for (std::size_t i = 1; i < bands.size(); ++i)
        EXPECT_GT(bands[i], bands[i - 1]);
    EXPECT_TRUE(volumes.allows({21, 0}, 8, 1));
    EXPECT_TRUE(volumes.allows({-1, 0}, 8, 1));
}

TEST(LandmarkVolumes, BreadcrumbsFollowBothLegsAndRespectEarlierReservations) {
    const std::array<glm::vec2, 3> path{{{0, 0}, {8, 0}, {14, 8}}};
    LandmarkVolumes volumes;
    const auto trail = volumes.attract(path, 2, 4, 0, 0.5f);
    ASSERT_EQ(trail.size(), 8u);
    EXPECT_EQ(trail, volumes.attract(path, 2, 4, 0, 0.5f));
    EXPECT_NE(trail, volumes.attract(path, 2, 4, 1, 0.5f));
    EXPECT_NE(trail, volumes.attract(path, 1, 4, 0, 0.5f));
    EXPECT_EQ(trail.front(), glm::dvec2(1, 1.533203125));
    for (std::size_t i = 0; i < trail.size(); ++i) {
        const glm::dvec2 a(path[i / 4]), b(path[i / 4 + 1]);
        const auto d = b - a;
        const auto t = glm::dot(trail[i] - a, d) / glm::dot(d, d);
        EXPECT_NEAR(t, (static_cast<double>(i % 4) + 0.5) / 4, 1e-12);
        EXPECT_LE(glm::length(trail[i] - (a + t * d)), 2);
    }
    volumes.protect_radius({1, 0}, 2, 0);
    auto expected = trail;
    expected.erase(expected.begin());
    EXPECT_EQ(volumes.attract(path, 2, 4, 0, 0.5f), expected);
}

TEST(LandmarkVolumes, ExplicitPropExclusionUsesContactFootprintAndIgnoresCosmeticFraming) {
    Luminumbra::Client::App::KitProp prop;
    prop.footprint = {{2, -1}, {4, -1}, {4, 1}, {2, 1}};
    prop.contactCentroid = {3, 0};
    LandmarkVolumes volumes;
    volumes.frame({{0, 0}, {20, 0}, 1});
    EXPECT_TRUE(volumes.allows_prop(prop, {6, 0}, 2));
    volumes.protect_radius({0, 0}, 5, 1);
    EXPECT_TRUE(volumes.allows_prop(prop, {6, 0}, 1));
    EXPECT_FALSE(volumes.allows_prop(prop, {6, 0}, 2));
    EXPECT_TRUE(volumes.allows_prop(prop, {7, 0}, 2));
    volumes.protect_cone({{0, 0}, {0, 10}, 0.5f}, 0);
    EXPECT_FALSE(volumes.allows_prop(prop, {5, 8}, 2));
    EXPECT_TRUE(volumes.allows_prop(prop, {7, 8}, 2));
}

TEST(LandmarkVolumes, RejectsMalformedProtectAndFrameRulesWithoutPublishingAPartialResult) {
    LandmarkVolumes volumes;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (float bad : {-1.f, nan, inf}) {
        EXPECT_THROW(volumes.protect_radius({0, 0}, bad, 1), std::invalid_argument);
        EXPECT_THROW(volumes.protect_radius({0, 0}, 1, bad), std::invalid_argument);
        EXPECT_THROW(volumes.protect_cone({{0, 0}, {1, 1}, 1}, bad), std::invalid_argument);
        EXPECT_THROW(volumes.frame({{0, 0}, {1, 1}, bad}), std::invalid_argument);
    }
    EXPECT_THROW(volumes.protect_radius({nan, 0}, 1, 1), std::invalid_argument);
    EXPECT_THROW(volumes.frame({{0, 0}, {0, inf}, 1}), std::invalid_argument);
    EXPECT_THROW(volumes.frame({{0, 0}, {1, 0}, 0}), std::invalid_argument);
    EXPECT_THROW(volumes.protect_cone({{1, 1}, {1, 1}, 1}, 1), std::invalid_argument);
    EXPECT_TRUE(volumes.allows({0, 0}, 100, 0));
}

TEST(LandmarkVolumes, RejectsMalformedAttractRulesWithoutPublishingAPartialResult) {
    LandmarkVolumes volumes;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    std::array<glm::vec2, 3> path{{{0, 0}, {1, 1}, {1, 1}}};
    EXPECT_THROW(volumes.attract(path, 1, 1, 0, 1), std::invalid_argument);
    path.back().y = nan;
    EXPECT_THROW(volumes.attract(path, 1, 1, 0, 1), std::invalid_argument);
    path.back().y = 2;
    EXPECT_THROW(volumes.attract({}, 1, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, inf, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, -1, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, 1, 0, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, 1, 4096, 0, 1), std::invalid_argument);
    EXPECT_TRUE(volumes.allows({0, 0}, 100, 0));
}

TEST(LandmarkVolumes, LinkedStorylineFollowsAttractSplineAndStampsTraceField) {
    using namespace Luminumbra::Props;
    using Luminumbra::Authoring::LoadVariationSets;
    using Luminumbra::Client::TraceEvents;
    using Luminumbra::Rendering::TraceFieldRenderMirror;
    using Json = nlohmann::json;

    const Json variationDoc = {
        {"schema", "luminumbra.variation_set.v1"},
        {"kit_id", "convoy"},
        {"sets",
         {{{"id", "crates"},
           {"pool", {{{"part", "crate"}, {"weight", 1}}, {{"part", "chest"}, {"weight", 1}}}},
           {"tint_ramp", {{0, 0, 0}, {1, 1, 1}}},
           {"wear_range", {0, 1}},
           {"scale_range", {1, 1}},
           {"season_ramp", {1, 1, 1, 1}}},
          {{"id", "debris"},
           {"pool", {{{"part", "ash"}, {"weight", 1}}, {{"part", "splinter"}, {"weight", 1}}}},
           {"tint_ramp", {{0, 0, 0}, {1, 1, 1}}},
           {"wear_range", {0, 1}},
           {"scale_range", {1, 1}},
           {"season_ramp", {1, 1, 1, 1}}}}},
        {"bindings",
         {{"vignette_slots", {{"supply", "crates"}, {"litter", "debris"}}},
          {"loot", {{"rations", "crates"}}}}},
    };
    Defaults defaults;
    defaults.baseline = Digest("convoy");
    for (const auto* part : {"crate", "chest"}) {
        defaults.parts[{"convoy", part}][Tag::Body][0] = {100, 0, 0, 0, 0};
    }
    const auto sets = LoadVariationSets(variationDoc.dump(), "convoy", [&](const auto& part) {
        return defaults.parts.contains({"convoy", part}) || part == "ash" || part == "splinter";
    });

    const Json campDoc = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "convoy"},
        {"id", "camp"},
        {"storyline",
         {{"story_seed", "ambush"},
          {"order", 0},
          {"next", "drag_marks"},
          {"trace_stamps", {"drag", "scorch"}},
          {"story", {{"burn", 0.9}, {"damage", 0.8}}}}},
        {"slots",
         {{{"id", "stash"},
           {"pool", "supply"},
           {"class", "authority"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0, 0, 0}},
           {"loot_hook", "rations"}}}},
    };
    const Json dragDoc = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "convoy"},
        {"id", "drag_marks"},
        {"storyline",
         {{"story_seed", "ambush"},
          {"order", 1},
          {"previous", "camp"},
          {"next", "wreck"},
          {"trace_stamps", {"drag", "scorch"}}}},
        {"slots",
         {{{"id", "rubble"},
           {"pool", "litter"},
           {"class", "cosmetic"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0, 0, 0}}}}},
    };
    const Json wreckDoc = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "convoy"},
        {"id", "wreck"},
        {"storyline", {{"story_seed", "ambush"}, {"order", 2}, {"previous", "drag_marks"}}},
        {"slots",
         {{{"id", "hull"},
           {"pool", "supply"},
           {"class", "authority"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0, 0, 0}},
           {"loot_hook", "rations"}}}},
    };
    const auto storyline = Storyline::Link({Vignette::Load(campDoc.dump(), sets),
                                            Vignette::Load(dragDoc.dump(), sets),
                                            Vignette::Load(wreckDoc.dump(), sets)});

    // Build an attract spline heading toward the landmark at (60, 0) while respecting a
    // protected landmark radius.
    LandmarkVolumes volumes;
    volumes.protect_radius({30, 12}, 4, 0);
    const std::array<glm::vec2, 3> path{{{4.0f, 0.0f}, {32.0f, 0.0f}, {60.0f, 0.0f}}};
    const auto attractAnchors = volumes.attract(path, 1.5f, 4, 77, 0.5f);
    ASSERT_EQ(attractAnchors.size(), 8u);

    State server;
    server.identity.authority = Digest("convoy authority");
    server.identity.baseline = Digest("convoy");
    server.identity.scripts = server.identity.simulation = Digest("");
    server.identity.capabilities = kStoryCapability;
    server.allocator = 100;

    const auto ground =
        [](SupportRule, std::string_view, PositionMm anchor) -> std::optional<PositionMm> {
        anchor[1] = 2000;
        return anchor;
    };
    const StorylineSite site{4242, 1, 3};
    const auto deltas = storyline.place(server, defaults, site, attractAnchors, ground);
    ASSERT_EQ(deltas.size(), 2u);
    const auto placed = storyline.authority(server, site, attractAnchors);
    ASSERT_EQ(placed.size(), 3u);
    EXPECT_LT(placed[0].node.anchor[0], placed[1].node.anchor[0]);
    EXPECT_LT(placed[1].node.anchor[0], placed[2].node.anchor[0]);
    ASSERT_EQ(placed[0].pieces.size(), 1u);
    EXPECT_TRUE(placed[1].pieces.empty());
    ASSERT_EQ(placed[2].pieces.size(), 1u);
    EXPECT_EQ(placed[0].pieces[0].story[2], 230u);
    EXPECT_EQ(placed[2].pieces[0].story[2], 230u);
    EXPECT_EQ(placed[0].pieces[0].story[4], 204u);
    EXPECT_EQ(placed[2].pieces[0].story[4], 204u);

    // Replicate to a client replica and verify identical authority recovery.
    State replica;
    replica.identity = server.identity;
    replica.allocator = 100;
    for (const auto& wire : deltas) {
        ASSERT_TRUE(Apply(replica, wire, defaults));
    }
    EXPECT_EQ(storyline.authority(replica, site, attractAnchors), placed);

    // Emit trace stamps between linked vignettes along the attract spline into TraceEvents.
    const auto stamps = storyline.traceStamps(site, attractAnchors, ground, 4.0);
    ASSERT_GT(stamps.size(), 4u);
    TraceEvents events;
    events.apply_storyline_stamps(stamps, 10);
    events.mirror.publish(10);
    EXPECT_TRUE(events.mirror.active());
    for (const auto& stamp : stamps) {
        const glm::vec3 at(static_cast<float>(stamp.position[0]) * 0.001f,
                           static_cast<float>(stamp.position[1]) * 0.001f,
                           static_cast<float>(stamp.position[2]) * 0.001f);
        const unsigned flags = events.mirror.sample(at);
        EXPECT_GT(flags & TraceFieldRenderMirror::path_mask, 0u);
        EXPECT_NE(flags & TraceFieldRenderMirror::scorch, 0u);
        EXPECT_FLOAT_EQ(events.mirror.grass_scale(at), 0.0f);
    }
    // Off-spline ground remains untouched.
    EXPECT_EQ(events.mirror.sample({30.0f, 2.0f, 30.0f}), 0u);
    EXPECT_FLOAT_EQ(events.mirror.grass_scale({30.0f, 2.0f, 30.0f}), 1.0f);

    // Negative control: reversing the attract spline breaks progression toward the landmark.
    auto reversed = attractAnchors;
    std::reverse(reversed.begin(), reversed.end());
    const auto reversedPlan = storyline.plan(site, reversed);
    EXPECT_GT(reversedPlan[0].anchor[0], reversedPlan[2].anchor[0]);

    // Negative control: mutating the story-seed link refuses the chain cleanly.
    auto brokenWreck = wreckDoc;
    brokenWreck["storyline"]["story_seed"] = "different_story";
    EXPECT_THROW((void)Storyline::Link({Vignette::Load(campDoc.dump(), sets),
                                        Vignette::Load(dragDoc.dump(), sets),
                                        Vignette::Load(brokenWreck.dump(), sets)}),
                 std::invalid_argument);
}
} // namespace
