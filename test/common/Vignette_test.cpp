#include "materials/DecalStamps.h"
#include "props/PropCodec.h"
#include "props/Vignette.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace {
using namespace Luminumbra::Props;
using Luminumbra::Authoring::LoadVariationSets;
using Json = nlohmann::json;

Json Fixture(const char* name) {
    std::ifstream stream(std::filesystem::path(VIGNETTE_FIXTURES) / name);
    return Json::parse(stream);
}

Defaults CampDefaults() {
    Defaults result;
    result.baseline = Digest("camp");
    for (const auto* part : {"crate", "bag", "basket", "lamp", "torch", "candle"}) {
        result.parts[{"camp", part}][Tag::Body][0] = {100, 0, 0, 0, 0};
    }
    return result;
}

State Server() {
    State result;
    result.identity.authority = Digest("camp authority");
    result.identity.baseline = Digest("camp");
    result.identity.scripts = result.identity.simulation = Digest("");
    result.identity.capabilities = kStoryCapability;
    result.allocator = 42;
    return result;
}

std::optional<PositionMm> Support(SupportRule rule, std::string_view slot, PositionMm p) {
    if (rule == SupportRule::Socket) {
        EXPECT_EQ(slot, "lantern");
        p[1] = 1250;
    } else if (rule == SupportRule::Surface) {
        EXPECT_EQ(slot, "moss");
        p[1] = 750;
    }
    return p;
}

class StoryVignette : public testing::Test {
protected:
    Json data = Fixture("vignette.json");
    Json variations = Fixture("vignette_sets.json");
    Defaults defaults = CampDefaults();
    VignetteSite site{812, 3, -1, 2, 7};

    Vignette load(const std::set<std::string>& cultures = {}) const {
        const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
            return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
                   part == "pine";
        });
        return Vignette::Load(data.dump(), sets, cultures);
    }
};

TEST_F(StoryVignette, FullCompositionSpaceWithoutRepeatsWithinFiveHundredMetres) {
    const auto camp = load();
    using Composition = std::vector<std::string>;
    std::map<Composition, std::vector<Region>> observed;
    // Every cell centre in [-500,500) metres on both axes. Zero tolerated repeats.
    for (int x = -16; x < 16; ++x) {
        for (int z = -16; z < 16; ++z) {
            const VignetteSite candidate{site.seed, site.revision, x, z, 0};
            auto state = Server();
            ASSERT_FALSE(camp.place(state, defaults, candidate, Support).empty());
            auto pieces = camp.authority(state, candidate);
            const auto local = camp.cosmetics(candidate, Support);
            ASSERT_EQ(pieces.size(), 2u);
            ASSERT_EQ(local.size(), 3u);
            pieces.insert(pieces.end(), local.begin(), local.end());
            Composition key;
            for (const auto& piece : pieces) {
                key.push_back(piece.part);
            }
            auto& prior = observed[key];
            for (const auto& cell : prior) {
                const auto dx = (cell[0] - x) * 32;
                const auto dz = (cell[1] - z) * 32;
                ASSERT_GT(dx * dx + dz * dz, 500 * 500);
            }
            prior.push_back({x, z});
        }
    }
    EXPECT_EQ(observed.size(), 243u);
    for (const auto* a : {"crate", "bag", "basket"}) {
        for (const auto* b : {"lamp", "torch", "candle"}) {
            for (const auto* c : {"fern", "bark", "pine"}) {
                for (const auto* d : {"fern", "bark", "pine"}) {
                    for (const auto* e : {"fern", "bark", "pine"}) {
                        EXPECT_TRUE(observed.contains({a, b, c, d, e}));
                    }
                }
            }
        }
    }
}

