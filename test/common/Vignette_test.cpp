#include "props/PropCodec.h"
#include "props/Vignette.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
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
} // namespace
