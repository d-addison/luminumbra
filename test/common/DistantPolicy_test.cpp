#include "../support/SystemConfigVariants.h"
#include "ai/CreatureSpeciesRegistry.h"
#include "ai/DistantPolicy.h"
#include "components/CreatureComponents.h"
#include "world/TerrainPresetLoader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>

namespace {
using luminumbra::ai::DistantPolicy;
using luminumbra::ai::DistantPopulation;
using Luminumbra::Components::CreatureSpeciesId16;
using Luminumbra::TestSupport::SpeciesIdentityFixture;
using Json = nlohmann::json;

constexpr auto document = R"({
    "schema":"luminumbra.distant_policy.v1",
    "population":{"max_creatures":3,"max_per_region":1,"max_per_species":2},
    "creature_species":{"deer":{"promote_distance_m":65535,"coarse_need_rate_ppm":1000000,
        "coarse_travel_m_per_cadence":512,"reproduce_cadences":0,"lifespan_cadences":4294967295}}
})";

TEST(DistantPolicyTest, CanonicalRoundTripAndAtomicRosterLimits) {
    SpeciesIdentityFixture fixture;
    fixture.Write("elk.json", R"({"id":"elk"})");
    fixture.Write("wolf.json", R"({"id":"wolf"})");
    const auto preset = fixture.Resolve();
    ASSERT_TRUE(preset.ok);
    const auto& inventory = *preset.params.worldgen_dependencies;
    auto input = Json::parse(document);
    auto& rows = input.at("creature_species");
    rows["elk"] = rows.at("deer");
    DistantPolicy first, second;
    std::string error;
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(4), inventory, first, error)) << error;
    ASSERT_TRUE(DistantPolicy::Parse(first.CanonicalBytes(), inventory, second, error)) << error;
    EXPECT_EQ(first.CanonicalBytes(), second.CanonicalBytes());
    EXPECT_EQ(first.Identity(), second.Identity());
    EXPECT_EQ(first.Identity().size(), 48u);
    const auto deer = CreatureSpeciesId16("deer");
    const auto elk = CreatureSpeciesId16("elk");
    ASSERT_NE(second.Find(deer), nullptr);
    EXPECT_EQ(second.Find(deer)->lifespan_cadences, 4294967295u);
    EXPECT_EQ(second.Find(CreatureSpeciesId16("wolf")), nullptr);
    DistantPopulation counts;
    EXPECT_FALSE(second.TryAdd(counts, CreatureSpeciesId16("wolf"), 1, 0));
    ASSERT_TRUE(second.TryAdd(counts, deer, 1, 0));
    EXPECT_FALSE(second.TryAdd(counts, elk, 1, 0));
    ASSERT_TRUE(second.TryAdd(counts, deer, 1, -1));
    EXPECT_FALSE(second.TryAdd(counts, deer, 1, -2));
    ASSERT_TRUE(second.TryAdd(counts, elk, 1, -2));
    EXPECT_FALSE(second.TryAdd(counts, elk, 1, -3));
    EXPECT_EQ(counts.total, 3u);
    EXPECT_EQ(counts.regions.size(), 3u);
    EXPECT_EQ(counts.species.size(), 2u);
}

TEST(DistantPolicyTest, FoundersAreOptionalBoundedAndPartOfPopulationIdentity) {
    SpeciesIdentityFixture fixture;
    fixture.Write("elk.json", R"({"id":"elk"})");
    const auto preset = fixture.Resolve();
    ASSERT_TRUE(preset.ok);
    const auto& inventory = *preset.params.worldgen_dependencies;
    DistantPolicy policy;
    std::string error;
    ASSERT_TRUE(DistantPolicy::Parse(document, inventory, policy, error)) << error;
    EXPECT_FALSE(policy.Founders());
    const auto legacy = policy.Identity();
    auto input = Json::parse(document);
    auto& founders = input["population"]["founders"];
    founders = Json::array();
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    const auto& none = policy.Founders();
    if (!none)
        FAIL() << "an empty founder list was dropped";
    EXPECT_TRUE(none->empty());
    EXPECT_NE(policy.Identity(), legacy);
    const auto empty = policy.Identity();
    founders.push_back("deer");
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    const auto& deer = policy.Founders();
    if (!deer)
        FAIL() << "the founder list was dropped";
    ASSERT_EQ(deer->size(), 1u);
    EXPECT_EQ(deer->front(), CreatureSpeciesId16("deer"));
    const auto identity = policy.Identity();
    EXPECT_EQ(identity.substr(0, 32), legacy.substr(0, 32));
    EXPECT_NE(identity, empty);
    ASSERT_TRUE(DistantPolicy::Parse(policy.CanonicalBytes(), inventory, policy, error)) << error;
    EXPECT_EQ(policy.Identity(), identity);
    for (const auto& invalid : Json::array({nullptr,
                                            "deer",
                                            Json::array({123}),
                                            Json::array({"elk"}),
                                            Json::array({"missing"}),
                                            Json::array({"deer", "deer"})})) {
        founders = invalid;
        EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
        EXPECT_EQ(policy.Identity(), identity);
    }
    input["population"]["max_creatures"] = 32;
    input["population"]["max_per_region"] = 32;
    input["population"]["max_per_species"] = 32;
    founders = Json::array();
    for (unsigned i = 0; i <= DistantPolicy::kMaxFounders; ++i)
        founders.push_back("deer");
    EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
    EXPECT_EQ(policy.Identity(), identity);
}

