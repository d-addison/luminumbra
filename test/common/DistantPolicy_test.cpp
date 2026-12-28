#include "../support/SystemConfigVariants.h"
#include "ai/CreatureSpeciesRegistry.h"
#include "ai/DistantPolicy.h"
#include "components/CreatureComponents.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/RegionPopulator.h"
#include "world/TerrainPresetLoader.h"
#include "world/WildlifeGround.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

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

TEST(DistantPolicyTest, GrowthIsContinuousAndRejectsUnknownOrUnsafeValues) {
    namespace A = luminumbra::ai;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::size_t checked = 0;
    for (const auto& path :
         std::filesystem::directory_iterator(root / "data/common/creatures/species")) {
        if (path.path().extension() != ".json")
            continue;
        SCOPED_TRACE(path.path().string());
        std::ifstream file(path.path());
        const auto row = Json::parse(file);
        A::CreatureSpecies species;
        std::string error;
        ASSERT_TRUE(A::ParseCreatureSpecies(row, species, error)) << error;
        if (!species.growth)
            FAIL() << "Expected a growth profile";
        const auto& g = *species.growth;
        const auto life = g.Lifetime(360000);
        const auto adult = g.Maturity(life);
        const auto old = life * g.old_percent / 100;
        ASSERT_GT(adult, 0u);
        ASSERT_LT(adult, old);
        EXPECT_EQ(g.Stage(adult - 1, life), A::LifeStage::Young);
        EXPECT_EQ(g.Stage(adult, life), A::LifeStage::Adult);
        EXPECT_EQ(g.Stage(old, life), A::LifeStage::Old);
        EXPECT_EQ(g.At(0, life), g.young);
        EXPECT_EQ(g.At(adult - 1, life), g.adult);
        EXPECT_EQ(g.At(adult, life), g.adult);
        EXPECT_EQ(g.At(old - 1, life), g.At(old, life));
        EXPECT_EQ(g.At(life, life), g.old);
        EXPECT_NE(g.young.head, g.adult.head);
        EXPECT_NE(g.young.gait, g.adult.gait);
        EXPECT_NE(g.old.gait, g.adult.gait);
        const auto refuse = [&](auto mutate) {
            auto bad = row;
            mutate(bad["growth"]);
            EXPECT_FALSE(A::ParseCreatureSpecies(bad, species, error));
        };
        refuse([](auto& g) { g["unknown"] = 1u; });
        refuse([](auto& g) { g["young"]["legs"] = 1.0; });
        refuse([](auto& g) { g["old"]["speed"] = 1001u; });
        refuse([](auto& g) { g["old"]["voice"] = -1; });
        refuse([](auto& g) { g["adult"]["eye_mm"] = 4000u; });
        refuse([](auto& g) {
            g["adult"]["height_mm"] = 250u;
            g["adult"]["radius_mm"] = 200u;
        });
        refuse([](auto& g) { g["young"].erase("head"); });
        refuse([](auto& g) { g["maturity_percent"] = 0u; });
        ++checked;
    }
    EXPECT_GE(checked, 10u);
}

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