TEST_F(StoryVignette, TwoReplicasAndLateJoinShareOnlyAuthorityBytes) {
    const auto camp = load();
    auto server = Server();
    const auto wire = camp.place(server, defaults, site, Support);
    ASSERT_FALSE(wire.empty());
    const auto live = camp.authority(server, site);
    ASSERT_EQ(live.size(), 2u);
    EXPECT_EQ(live.front().persistentId, 42u);
    EXPECT_EQ(live.front().lootHook, "rations");
    EXPECT_EQ(live.front().traceStamps, std::vector<std::string>{"drag"});
    EXPECT_GE(live.front().story[0], 102);
    EXPECT_LE(live.front().story[0], 153);
    EXPECT_EQ(live.front().story[1], 255);
    EXPECT_EQ(live.front().story[3], 51);
    EXPECT_EQ(live.front().story[4], 153);
    EXPECT_NEAR(static_cast<double>(live.front().position[0]), -15000, 250);
    EXPECT_EQ(live.back().position[1], 1250);
    const auto local = camp.cosmetics(site, Support);
    ASSERT_EQ(local.size(), 3u);
    EXPECT_EQ(local.front().persistentId, 0u);
    EXPECT_EQ(local.front().traceStamps, std::vector<std::string>{"dirt"});
    EXPECT_EQ(local.at(1).position[1], 750);
    auto first = Server();
    auto second = Server();
    ASSERT_TRUE(Apply(first, wire, defaults));
    ASSERT_TRUE(Apply(second, wire, defaults));
    Checkpoint saved;
    ASSERT_TRUE(Compact(server, defaults, saved));
    State late;
    ASSERT_TRUE(Resolve(saved, defaults, server.identity, late));
    for (const auto* replica : {&first, &second, &late}) {
        const auto client = load();
        EXPECT_EQ(replica->roots.size(), 2u);
        EXPECT_EQ(client.authority(*replica, site), live);
        EXPECT_EQ(client.cosmetics(site, Support), local);
        EXPECT_EQ(Canonical(*replica), Canonical(server));
    }

    // Remove all cosmetics from the content and compare every wire and checkpoint byte.
    auto& rows = data.at("slots");
    rows.erase(rows.begin() + 2, rows.end());
    auto control = Server();
    EXPECT_EQ(load().place(control, defaults, site, Support), wire);
    Checkpoint stripped;
    ASSERT_TRUE(Compact(control, defaults, stripped));
    EXPECT_EQ(saved.index, stripped.index);
    EXPECT_EQ(saved.pages, stripped.pages);
    rows = Fixture("vignette.json").at("slots");
    rows.erase(rows.begin(), rows.begin() + 2);
    const auto cosmeticOnly = load();
    auto empty = Server();
    EXPECT_TRUE(cosmeticOnly.place(empty, defaults, site, Support).empty());
    EXPECT_EQ(Canonical(empty), Canonical(Server()));
    EXPECT_EQ(cosmeticOnly.cosmetics(site, Support), local);
}

TEST_F(StoryVignette, CheckpointKeepsEditedLootAndRejectsUnnegotiatedStoryState) {
    const auto camp = load();
    auto server = Server();
    server.identity.capabilities = 0;
    EXPECT_THROW((void)camp.place(server, defaults, site, Support), std::invalid_argument);
    EXPECT_TRUE(server.roots.empty());
    server.identity.capabilities = kStoryCapability;
    ASSERT_FALSE(camp.place(server, defaults, site, Support).empty());
    auto& cache = server.roots.at(0);
    const auto id = cache.id;
    cache.components.at(Tag::Motion).at(0).at(0) = 700;
    cache.components.at(Tag::Story).at(0).at(0) = 17;
    Checkpoint saved;
    ASSERT_TRUE(Compact(server, defaults, saved));
    State restored;
    ASSERT_TRUE(Resolve(saved, defaults, server.identity, restored));
    const auto pieces = camp.authority(restored, site);
    ASSERT_EQ(pieces.size(), 2u);
    EXPECT_EQ(pieces.front().position.front(), 700);
    EXPECT_EQ(pieces.front().story.front(), 17);
    EXPECT_EQ(pieces.front().persistentId, id);
    EXPECT_EQ(pieces.front().lootHook, "rations");
    cache.components.at(Tag::Story).at(0).at(0) = Id{1} << 40;
    EXPECT_FALSE(Compact(server, defaults, saved));
}

TEST_F(StoryVignette, ConsumedLootIsNeverRespawnedAndSupportIsNotResampled) {
    auto server = Server();
    const auto camp = load();
    ASSERT_FALSE(camp.place(server, defaults, site, Support).empty());
    ASSERT_EQ(server.roots.size(), 2u);
    auto& loot = server.roots.front();
    loot.decision = Decision::Consumed;
    loot.reason = 1;
    loot.components.clear();
    Checkpoint saved;
    ASSERT_TRUE(Compact(server, defaults, saved));
    State restored;
    ASSERT_TRUE(Resolve(saved, defaults, server.identity, restored));
    EXPECT_TRUE(camp.place(restored, defaults, site, {}).empty());
    EXPECT_EQ(restored.allocator, 44u);
    const auto remaining = camp.authority(restored, site);
    ASSERT_EQ(remaining.size(), 1u);
    EXPECT_EQ(remaining.front().slot, "lantern");
    ++site.ordinal;
    EXPECT_FALSE(camp.place(restored, defaults, site, Support).empty());
    EXPECT_EQ(restored.allocator, 46u);
}