TEST(DistantPolicyTest, PlantOverridesAreBoundedAndPartOfPolicyIdentity) {
    SpeciesIdentityFixture fixture;
    const auto preset = fixture.Resolve();
    ASSERT_TRUE(preset.ok);
    const auto& inventory = *preset.params.worldgen_dependencies;
    auto input = Json::parse(document);
    DistantPolicy policy;
    std::string error;
    ASSERT_TRUE(DistantPolicy::Parse(document, inventory, policy, error)) << error;
    EXPECT_FALSE(policy.HasPlantRules());
    const auto original = policy.Identity();
    auto& plant = input["plant_species"]["wheat"];
    plant = {{"max_cadence_shift", 1}, {"resume_cap_ticks", 0}};
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    EXPECT_TRUE(policy.HasPlantRules());
    EXPECT_NE(policy.Identity(), original);
    const auto fast = policy.Identity();
    plant["max_cadence_shift"] = 8;
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    EXPECT_NE(policy.Identity(), fast);
    const auto slow = policy.Identity();
    plant["resume_cap_ticks"] = 36000;
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    EXPECT_NE(policy.Identity(), slow);
    const auto capped = policy.Identity();
    for (const auto& invalid : Json::array({0, 9, -1, 1.0, true, "1"})) {
        plant["max_cadence_shift"] = invalid;
        EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
        EXPECT_EQ(policy.Identity(), capped);
    }
    plant["max_cadence_shift"] = 1;
    plant["resume_cap_ticks"] = 36001;
    EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
    EXPECT_EQ(policy.Identity(), capped);
}