TEST(DistantPolicyTest, WildlifeBoundsAreOptionalCheckedAndPartOfPopulationIdentity) {
    SpeciesIdentityFixture fixture;
    const auto preset = fixture.Resolve();
    ASSERT_TRUE(preset.ok);
    const auto& inventory = *preset.params.worldgen_dependencies;
    DistantPolicy policy;
    std::string error;
    ASSERT_TRUE(DistantPolicy::Parse(document, inventory, policy, error)) << error;
    EXPECT_FALSE(policy.Bounds());
    // A policy from before the bounds keeps its bytes, so its worlds keep their identity.
    EXPECT_EQ(policy.CanonicalBytes().find("bounds"), std::string::npos);
    DistantPopulation open;
    policy.Arrive(open, {0, 0}, true);
    EXPECT_TRUE(open.squares.empty());
    EXPECT_TRUE(policy.SquareOpen(open, {0, 0}, true));
    const auto legacy = policy.Identity();

    auto input = Json::parse(document);
    auto& bounds = input["population"]["bounds"];
    const Json valid{{"player_distance_m", 12},
                     {"predator_distance_m", 64},
                     {"animals_per_square", 2},
                     {"predators_per_square", 1},
                     {"active_near_player", 2},
                     {"generalists", Json::array({"deer"})}};
    bounds = valid;
    ASSERT_TRUE(DistantPolicy::Parse(input.dump(), inventory, policy, error)) << error;
    ASSERT_TRUE(policy.Bounds());
    const auto parsed = policy.Bounds().value_or(luminumbra::ai::WildlifeBounds{});
    EXPECT_TRUE(parsed.generalists.contains(CreatureSpeciesId16("deer")));
    EXPECT_NE(policy.Identity(), legacy);
    const auto identity = policy.Identity();
    ASSERT_TRUE(DistantPolicy::Parse(policy.CanonicalBytes(), inventory, policy, error)) << error;
    EXPECT_EQ(policy.Identity(), identity);

    DistantPopulation counts;
    policy.Arrive(counts, {0, 0}, true);
    EXPECT_FALSE(policy.SquareOpen(counts, {0, 0}, true));
    EXPECT_TRUE(policy.SquareOpen(counts, {0, 0}, false));
    policy.Arrive(counts, {0, 0}, false);
    EXPECT_FALSE(policy.SquareOpen(counts, {0, 0}, false));
    EXPECT_TRUE(policy.SquareOpen(counts, {-1, 0}, true));
    policy.Leave(counts, {0, 0}, true);
    EXPECT_TRUE(policy.SquareOpen(counts, {0, 0}, true));
    EXPECT_EQ(DistantPolicy::SquareAt(-1, 63999), (luminumbra::ai::SquareKey{-1, 0}));
    EXPECT_EQ(DistantPolicy::SquareAt(-64000, 64000), (luminumbra::ai::SquareKey{-1, 1}));

    const auto refuse = [&](const char* key, const Json& value) {
        SCOPED_TRACE(key + value.dump());
        bounds = valid;
        bounds[key] = value;
        EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
        EXPECT_EQ(policy.Identity(), identity);
    };
    refuse("extra", 1);
    refuse("animals_per_square", 0);
    refuse("animals_per_square", 4); // more than the whole world may hold
    refuse("predators_per_square", 3);
    refuse("player_distance_m", -1);
    refuse("active_near_player", "2");
    refuse("generalists", Json::array({"missing"}));
    refuse("generalists", Json::array({"deer", "deer"}));
    bounds = valid;
    bounds.erase("generalists");
    EXPECT_FALSE(DistantPolicy::Parse(input.dump(), inventory, policy, error));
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

TEST(DistantPolicyTest, AnInvalidAttackRefusesTheSessionEvenWithoutAnAuthoredPolicy) {
    SpeciesIdentityFixture fixture;
    std::shared_ptr<const DistantPolicy> policy;
    const auto resolve = [&](const std::string& attack) {
        fixture.Write("wolf.json", R"({"id":"wolf","predator":true,"attack":)" + attack + "}");
        return DistantPolicy::LoadSessionPreset(
            fixture.Preset(), fixture.Root() / "data", true, policy);
    };
    ASSERT_TRUE(resolve(R"({"warn_ticks":60})").ok);
    const auto original = policy;
    for (const auto* invalid : {R"({"warn_tick":60})",
                                R"({"warn_ticks":"fast"})",
                                R"({"warn_ticks":60.5})",
                                R"({"warn_ticks":0})",
                                R"({"strike_region":"claw"})",
                                R"({"chase_mm":1000})",
                                R"({"chase_mm":13999})"}) {
        SCOPED_TRACE(invalid);
        const auto rejected = resolve(invalid);
        EXPECT_FALSE(rejected.ok);
        EXPECT_TRUE(rejected.preset_content_hash.empty());
        EXPECT_EQ(policy, original);
        std::shared_ptr<const DistantPolicy> legacy;
        EXPECT_FALSE(DistantPolicy::LoadSessionPreset(
                         fixture.Preset(), fixture.Root() / "data", false, legacy)
                         .ok);
    }
}

TEST(DistantPolicyTest, BothSessionModesRefuseInvalidHunterDefinitions) {
    SpeciesIdentityFixture fixture;
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        std::shared_ptr<const DistantPolicy> policy;
        const auto resolve = [&](const char* document) {
            fixture.Write("wolf.json", document);
            return DistantPolicy::LoadSessionPreset(
                fixture.Preset(), fixture.Root() / "data", regional, policy);
        };
        ASSERT_TRUE(resolve(R"({"id":"wolf","predator":true,"attack":{}})").ok);
        for (const auto* invalid : {R"({"id":"wolf","predator":false,"attack":{}})",
                                    R"({"id":"wolf","predator":true,"flight":{},"attack":{}})",
                                    R"({"id":"wolf","predator":true,"attack":{"warn_ticks":})",
                                    R"({"id":"wolf",,"predator":true,"attack":{}})"}) {
            SCOPED_TRACE(invalid);
            const auto refused = resolve(invalid);
            EXPECT_FALSE(refused.ok);
            EXPECT_TRUE(refused.preset_content_hash.empty());
            EXPECT_FALSE(refused.errors.empty());
        }
    }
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

// Plans the founders of real generated regions, so a species whose biomes a world never makes,
// or makes only under water, is caught here.
TEST(DistantPolicyTest, EverySpeciesReallyAppearsInEveryWorldPreset) {
    namespace fs = std::filesystem;
    namespace W = Luminumbra::world;
    constexpr int kReach = 12; // regions each way: about 6 km from the start
    constexpr std::uint64_t kSeed = 1337;
    const auto root = fs::path(LUMINUMBRA_SOURCE_ROOT);
    std::vector<fs::path> presets;
    for (const auto& entry : fs::directory_iterator(root / "worlds/atlas/presets"))
        presets.push_back(entry.path());
    std::ranges::sort(presets);
    ASSERT_FALSE(presets.empty());

    std::set<std::string> settled, known;
    for (const auto& path : presets) {
        SCOPED_TRACE(path.stem().string());
        std::ifstream file(path);
        std::shared_ptr<const DistantPolicy> policy;
        const auto preset =
            DistantPolicy::LoadSessionPreset(Json::parse(file), root / "data", true, policy);
        ASSERT_TRUE(preset.ok) << (preset.errors.empty() ? "" : preset.errors.front());
        const auto& bounds = policy->Bounds();
        ASSERT_TRUE(bounds);
        const auto& world = *preset.params.worldgen_dependencies;
        const Luminumbra::Systems::SHIELD_WorldSystem terrain(
            nullptr, nullptr, preset.params, static_cast<int>(kSeed));
        const W::WildlifeGround ground(terrain, *world.species_table, *policy);
        const W::RegionPopulator::Surroundings around{
            .players = {}, .hunts = [&](std::uint16_t id) {
                return world.species_table->Find(id)->predator;
            }};
        for (std::size_t i = 0; i < world.biome_table.size(); ++i)
            known.insert(world.biome_table.name_for(static_cast<std::uint8_t>(i)));

        const std::set<std::uint16_t> listed(policy->Founders()->begin(),
                                             policy->Founders()->end());
        std::set<std::uint16_t> seen;
        for (int x = -kReach; x < kReach && seen != listed; ++x)
            for (int z = -kReach; z < kReach; ++z) {
                DistantPopulation counts;
                const auto plan = W::RegionPopulator::Plan(
                    kSeed, {x, z}, *policy, ground, around, terrain, counts);
                for (const auto& founder : plan) {
                    const auto& at = founder.position;
                    const auto biome =
                        world.biome_table.name_for(terrain.SurfaceBiomeIdAt(at.x, at.z));
                    SCOPED_TRACE(biome);
                    EXPECT_TRUE(world.species_table->Find(founder.species)->lives_in(biome));
                    EXPECT_TRUE(ground.LivesAt(founder.species, at.x, at.z));
                    EXPECT_TRUE(ground.Dry(at.x, at.z));
                    EXPECT_TRUE(ground.HasPassingLane(at.x, at.z));
                    seen.insert(founder.species);
                    settled.insert(
                        world.biome_table.name_for(terrain.SurfaceBiomeIdAt(at.x, at.z)));
                }
                for (const auto& [square, load] : counts.squares) {
                    EXPECT_LE(load.animals, bounds->animals_per_square);
                    EXPECT_LE(load.predators, bounds->predators_per_square);
                }
            }
        // Along one long line there are borders of every range. An animal does not wander out,
        // and one that is outside may always come back.
        unsigned borders = 0;
        for (const auto id : listed)
            for (float at = -4096; at < 4096; at += 8) {
                if (!ground.LivesAt(id, at, 100) || ground.LivesAt(id, at + 8, 100))
                    continue;
                ++borders;
                EXPECT_FALSE(ground.MayWander(id, at, 100, at + 8, 100));
                EXPECT_TRUE(ground.MayWander(id, at + 8, 100, at, 100));
            }
        EXPECT_GT(borders, 0u);
        for (const auto id : listed)
            EXPECT_TRUE(seen.contains(id)) << world.species_table->Find(id)->id;
    }
    for (const auto& biome : known) {
        SCOPED_TRACE(biome);
        EXPECT_TRUE(settled.contains(biome));
    }
    EXPECT_EQ(settled, known) << "a biome without any animals";
}

TEST(DistantPolicyTest, ReversingAdjacentActivationsPreservesFoundersAndDryPassingLanes) {
    namespace W = Luminumbra::world;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream file(root / "worlds/atlas/presets/default.json");
    std::shared_ptr<const DistantPolicy> policy;
    const auto preset =
        DistantPolicy::LoadSessionPreset(Json::parse(file), root / "data", true, policy);
    ASSERT_TRUE(preset.ok && policy);
    const auto& bounds = policy->Bounds();
    if (!bounds)
        FAIL() << "Expected the session preset to define bounds";
    const auto& table = *preset.params.worldgen_dependencies->species_table;
    const Luminumbra::Systems::SHIELD_WorldSystem terrain(nullptr, nullptr, preset.params, 1337);
    const W::WildlifeGround ground(terrain, table, *policy);
    const std::array players{Luminumbra::Vec3(0, 0, 256)};
    const W::RegionPopulator::Surroundings around{players, [&](std::uint16_t id) {
                                                      return table.Find(id)->predator;
                                                  }};
    for (const bool hunts : {false, true}) {
        const float limit = hunts ? 64.f : 12.f;
        EXPECT_FALSE(
            W::WildlifeGround::ClearOfPlayers(*bounds, players, limit - 0.01f, 256.f, hunts));
        EXPECT_TRUE(W::WildlifeGround::ClearOfPlayers(*bounds, players, limit, 256.f, hunts));
    }
    std::array<W::RegionKey, 4> order{{{-1, 0}, {0, 0}, {-1, -1}, {0, -1}}};
    const auto settle = [&] {
        DistantPopulation counts;
        std::map<W::RegionKey, std::vector<std::tuple<float, float, std::uint16_t, bool>>> places;
        for (const auto key : order) {
            for (const auto& animal :
                 W::RegionPopulator::Plan(1337, key, *policy, ground, around, terrain, counts)) {
                const auto at = animal.position;
                float y = 0;
                EXPECT_TRUE(ground.SettleBirth(animal.species, at.x, at.z, y, players, true));
                EXPECT_FLOAT_EQ(y, at.y);
                const std::array blocked{at};
                EXPECT_FALSE(ground.SettleBirth(animal.species, at.x, at.z, y, blocked, true));
                const auto arm = [&](float x, float z) {
                    const float h = terrain.GetTerrainHeightAt(x, z);
                    return h > terrain.WaterLevelAt(x, z) &&
                           std::abs(h - terrain.GetTerrainHeightAt(at.x, at.z)) <= 4;
                };
                EXPECT_TRUE((arm(at.x - 4, at.z) && arm(at.x + 4, at.z)) ||
                            (arm(at.x, at.z - 4) && arm(at.x, at.z + 4)));
                EXPECT_GE(std::hypot(at.x, at.z - 256), animal.predator ? 64 : 12);
                EXPECT_LE(std::abs(at.x - (key.x * 512 + 256)), 223);
                EXPECT_LE(std::abs(at.z - (key.z * 512 + 256)), 223);
                places[key].emplace_back(at.x, at.z, animal.species, animal.female);
            }
        }
        return places;
    };
    const auto first = settle();
    ASSERT_GE(first.size(), 2u);
    std::ranges::reverse(order);
    EXPECT_EQ(first, settle());
}
} // namespace