TEST_F(StoryVignette, RefusesEmptySingletonDisabledAndCultureDepletedPools) {
    auto& pool = variations.at("sets").front().at("pool");
    const auto original = pool;
    pool.clear();
    EXPECT_THROW(load(), std::invalid_argument);
    pool.push_back(original.front());
    try {
        (void)load();
        FAIL() << "single selectable part was admitted";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("at least two"), std::string_view::npos);
    }
    pool.push_back(original.back());
    pool.back()["weight"] = 0;
    EXPECT_THROW(load(), std::invalid_argument);
    pool = original;
    auto& rows = data.at("slots");
    rows.front()["part_cultures"] = {{"bag", {"coast"}}, {"basket", {"hill"}}};
    EXPECT_THROW(load(), std::invalid_argument);
    const auto coast = load({"coast"});
    std::set<std::string> choices;
    for (int x = -3; x < 3; ++x) {
        auto server = Server();
        site.cellX = x;
        ASSERT_FALSE(coast.place(server, defaults, site, Support).empty());
        choices.insert(server.roots.at(0).creation.part);
    }
    EXPECT_EQ(choices, (std::set<std::string>{"bag", "crate"}));
    rows.clear();
    EXPECT_THROW(load(), std::invalid_argument);
}

TEST_F(StoryVignette, WeightedCountsJitterAndStreamsFollowOnlyTheSiteAndSlot) {
    auto& rows = data.at("slots");
    rows.erase(rows.begin(), rows.begin() + 2);
    auto& leaves = rows.front();
    leaves.erase("cycle_stride");
    leaves["count"] = {2, 4};
    rows.erase(rows.begin() + 1, rows.end());
    auto& weights = variations.at("sets").back().at("pool");
    weights.front()["weight"] = 0;
    weights.back()["weight"] = 9;
    const auto camp = load();
    std::set<std::size_t> counts;
    int pine = 0;
    int bark = 0;
    for (site.ordinal = 0; site.ordinal < 128; ++site.ordinal) {
        const auto pieces = camp.cosmetics(site, Support);
        EXPECT_EQ(pieces, camp.cosmetics(site, Support));
        counts.insert(pieces.size());
        for (const auto& piece : pieces) {
            EXPECT_NEAR(static_cast<double>(piece.position[0]), -17000, 500);
            EXPECT_NE(piece.part, "fern");
            pine += piece.part == "pine" ? 1 : 0;
            bark += piece.part == "bark" ? 1 : 0;
        }
    }
    EXPECT_EQ(counts, (std::set<std::size_t>{2, 3, 4}));
    EXPECT_GT(bark, 0);
    EXPECT_GT(pine, 4 * bark);
    const auto before = camp.cosmetics(site, Support);
    ++site.revision;
    EXPECT_NE(before, camp.cosmetics(site, Support));
    --site.revision;
    ++site.seed;
    EXPECT_NE(before, camp.cosmetics(site, Support));
    rows.front().erase("count");
    rows.front()["probability"] = 0;
    EXPECT_TRUE(load().cosmetics(site, Support).empty());
}

TEST_F(StoryVignette, ResolvesSupportsAndKeepsSlotStreamsStableAcrossReordering) {
    const auto camp = load();
    const auto local = camp.cosmetics(site, Support);
    auto first = Server();
    const auto wire = camp.place(first, defaults, site, Support);
    auto& rows = data.at("slots");
    rows.front().swap(rows.back());
    const auto reordered = load();
    auto second = Server();
    EXPECT_EQ(reordered.place(second, defaults, site, Support), wire);
    EXPECT_EQ(reordered.cosmetics(site, Support), local);
    const auto groundOnly =
        [](SupportRule rule, std::string_view, PositionMm anchor) -> std::optional<PositionMm> {
        if (rule != SupportRule::Ground) {
            return std::nullopt;
        }
        return anchor;
    };
    auto flat = Server();
    ASSERT_FALSE(camp.place(flat, defaults, site, groundOnly).empty());
    const auto pieces = camp.authority(flat, site);
    ASSERT_EQ(pieces.size(), 1u);
    EXPECT_EQ(pieces.front().slot, "cache");
    EXPECT_EQ(pieces.front(), camp.authority(first, site).at(0));
    const auto y = pieces.front().rotation.at(1);
    EXPECT_GT(y, -0.174f);
    EXPECT_LT(y, 0.174f);
    EXPECT_EQ(camp.cosmetics(site, groundOnly).size(), 2u);
}