TEST(DistantPolicyTest, MalformedUnknownDuplicateAndOutOfRangeRefuseWithoutReplacement) {
    SpeciesIdentityFixture fixture;
    const auto preset = fixture.Resolve();
    ASSERT_TRUE(preset.ok);
    const auto& inventory = *preset.params.worldgen_dependencies;
    DistantPolicy policy;
    std::string error;
    ASSERT_TRUE(DistantPolicy::Parse(document, inventory, policy, error)) << error;
    const auto original = policy.Identity();
    const auto refuse = [&](const std::string& bytes) {
        SCOPED_TRACE(bytes.substr(0, 512));
        EXPECT_FALSE(DistantPolicy::Parse(bytes, inventory, policy, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(policy.Identity(), original);
    };
    refuse("");
    refuse(std::string(document) + '\0');
    refuse(std::string(DistantPolicy::kMaxDocumentBytes, ' ') + document);
    const auto replace = [&](std::string_view key, std::string_view value) {
        std::string edited(document);
        refuse(edited.replace(edited.find(key), key.size(), value));
    };
    replace("v1", "v2");
    replace("deer", "wolf");
    replace(R"("deer")", R"("deer":{},"d\u0065er")");
    replace(R"("schema")", R"("schema":0,"schema")");
    replace(R"("max_creatures")", R"("max_creatures":0,"max_creatures")");
    replace(R"("promote_distance_m")", R"("extra":1,"promote_distance_m")");
    replace(R"("max_per_species":2)", R"("max_per_species":4)");
    replace(R"("max_per_region":1)", R"("max_per_region":0)");
    for (const auto* bad :
         {"0", "-1", "16385", "3.0", "true", "null", R"("3")", "18446744073709551616"})
        replace(R"("max_creatures":3)", std::string(R"("max_creatures":)") + bad);
    replace("65535", "65536");
    replace("1000000", "1000001");
    replace("512", "513");
    replace("4294967295", "4294967296");
    replace(R"("reproduce_cadences":0,)", "");
}

TEST(DistantPolicyTest, RegisteredSpeciesFolderIsCheckedAndBoundLikeTheDefaultOne) {
    SpeciesIdentityFixture fixture;
    std::shared_ptr<const DistantPolicy> composed;
    const auto data = fixture.Root() / "data";
    ASSERT_TRUE(DistantPolicy::LoadSessionPreset(fixture.Preset(), data, true, composed).ok);
    std::filesystem::create_directories(data / "mygame");
    std::filesystem::rename(fixture.Directory(), data / "mygame/animals");
    const auto resolve = [&](const std::string& folder,
                             std::shared_ptr<const DistantPolicy>& policy) {
        const Luminumbra::world::WorldgenContentRoots roots{.species = folder};
        return DistantPolicy::LoadSessionPreset(fixture.Preset(), data, true, policy, {}, roots);
    };
    // Species files outside the default folder still take part in the policy identity.
    const auto extra = data / "mygame/animals/zz_extra.json";
    std::ofstream(extra) << R"({"id":"zz_extra","rarity":0.25})";
    std::shared_ptr<const DistantPolicy> first;
    ASSERT_TRUE(resolve("mygame/animals", first).ok);
    std::ofstream(extra) << R"({"id":"zz_extra","rarity":0.5})";
    std::shared_ptr<const DistantPolicy> second;
    ASSERT_TRUE(resolve("mygame/animals", second).ok);
    EXPECT_NE(first->Identity(), second->Identity());
    // They also get the strict checks.
    std::ofstream(extra) << R"({"id":"zz_extra","rarity":1.1})";
    EXPECT_FALSE(resolve("mygame/animals", second).ok);
}

TEST(DistantPolicyTest, RegionalResolutionRejectsLenientSpeciesFallbackAndBadOptionalFile) {
    SpeciesIdentityFixture fixture;
    std::shared_ptr<const DistantPolicy> policy;
    const auto resolve = [&](bool enabled) {
        return DistantPolicy::LoadSessionPreset(
            fixture.Preset(), fixture.Root() / "data", enabled, policy);
    };
    ASSERT_TRUE(resolve(true).ok);
    const auto previous = policy;
    ASSERT_NE(previous, nullptr);
    EXPECT_FALSE(previous->Authored());
    for (const auto* text : {R"({"id":"deer"})",
                             R"({"id":"elk","rarity":1.1})",
                             R"({"id":"elk","brain":{"typo":1}})",
                             R"({"id":"elk","id":"wolf"})",
                             R"({"id":"elk","genome_ranges":{"move_speed":[2,1]}})",
                             "{"}) {
        SCOPED_TRACE(text);
        fixture.Write("bad.json", text);
        const auto rejected = resolve(true);
        EXPECT_FALSE(rejected.ok);
        EXPECT_TRUE(rejected.preset_content_hash.empty());
        EXPECT_EQ(previous, policy);
    }
    std::filesystem::remove(fixture.Directory() / "bad.json");
    ASSERT_EQ(CreatureSpeciesId16("bird559"), CreatureSpeciesId16("bird634"));
    fixture.Write("a.json", R"({"id":"bird559"})");
    fixture.Write("b.json", R"({"id":"bird634"})");
    EXPECT_FALSE(resolve(true).ok);
    std::filesystem::remove(fixture.Directory() / "a.json");
    std::filesystem::remove(fixture.Directory() / "b.json");
    fixture.Write("bad.json", std::string(R"({"id":"elk"})") + '\0' + "trailing");
    EXPECT_FALSE(resolve(true).ok);
    std::filesystem::remove(fixture.Directory() / "bad.json");
    const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
    std::filesystem::create_directories(path);
    EXPECT_FALSE(resolve(true).ok);
    std::filesystem::remove(path);
    std::ofstream(path) << "{}";
    EXPECT_FALSE(resolve(true).ok);
    ASSERT_TRUE(resolve(false).ok);
    EXPECT_EQ(policy, nullptr);
}

// The shipped file is what gives a new world its persistent animals.
TEST(DistantPolicyTest, ShippedPopulationCoversEverySpeciesAndBiome) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream file(root / "worlds/atlas/presets/default.json");
    std::shared_ptr<const DistantPolicy> policy;
    const auto preset =
        DistantPolicy::LoadSessionPreset(Json::parse(file), root / "data", true, policy);
    ASSERT_TRUE(preset.ok) << (preset.errors.empty() ? "" : preset.errors.front());
    ASSERT_TRUE(policy && policy->Authored());
    const auto& listed = policy->Founders();
    if (!listed)
        FAIL() << "the default preset lists no founders";
    const auto& world = *preset.params.worldgen_dependencies;
    const auto& founders = *listed;

    std::size_t kinds = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(root / "data/common/creatures/species")) {
        const auto name = entry.path().stem().string();
        EXPECT_NE(std::ranges::find(founders, CreatureSpeciesId16(name.c_str())), founders.end())
            << name;
        ++kinds;
    }
    EXPECT_EQ(kinds, world.species_table->size());

    ASSERT_GT(world.biome_table.size(), 0u);
    for (std::size_t i = 0; i < world.biome_table.size(); ++i) {
        const auto& biome = world.biome_table.name_for(static_cast<std::uint8_t>(i));
        const auto animals = std::ranges::count_if(
            founders, [&](auto id) { return world.species_table->Find(id)->lives_in(biome); });
        // Calm: a few animals in each 512 m region, never none and never a crowd.
        EXPECT_GE(animals, 3) << biome;
        EXPECT_LE(animals, 16) << biome;
    }
}
} // namespace