TEST_F(StoryVignette, RefusesInvalidOptionsAndAtomicPlacementFailure) {
    auto server = Server();
    auto missing = defaults;
    missing.parts.clear();
    EXPECT_THROW((void)load().place(server, missing, site, Support), std::invalid_argument);
    EXPECT_EQ(Canonical(server), Canonical(Server()));
    auto& cache = data.at("slots").front();
    cache["class"] = "cosmetic";
    EXPECT_THROW(load(), std::invalid_argument);
    cache["class"] = "authority";
    cache["story"]["burn"] = 1.1;
    EXPECT_THROW(load(), std::invalid_argument);
    cache["story"]["burn"] = 0;
    cache["probability"] = 1;
    EXPECT_THROW(load(), std::invalid_argument);
    cache.erase("probability");
    cache["pool"] = "missing";
    EXPECT_THROW(load(), std::invalid_argument);
}

std::vector<Json> StorylineFixtureJson() {
    Json camp = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "camp"},
        {"id", "burnt_camp"},
        {"storyline",
         {{"story_seed", "convoy_raid"},
          {"order", 0},
          {"next", "drag_site"},
          {"trace_stamps", {"drag", "scorch"}},
          {"story", {{"burn", 0.85}, {"damage", 0.7}}},
          {"story_jitter", {{"burn", 0.1}}}}},
        {"slots",
         {{{"id", "cache"},
           {"pool", "supply"},
           {"class", "authority"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {1, 0, 0}},
           {"loot_hook", "rations"},
           {"story", {{"age", 0.4}, {"burn", 0.0}}}},
          {{"id", "leaves"},
           {"pool", "litter"},
           {"class", "cosmetic"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {-1, 0, 0}},
           {"story", {{"burn", 0.0}}}}}},
    };
    Json dragSite = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "camp"},
        {"id", "drag_site"},
        {"storyline",
         {{"story_seed", "convoy_raid"},
          {"order", 1},
          {"previous", "burnt_camp"},
          {"next", "burnt_wreck"},
          {"trace_stamps", {"drag", "scorch"}}}},
        {"slots",
         {{{"id", "debris"},
           {"pool", "litter"},
           {"class", "cosmetic"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0, 0, 0}}}}},
    };
    Json wreck = {
        {"schema", "luminumbra.vignette.v1"},
        {"kit_id", "camp"},
        {"id", "burnt_wreck"},
        {"storyline", {{"story_seed", "convoy_raid"}, {"order", 2}, {"previous", "drag_site"}}},
        {"slots",
         {{{"id", "strongbox"},
           {"pool", "supply"},
           {"class", "authority"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0.5, 0, 0}},
           {"loot_hook", "rations"},
           {"story", {{"age", 0.2}, {"burn", 0.0}}}},
          {{"id", "lantern"},
           {"pool", "gear"},
           {"class", "authority"},
           {"support", "socket"},
           {"probability", 1},
           {"position", {-0.5, 1, 0}}},
          {{"id", "shards"},
           {"pool", "litter"},
           {"class", "cosmetic"},
           {"support", "ground"},
           {"count", {1, 1}},
           {"position", {0, 0, 1}}}}},
    };
    return {std::move(camp), std::move(dragSite), std::move(wreck)};
}

TEST_F(StoryVignette, LinkedStorylinePlacesInOrderAlongSplineWithTracesAndConsistentState) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto docs = StorylineFixtureJson();
    // Pass in non-sorted order to prove canonical progression ordering by storyline.order.
    const auto storyline = Storyline::Link({Vignette::Load(docs[2].dump(), sets),
                                            Vignette::Load(docs[0].dump(), sets),
                                            Vignette::Load(docs[1].dump(), sets)});
    EXPECT_EQ(storyline.kitId(), "camp");
    EXPECT_EQ(storyline.storySeed(), "convoy_raid");
    ASSERT_EQ(storyline.vignettes().size(), 3u);
    EXPECT_EQ(storyline.vignettes()[0].id(), "burnt_camp");
    EXPECT_EQ(storyline.vignettes()[1].id(), "drag_site");
    EXPECT_EQ(storyline.vignettes()[2].id(), "burnt_wreck");

    const std::array<glm::dvec2, 3> spline{{{0.0, 0.0}, {40.0, 0.0}, {64.0, 32.0}}};
    const StorylineSite chainSite{812, 3, 5};
    const auto planned = storyline.plan(chainSite, spline);
    ASSERT_EQ(planned.size(), 3u);
    EXPECT_EQ(planned, storyline.plan(chainSite, spline));
    EXPECT_EQ(planned[0].vignetteId, "burnt_camp");
    EXPECT_EQ(planned[1].vignetteId, "drag_site");
    EXPECT_EQ(planned[2].vignetteId, "burnt_wreck");
    EXPECT_DOUBLE_EQ(planned[0].arcLengthM, 0.0);
    EXPECT_DOUBLE_EQ(planned[1].arcLengthM, 40.0);
    EXPECT_DOUBLE_EQ(planned[2].arcLengthM, 80.0);
    EXPECT_LT(planned[0].arcLengthM, planned[1].arcLengthM);
    EXPECT_LT(planned[1].arcLengthM, planned[2].arcLengthM);
    EXPECT_EQ(planned[0].anchor, (PositionMm{0, 0, 0}));
    EXPECT_EQ(planned[1].anchor, (PositionMm{40'000, 0, 0}));
    EXPECT_EQ(planned[2].anchor, (PositionMm{64'000, 0, 32'000}));

    const auto flatGround =
        [](SupportRule rule, std::string_view, PositionMm anchor) -> std::optional<PositionMm> {
        anchor[1] = rule == SupportRule::Socket ? 1250 : 500;
        return anchor;
    };
    const auto stamps = storyline.traceStamps(chainSite, spline, flatGround, 10.0);
    EXPECT_EQ(stamps, storyline.traceStamps(chainSite, spline, flatGround, 10.0));
    ASSERT_EQ(stamps.size(), 16u);
    double previousArc = -1.0;
    int firstLegCount = 0;
    int secondLegCount = 0;
    const auto expectedStory = storyline.storyState(chainSite);
    EXPECT_GE(expectedStory[2], 191u);
    EXPECT_LE(expectedStory[2], 243u);
    EXPECT_EQ(expectedStory[4], 179u);
    for (const auto& stamp : stamps) {
        EXPECT_GE(stamp.arcLengthM, previousArc);
        previousArc = stamp.arcLengthM;
        EXPECT_EQ(stamp.story, expectedStory);
        EXPECT_EQ(stamp.position[1], 500);
        if (stamp.fromOrder == 0u) {
            EXPECT_EQ(stamp.toOrder, 1u);
            EXPECT_GT(stamp.arcLengthM, planned[0].arcLengthM);
            EXPECT_LT(stamp.arcLengthM, planned[1].arcLengthM);
            EXPECT_NEAR(stamp.direction[0], 1.0f, 1e-5f);
            EXPECT_NEAR(stamp.direction[1], 0.0f, 1e-5f);
            ++firstLegCount;
        } else {
            EXPECT_EQ(stamp.fromOrder, 1u);
            EXPECT_EQ(stamp.toOrder, 2u);
            EXPECT_GT(stamp.arcLengthM, planned[1].arcLengthM);
            EXPECT_LT(stamp.arcLengthM, planned[2].arcLengthM);
            EXPECT_NEAR(stamp.direction[0], 0.6f, 1e-5f);
            EXPECT_NEAR(stamp.direction[1], 0.8f, 1e-5f);
            ++secondLegCount;
        }
    }
    EXPECT_EQ(firstLegCount, 8);
    EXPECT_EQ(secondLegCount, 8);
}

TEST_F(StoryVignette, LinkedStorylineSharesStoryStateDecalsAndOverrides) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto docs = StorylineFixtureJson();
    const auto storyline = Storyline::Link({Vignette::Load(docs[2].dump(), sets),
                                            Vignette::Load(docs[0].dump(), sets),
                                            Vignette::Load(docs[1].dump(), sets)});
    const std::array<glm::dvec2, 3> spline{{{0.0, 0.0}, {40.0, 0.0}, {64.0, 32.0}}};
    const StorylineSite chainSite{812, 3, 5};
    const auto expectedStory = storyline.storyState(chainSite);
    const auto flatGround =
        [](SupportRule rule, std::string_view, PositionMm anchor) -> std::optional<PositionMm> {
        anchor[1] = rule == SupportRule::Socket ? 1250 : 500;
        return anchor;
    };

    // Every authority and cosmetic piece across the linked chain shares the exact realized
    // burn and damage state, and DecalStamps derives matching damage decals on both ends.
    auto server = Server();
    const auto deltas = storyline.place(server, defaults, chainSite, spline, flatGround);
    ASSERT_EQ(deltas.size(), 2u);
    const auto authNodes = storyline.authority(server, chainSite, spline);
    const auto cosNodes = storyline.cosmetics(chainSite, spline, flatGround);
    ASSERT_EQ(authNodes.size(), 3u);
    ASSERT_EQ(cosNodes.size(), 3u);
    ASSERT_EQ(authNodes[0].pieces.size(), 1u);
    EXPECT_TRUE(authNodes[1].pieces.empty());
    ASSERT_EQ(authNodes[2].pieces.size(), 2u);
    for (const auto& resolved : authNodes) {
        for (const auto& piece : resolved.pieces) {
            EXPECT_EQ(piece.story[2], expectedStory[2]);
            EXPECT_EQ(piece.story[4], expectedStory[4]);
        }
    }
    for (const auto& resolved : cosNodes) {
        ASSERT_FALSE(resolved.pieces.empty());
        for (const auto& piece : resolved.pieces) {
            EXPECT_EQ(piece.story[2], expectedStory[2]);
            EXPECT_EQ(piece.story[4], expectedStory[4]);
        }
    }
    const auto decals = Luminumbra::Materials::DecalManifest::LoadFile(
        (std::filesystem::path(VIGNETTE_FIXTURES) / "story_stamps.json").string());
    const auto campDecals = Luminumbra::Materials::PlaceStamps(
        decals, "panel", 99, {}, ToStoryState(authNodes[0].pieces[0].story));
    const auto wreckDecals = Luminumbra::Materials::PlaceStamps(
        decals, "panel", 99, {}, ToStoryState(authNodes[2].pieces[0].story));
    ASSERT_EQ(campDecals.size(), 2u);
    ASSERT_EQ(wreckDecals.size(), campDecals.size());
    for (std::size_t i = 0; i < campDecals.size(); ++i) {
        EXPECT_EQ(campDecals[i].stampIndex, wreckDecals[i].stampIndex);
        EXPECT_EQ(campDecals[i].slotIndex, wreckDecals[i].slotIndex);
        EXPECT_EQ(campDecals[i].layer, wreckDecals[i].layer);
        EXPECT_FLOAT_EQ(campDecals[i].weight, wreckDecals[i].weight);
    }

    // Explicit story override propagates uniformly across camp, drag_site, wreck, and traces.
    StorylineSite floodedSite = chainSite;
    floodedSite.ordinal = 6;
    floodedSite.storyOverride = {0, 0, 0, 220, 0};
    floodedSite.storyOverrideMask = {false, false, true, true, false};
    auto floodedServer = Server();
    ASSERT_EQ(storyline.place(floodedServer, defaults, floodedSite, spline, flatGround).size(), 2u);
    const auto floodedAuth = storyline.authority(floodedServer, floodedSite, spline);
    ASSERT_EQ(floodedAuth.size(), 3u);
    ASSERT_EQ(floodedAuth[0].pieces.size(), 1u);
    ASSERT_EQ(floodedAuth[2].pieces.size(), 2u);
    EXPECT_EQ(floodedAuth[0].pieces[0].story[2], 0u);
    EXPECT_EQ(floodedAuth[0].pieces[0].story[3], 220u);
    EXPECT_EQ(floodedAuth[2].pieces[0].story[2], 0u);
    EXPECT_EQ(floodedAuth[2].pieces[0].story[3], 220u);
}

TEST_F(StoryVignette, LinkedStorylineAuthorityReplicatesPersistsAndExcludesCosmetics) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    auto docs = StorylineFixtureJson();
    const auto loadChain = [&](const std::vector<Json>& list) {
        std::vector<Vignette> items;
        items.reserve(list.size());
        for (const auto& doc : list) {
            items.push_back(Vignette::Load(doc.dump(), sets));
        }
        return Storyline::Link(std::move(items));
    };
    const auto storyline = loadChain(docs);
    const std::array<glm::dvec2, 2> spline{{{0.0, 0.0}, {60.0, 0.0}}};
    const StorylineSite chainSite{812, 3, 9};
    const auto supportFn =
        [](SupportRule rule, std::string_view, PositionMm anchor) -> std::optional<PositionMm> {
        anchor[1] = rule == SupportRule::Socket ? 1250 : 0;
        return anchor;
    };

    auto server = Server();
    const auto deltas = storyline.place(server, defaults, chainSite, spline, supportFn);
    ASSERT_EQ(deltas.size(), 2u);
    const auto live = storyline.authority(server, chainSite, spline);
    const auto local = storyline.cosmetics(chainSite, spline, supportFn);

    auto first = Server();
    auto second = Server();
    for (const auto& wire : deltas) {
        ASSERT_TRUE(Apply(first, wire, defaults));
        ASSERT_TRUE(Apply(second, wire, defaults));
    }
    Checkpoint saved;
    ASSERT_TRUE(Compact(server, defaults, saved));
    State late;
    ASSERT_TRUE(Resolve(saved, defaults, server.identity, late));
    for (const auto* replica : {&first, &second, &late}) {
        EXPECT_EQ(replica->roots.size(), 3u);
        EXPECT_EQ(storyline.authority(*replica, chainSite, spline), live);
        EXPECT_EQ(Canonical(*replica), Canonical(server));
    }

    // Consumed wreck loot never respawns and support is not queried again.
    ASSERT_EQ(live[2].pieces.size(), 2u);
    const Id consumedId = live[2].pieces.front().persistentId;
    const auto consumedIt =
        std::ranges::find_if(late.roots, [&](const Record& rec) { return rec.id == consumedId; });
    ASSERT_NE(consumedIt, late.roots.end());
    consumedIt->decision = Decision::Consumed;
    consumedIt->reason = 1;
    consumedIt->components.clear();
    Checkpoint afterLoot;
    ASSERT_TRUE(Compact(late, defaults, afterLoot));
    State reopened;
    ASSERT_TRUE(Resolve(afterLoot, defaults, server.identity, reopened));
    EXPECT_TRUE(storyline.place(reopened, defaults, chainSite, spline, {}).empty());
    const auto remaining = storyline.authority(reopened, chainSite, spline);
    ASSERT_EQ(remaining.size(), 3u);
    EXPECT_EQ(remaining[0].pieces.size(), 1u);
    EXPECT_EQ(remaining[2].pieces.size(), 1u);
    EXPECT_NE(remaining[2].pieces.front().persistentId, consumedId);

    // Stripping cosmetic slots from authority vignettes leaves wire deltas and checkpoint
    // identical.
    docs[0]["slots"].erase(docs[0]["slots"].begin() + 1);
    docs[2]["slots"].erase(docs[2]["slots"].begin() + 2);
    const auto strippedChain = loadChain(docs);
    auto control = Server();
    const auto strippedDeltas =
        strippedChain.place(control, defaults, chainSite, spline, supportFn);
    EXPECT_EQ(strippedDeltas, deltas);
    Checkpoint strippedSaved;
    ASSERT_TRUE(Compact(control, defaults, strippedSaved));
    EXPECT_EQ(saved.index, strippedSaved.index);
    EXPECT_EQ(saved.pages, strippedSaved.pages);
    EXPECT_EQ(storyline.cosmetics(chainSite, spline, supportFn), local);

    // Atomic placement failure: missing defaults for wreck's lantern leaves server untouched.
    auto brokenDefaults = defaults;
    for (const auto* part : {"lamp", "torch", "candle"}) {
        brokenDefaults.parts.erase({"camp", part});
    }
    auto untouched = Server();
    EXPECT_THROW((void)storyline.place(untouched, brokenDefaults, chainSite, spline, supportFn),
                 std::invalid_argument);
    EXPECT_EQ(Canonical(untouched), Canonical(Server()));
}

TEST_F(StoryVignette, LinkedStorylineRefusesBrokenLinksInvalidSchemaAndMalformedSplines) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto loadOne = [&](const Json& doc) {
        return Vignette::Load(doc.dump(), sets);
    };

    // Single-vignette closed schema negative controls.
    {
        auto bad = StorylineFixtureJson()[0];
        bad["unexpected_root"] = 1;
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["unknown_field"] = true;
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"].erase("story_seed");
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["order"] = true;
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["order"] = 64;
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["previous"] = "other";
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["next"] = "burnt_camp";
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[1];
        bad["storyline"]["next"] = "burnt_camp";
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["trace_stamps"] = {"drag", "drag"};
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }
    {
        auto bad = StorylineFixtureJson()[0];
        bad["storyline"]["story"]["burn"] = 1.5;
        EXPECT_THROW((void)loadOne(bad), std::invalid_argument);
    }

    // Storyline linking negative controls.
}

TEST_F(StoryVignette, LinkedStorylineRefusesBrokenLinks) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto linkAll = [&](const std::vector<Json>& list) {
        std::vector<Vignette> items;
        items.reserve(list.size());
        for (const auto& doc : list) {
            items.push_back(Vignette::Load(doc.dump(), sets));
        }
        return Storyline::Link(std::move(items));
    };
    {
        const auto docs = StorylineFixtureJson();
        EXPECT_THROW((void)linkAll({docs[0]}), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[1].erase("storyline");
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[0]["storyline"]["next"] = "unknown_node";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["previous"] = "unknown_node";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[0]["storyline"]["next"] = "burnt_wreck";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["next"] = "burnt_camp";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
}

TEST_F(StoryVignette, LinkedStorylineRefusesMismatchedMetadata) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto linkAll = [&](const std::vector<Json>& list) {
        std::vector<Vignette> items;
        items.reserve(list.size());
        for (const auto& doc : list) {
            items.push_back(Vignette::Load(doc.dump(), sets));
        }
        return Storyline::Link(std::move(items));
    };
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["story_seed"] = "other_raid";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["id"] = "burnt_camp";
        docs[2]["storyline"]["previous"] = "drag_site";
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["order"] = 3;
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["trace_stamps"] = {"drag"};
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["story"] = {{"burn", 0.1}};
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }
    {
        auto docs = StorylineFixtureJson();
        docs[2]["storyline"]["story_jitter"] = {{"burn", 0.5}};
        EXPECT_THROW((void)linkAll(docs), std::invalid_argument);
    }

    // Spline and site validation negative controls.
}

TEST_F(StoryVignette, LinkedStorylineRefusesMalformedSplinesAndSites) {
    const auto sets = LoadVariationSets(variations.dump(), "camp", [&](const auto& part) {
        return defaults.parts.contains({"camp", part}) || part == "fern" || part == "bark" ||
               part == "pine";
    });
    const auto linkAll = [&](const std::vector<Json>& list) {
        std::vector<Vignette> items;
        items.reserve(list.size());
        for (const auto& doc : list) {
            items.push_back(Vignette::Load(doc.dump(), sets));
        }
        return Storyline::Link(std::move(items));
    };
    const auto validChain = linkAll(StorylineFixtureJson());
    const StorylineSite chainSite{812, 3, 1};
    const std::array<glm::dvec2, 1> tooShort{{{0.0, 0.0}}};
    const std::array<glm::dvec2, 2> coincident{{{5.0, 5.0}, {5.0, 5.0}}};
    const std::array<glm::dvec2, 2> nonFinite{
        {{0.0, 0.0}, {std::numeric_limits<double>::quiet_NaN(), 10.0}}};
    const std::array<glm::dvec2, 2> goodSpline{{{0.0, 0.0}, {20.0, 0.0}}};
    EXPECT_THROW((void)validChain.plan(chainSite, tooShort), std::invalid_argument);
    EXPECT_THROW((void)validChain.plan(chainSite, coincident), std::invalid_argument);
    EXPECT_THROW((void)validChain.plan(chainSite, nonFinite), std::invalid_argument);
    EXPECT_THROW((void)validChain.plan(StorylineSite{812, 0, 1}, goodSpline),
                 std::invalid_argument);
    EXPECT_THROW((void)validChain.traceStamps(chainSite, goodSpline, Support, 0.0),
                 std::invalid_argument);
    EXPECT_THROW((void)validChain.traceStamps(chainSite, goodSpline, Support, 100.0),
                 std::invalid_argument);
}
} // namespace
