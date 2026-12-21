#include "props/PropCodec.h"
#include "world/Ecotope.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using namespace Luminumbra::World;
using luminumbra::mods::ModTier;
using Json = nlohmann::json;
const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
const auto fixtures = root / "test/fixtures/world_content";

ModTier Classify(const std::string& part) {
    return part == "fern" || part == "moss" ? ModTier::ClientCosmetic : ModTier::SimData;
}

EcotopeSample Forest(int, int) {
    EcotopeSample sample;
    sample.biome = 7;
    sample.culture = "forest";
    sample.weights[3] = 255;
    return sample;
}

EcotopeResult Finish(EcotopePlacement placement) {
    while (!placement.done()) {
        const auto attempted = placement.step();
        EXPECT_GT(attempted, 0);
        EXPECT_LE(attempted, 512);
    }
    EXPECT_EQ(placement.step(), 0);
    return placement.result();
}

Json& Rules(Json& file) {
    return file.at("ecotopes").front().at("rules");
}

class EcotopeTest : public ::testing::Test {
protected:
    BiomeTable biomes = BiomeTable::Load(root / "data/common/atlas_biomes.json");
    Luminumbra::Authoring::VariationSets pools;
    Json sim = Json::parse(std::ifstream(fixtures / "ecotope.json"));
    Json cover = Json::parse(std::ifstream(fixtures / "ecotope_cover.json"));

    void SetUp() override {
        ASSERT_TRUE(biomes.ok());
        std::string sets;
        ASSERT_TRUE(ReadWorldgenFile(fixtures / "ecotope_pools.json", sets));
        pools = Luminumbra::Authoring::LoadVariationSets(sets, "atlas", [](const std::string& id) {
            return id == "logs" || id == "mushrooms" || id == "fern" || id == "moss";
        });
    }

    EcotopeRules Compile(const std::vector<std::string>& files) const {
        return EcotopeRules::Compile(files, biomes, pools, Classify);
    }

    EcotopeRules Script(const std::string& source) const {
        const std::array paths{std::filesystem::path("rules.luau")};
        const auto read = [&](const std::filesystem::path&, std::string& bytes) {
            bytes = source;
            return true;
        };
        return EcotopeRules::Load(paths, biomes, pools, Classify, read);
    }

    void Refuses(const std::string& source, const std::string& diagnostic) const {
        SCOPED_TRACE(source.substr(0, 100));
        try {
            Script(source);
            FAIL() << "admitted invalid Luau rules";
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find(diagnostic), std::string::npos)
                << error.what();
        }
    }
};

TEST_F(EcotopeTest, LuauAndJsonShipIdenticalFilesAndAuthorityRevisions) {
    const std::array mixed{fixtures / "ecotope_cover.json", fixtures / "ecotope.luau"};
    const auto built = EcotopeRules::Load(mixed, biomes, pools, Classify);
    const std::array paths{fixtures / "ecotope.json", fixtures / "ecotope_cover.json"};
    const auto json = EcotopeRules::Load(paths, biomes, pools, Classify);
    const auto files = built.canonicalFiles();
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files.front(), sim.dump());
    EXPECT_EQ(files.back(), cover.dump());
    EXPECT_TRUE(std::ranges::equal(files, json.canonicalFiles()));
    const auto shipped = EcotopeRules::Compile(files, biomes, pools, Classify);
    EXPECT_TRUE(std::ranges::equal(files, shipped.canonicalFiles()));
    EXPECT_EQ(built.authorityIdentity(), json.authorityIdentity());
    EXPECT_EQ(built.authorityIdentity(), shipped.authorityIdentity());
    Rules(sim).front()["density"] = 1.0;
    const auto reformatted = Compile({sim.dump(4)});
    ASSERT_EQ(reformatted.canonicalFiles().size(), 1u);
    EXPECT_EQ(reformatted.canonicalFiles().front(), files.front());
    EXPECT_EQ(built.authorityIdentity(), reformatted.authorityIdentity());
    constexpr EcotopeWindow window{-1, 0, 2, 1};
    const auto sites = Finish(built.server(17, window, Forest));
    ASSERT_FALSE(sites.authority.empty());
    EXPECT_EQ(sites, Finish(json.server(17, window, Forest)));
    EXPECT_EQ(sites, Finish(shipped.server(17, window, Forest)));
}

TEST_F(EcotopeTest, LuauSeededRulesAreRepeatableAndPreservePredicates) {
    const std::string source = R"(
        local rules = {
            ecotope.rule { pass = 0, pool = "logs", at = {-1, 1}, attempts = 1,
                           density = 1, writes = {"near:log"} },
        }
        for i = 2, 3 do
            rules[i] = ecotope.rule {
                pass = 4, pool = "mushrooms", attempts = i,
                density = ecotope.random(seed, i),
                excludes = {{pool = "logs", radius_m = 2}},
                falloff = {{field = "near:log", radius_m = 80}},
            }
        end
        return ecotope.file {
            id = "deadwood", kit_id = "atlas", tier = "sim_data",
            ecotopes = {{id = "floor", biome = "woodland", channel = 3,
                         cultures = {}, rules = rules}},
        }
    )";
    const auto first = Script("local seed = 41\n" + source);
    const auto second = Script("local seed = 41\n" + source);
    const auto changed = Script("local seed = 42\n" + source);
    ASSERT_EQ(first.canonicalFiles().size(), 1u);
    EXPECT_TRUE(std::ranges::equal(first.canonicalFiles(), second.canonicalFiles()));
    EXPECT_EQ(first.authorityIdentity(), second.authorityIdentity());
    EXPECT_NE(first.authorityIdentity(), changed.authorityIdentity());
    auto document = Json::parse(first.canonicalFiles().front());
    const auto& rules = Rules(document);
    ASSERT_EQ(rules.size(), 3u);
    EXPECT_EQ(rules.front().at("at"), Json::array({-1, 1}));
    EXPECT_NE(rules.at(1).at("density"), rules.at(2).at("density"));
    EXPECT_EQ(rules.at(1).at("excludes").at(0).at("pool"), "logs");
    EXPECT_EQ(rules.at(1).at("falloff").at(0).at("radius_m"), 80);
}

TEST_F(EcotopeTest, LuauRejectsAmbientAccessEvenWhenUnused) {
    std::string valid;
    ASSERT_TRUE(ReadWorldgenFile(fixtures / "ecotope.luau", valid));
    for (const auto* expression : {"os.time()",
                                   "os.clock()",
                                   "time",
                                   "io.open",
                                   "math.random",
                                   "_G",
                                   "getfenv",
                                   "setfenv",
                                   "require",
                                   "loadstring",
                                   "debug",
                                   "world",
                                   "sample_energy_field"}) {
        Refuses(std::string("local unused = ") + expression + "\n" + valid,
                "forbidden Luau global");
    }
    Refuses("escaped = 1\n" + valid, "forbidden Luau global");
    Refuses("ecotope.rule = nil\n" + valid, "readonly");
    Refuses("for k in {} do end\n" + valid, "numeric for");
    Refuses("ecotope.random()\n" + valid, "explicit seed");
    Refuses("ecotope.random(0.5, 1)\n" + valid, "unsigned 32-bit");
}

TEST_F(EcotopeTest, LuauRejectsRunawayScriptsAndMalformedResults) {
    Refuses("local n = 0 while n < 300000 do n += 1 end return n", "instruction budget");
    Refuses("local s = 'abcd' for i = 1, 21 do s = s .. s end return s", "memory budget");
    Refuses(std::string(65537, ' '), "64 KiB");
    Refuses("return {", "syntax error");
    Refuses("return {}, {}", "exactly one");
    Refuses("local t = {} t[1] = t return t", "cyclic");
    Refuses("return { [2] = 10 }", "sparse");
    Refuses("return { density = 0/0 }", "non-finite");
    Refuses("return { f = ecotope.rule }", "unsupported");
    Refuses("return { [1.5] = 10 }", "list index");
    Refuses(R"(
        local list = {}
        local text = 'abcdefghijklmnop'
        for i = 1, 64 do list[i] = text end
        local rows = {}
        for i = 1, 64 do rows[i] = list end
        return rows
    )",
            "64 KiB");
}

TEST_F(EcotopeTest, LuauUsesSharedKitTierAndScheduleAdmission) {
    std::string valid;
    ASSERT_TRUE(ReadWorldgenFile(fixtures / "ecotope.luau", valid));
    const auto edited = [&](const std::string& before, const std::string& after) {
        auto source = valid;
        source.replace(source.find(before), before.size(), after);
        return source;
    };
    Refuses(edited("logs", "unknown"), "unknown variation_set pool");
    Refuses(edited("sim_data", "client_cosmetic"), "tier mismatch");
    Refuses(edited("pass = 2", "pass = 4"), "earlier pass");
    Refuses(edited("density = 1", "density = 2"), "density out of range");
    Refuses(edited("attempts = 40", "attempts = 64"), "64 candidates");
    Refuses(edited("channel = 3", "channel = 3.5"), "invalid ecotope channel");
    const std::array duplicate{fixtures / "ecotope.luau", fixtures / "ecotope.json"};
    EXPECT_THROW(EcotopeRules::Load(duplicate, biomes, pools, Classify), std::invalid_argument);
}

TEST_F(EcotopeTest, MushroomsRequireLogsAcrossOneSquareKilometre) {
    const std::array paths{fixtures / "ecotope.json"};
    const auto rules = EcotopeRules::Load(paths, biomes, pools, Classify);
    constexpr EcotopeWindow window{0, 0, 32, 32};
    const auto square = [](int x, int z) {
        return x >= 0 && z >= 0 && x < 1000 && z < 1000 ? Forest(x, z) : EcotopeSample{};
    };
    const auto first = Finish(rules.server(17, window, square));
    EXPECT_EQ(first, Finish(rules.server(17, window, square)));
    EXPECT_TRUE(first.cosmetic.empty());
    std::set<std::pair<int, int>> logs;
    std::size_t mushrooms = 0;
    std::size_t distinct = 0;
    for (const auto& entry : first.authority) {
        const auto& site = entry.placement;
        ASSERT_EQ(entry.creation.part, site.part);
        ASSERT_EQ(entry.creation.source, Luminumbra::Props::Source::Generated);
        ASSERT_NE(entry.creation.site, 0u);
        ASSERT_EQ(entry.creation.origin_cell.front(), site.x / 32);
        ASSERT_EQ(entry.creation.origin_cell.back(), site.z / 32);
        if (site.part == "logs") {
            ASSERT_EQ(mushrooms, 0u);
            logs.emplace(site.x, site.z);
            continue;
        }
        ASSERT_EQ(site.part, "mushrooms");
        ++mushrooms;
        bool nearby = false;
        for (int dx = -3; dx <= 3; ++dx) {
            for (int dz = -3; dz <= 3; ++dz) {
                if (dx * dx + dz * dz <= 9 && logs.contains({site.x + dx, site.z + dz})) {
                    nearby = true;
                }
            }
        }
        ASSERT_TRUE(nearby) << site.x << ", " << site.z;
        if (!logs.contains({site.x, site.z})) {
            ++distinct;
        }
    }
    EXPECT_GT(logs.size(), 1000u);
    EXPECT_GT(distinct, 1000u);
    EXPECT_LT(mushrooms, 10000u);
    Rules(sim).erase(1);
    const auto bare = Compile({sim.dump()});
    EXPECT_TRUE(Finish(bare.server(17, window, square)).authority.empty());
}

TEST_F(EcotopeTest, AdmissionChecksRangePassTierPoolAndTotalWork) {
    auto invalid = sim;
    Rules(invalid).front()["excludes"] = Json::array({{{"pool", "logs"}, {"radius_m", 33}}});
    try {
        Compile({invalid.dump()});
        FAIL() << "accepted unbounded neighbour lookup";
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find("32 m"), std::string::npos);
        EXPECT_NE(message.find("influence field"), std::string::npos);
    }
    Rules(invalid).front()["excludes"][0]["radius_m"] = 32;
    EXPECT_NO_THROW(Compile({invalid.dump()}));
    invalid = sim;
    Rules(invalid).back()["pass"] = 4;
    EXPECT_THROW(Compile({invalid.dump()}), std::invalid_argument);
    invalid = sim;
    invalid["tier"] = "client_cosmetic";
    EXPECT_THROW(Compile({invalid.dump()}), std::invalid_argument);
    invalid = sim;
    Rules(invalid).back()["pool"] = "missing";
    EXPECT_THROW(Compile({invalid.dump()}), std::invalid_argument);
    invalid = sim;
    Rules(invalid).back()["writes"] = {"unknown"};
    EXPECT_THROW(Compile({invalid.dump()}), std::invalid_argument);
    Rules(cover).front()["attempts"] = 17;
    EXPECT_THROW(Compile({sim.dump(), cover.dump()}), std::invalid_argument);
    EXPECT_THROW(Compile({sim.dump(), sim.dump()}), std::invalid_argument);
    EXPECT_THROW(Compile({R"({"id":"first","id":"second"})"}), std::invalid_argument);
}

TEST_F(EcotopeTest, IdentityAndSiteOrdinalsIsolateClientFiles) {
    const auto authority = Compile({sim.dump()});
    const auto both = Compile({sim.dump(), cover.dump()});
    EXPECT_EQ(authority.authorityIdentity(), both.authorityIdentity());
    const auto clientOnly = Compile({cover.dump()});
    const auto empty = Compile({});
    EXPECT_EQ(clientOnly.authorityIdentity(), empty.authorityIdentity());
    std::array<luminumbra::mods::ModPackage, 1> base{};
    base.front().manifest.id = "test.base";
    base.front().manifest.version = "1.0.0";
    luminumbra::mods::ModSolution legacy;
    std::string error;
    ASSERT_TRUE(luminumbra::mods::ModDependencySolver::Solve(base, legacy, error)) << error;
    EXPECT_EQ(empty.authorityIdentity(base), legacy.identity);
    EXPECT_EQ(clientOnly.authorityIdentity(base), legacy.identity);
    EXPECT_NE(both.authorityIdentity(base), legacy.identity);
    constexpr EcotopeWindow window{-2, -1, 3, 2};
    const auto sites = Finish(authority.server(41, window, Forest));
    ASSERT_FALSE(sites.authority.empty());
    const auto visuals = Finish(both.client(41, window, Forest));
    EXPECT_EQ(visuals, Finish(clientOnly.client(41, window, Forest)));
    EXPECT_TRUE(visuals.authority.empty());
    EXPECT_EQ(visuals.cosmetic.size(), 96u);
    Rules(cover).front()["density"] = 0.25;
    const auto changed = Compile({cover.dump(), sim.dump()});
    EXPECT_EQ(sites, Finish(changed.server(41, window, Forest)));
    EXPECT_NE(visuals, Finish(changed.client(41, window, Forest)));
    EXPECT_EQ(both.authorityIdentity(), changed.authorityIdentity());
    EXPECT_EQ(empty.authorityIdentity(), Compile({cover.dump()}).authorityIdentity());
    Rules(sim).back()["density"] = 0.25;
    EXPECT_NE(changed.authorityIdentity(), Compile({sim.dump(), cover.dump()}).authorityIdentity());
}

TEST_F(EcotopeTest, ServerStagesPersistentRootsWithThePropAllocator) {
    namespace Props = Luminumbra::Props;
    Rules(sim).erase(Rules(sim).begin());
    auto& log = Rules(sim).front();
    log["attempts"] = 1;
    log["density"] = 1;
    const auto rules = Compile({sim.dump()});
    const auto sites = Finish(rules.server(11, {-1, 0, 1, 1}, Forest));
    ASSERT_EQ(sites.authority.size(), 1u);
    const auto& site = sites.authority.front();
    Props::State state;
    state.allocator = 42;
    state.identity.authority = Props::Digest(std::to_string(rules.authorityIdentity()));
    state.identity.baseline = Props::Digest("baseline");
    state.identity.simulation = Props::Digest("simulation");
    state.identity.scripts = Props::Digest("");
    Props::Defaults defaults;
    defaults.baseline = state.identity.baseline;
    defaults.parts[{"atlas", "logs"}][Props::Tag::Body][0] = {1000, 0, 0, 0, 0};
    const auto place = [&] {
        Props::Delta delta;
        delta.identity = state.identity;
        delta.base = state.sequence;
        delta.sequence = state.sequence + 1;
        delta.tick = state.tick + 1;
        delta.allocator = state.allocator;
        return site.stage(delta, defaults, 1250, 1) &&
               Props::Apply(state, Props::EncodeDelta(delta), defaults);
    };
    ASSERT_TRUE(place());
    EXPECT_FALSE(place());
    ASSERT_EQ(state.roots.size(), 1u);
    const auto& record = state.roots.front();
    EXPECT_EQ(record.id, 42u);
    EXPECT_EQ(record.owner, (Props::Region{-1, 0}));
    EXPECT_EQ(record.creation.site, site.creation.site);
    const auto& motion = record.components.at(Props::Tag::Motion).at(0);
    EXPECT_EQ(motion.at(0), static_cast<Props::Id>(site.placement.x * 1000));
    EXPECT_EQ(motion.at(1), 1250u);
    EXPECT_EQ(motion.at(2), static_cast<Props::Id>(site.placement.z * 1000));
}

TEST_F(EcotopeTest, WeightsBiomeCultureAndSchedulingLimits) {
    Rules(sim).erase(Rules(sim).begin());
    auto& logs = Rules(sim).front();
    logs["attempts"] = 64;
    logs["density"] = 1;
    const auto rules = Compile({sim.dump()});
    constexpr EcotopeWindow window{-1, -1, 9, 1};
    auto run = rules.server(5, window, Forest);
    EXPECT_EQ(run.step(), 512);
    EXPECT_FALSE(run.done());
    EXPECT_EQ(run.step(), 64);
    EXPECT_TRUE(run.done());
    EXPECT_EQ(run.result().authority.size(), 576u);
    std::set<std::pair<int, int>> anchors;
    for (const auto& site : run.result().authority) {
        EXPECT_TRUE(anchors.emplace(site.placement.x, site.placement.z).second);
    }
    auto local = Forest(1, 1);
    const auto sample = [&](int x, int z) {
        EXPECT_NE(x % 2, 0);
        EXPECT_NE(z % 2, 0);
        return local;
    };
    local.culture.clear();
    EXPECT_TRUE(Finish(rules.server(5, window, sample)).authority.empty());
    local.culture = "forest";
    local.biome = 2;
    EXPECT_TRUE(Finish(rules.server(5, window, sample)).authority.empty());
    local.biome = 7;
    local.weights[3] = 0;
    EXPECT_TRUE(Finish(rules.server(5, window, sample)).authority.empty());
    local.weights[3] = 128;
    const auto half = Finish(rules.server(5, window, sample));
    EXPECT_GT(half.authority.size(), 150u);
    EXPECT_LT(half.authority.size(), 420u);
}

TEST_F(EcotopeTest, AuthoredHaloAndLongRangeFieldsCrossNegativeCellEdges) {
    auto& list = Rules(sim);
    auto& source = list.back();
    source["pass"] = 0;
    source["at"] = {-1, 1};
    source["attempts"] = 1;
    source["density"] = 1;
    source["writes"] = {"near:road", "near:structure", "trodden", "near:water"};
    auto& dependent = list.front();
    dependent["requires"] = Json::array({{{"field", "near:road"}, {"radius_m", 96}}});
    dependent["excludes"] = Json::array({{{"pool", "logs"}, {"radius_m", 20}}});
    const auto rules = Compile({sim.dump()});
    const auto small = Finish(rules.server(8, {0, 0, 2, 1}, Forest));
    auto wide = Finish(rules.server(8, {-1, 0, 3, 1}, Forest));
    ASSERT_FALSE(wide.authority.empty());
    EXPECT_EQ(wide.authority.front().creation.source, Luminumbra::Props::Source::Authored);
    std::erase_if(wide.authority, [](const auto& entry) { return entry.placement.x < 0; });
    EXPECT_EQ(small, wide);
    EXPECT_GT(small.authority.size(), 40u);
    EXPECT_LT(small.authority.size(), 80u);
    for (const auto& entry : small.authority) {
        const int x = entry.placement.x + 1;
        const int z = entry.placement.z - 1;
        EXPECT_GT(x * x + z * z, 400);
    }
    dependent["falloff"] = Json::array({{{"field", "trodden"}, {"radius_m", 80}}});
    const auto faded = Finish(Compile({sim.dump()}).server(8, {0, 0, 2, 1}, Forest));
    EXPECT_GT(faded.authority.size(), 0u);
    EXPECT_LT(faded.authority.size(), small.authority.size());
}

TEST_F(EcotopeTest, EveryPassReadsOnlyCompletedFields) {
    auto& list = Rules(sim);
    const auto prototype = list.back();
    list.clear();
    const std::array names{"near:structure", "near:road", "near:log", "near:water", "trodden"};
    const auto requirement = [](const char* name) {
        return Json::array({{{"field", name}, {"radius_m", 48}}});
    };
    for (std::size_t i = 0; i < names.size(); ++i) {
        auto rule = prototype;
        rule["pass"] = i;
        rule["attempts"] = 1;
        rule["density"] = 1;
        rule["writes"] = Json::array({names[i]});
        if (i == 0) {
            rule["at"] = {1, 1};
        } else {
            rule["requires"] = requirement(names[i - 1]);
        }
        list.insert(list.begin(), rule);
    }
    Rules(cover).front()["requires"] = requirement(names.back());
    const auto rules = Compile({sim.dump(), cover.dump()});
    constexpr EcotopeWindow window{0, 0, 1, 1};
    const auto sites = Finish(rules.server(11, window, Forest));
    ASSERT_EQ(sites.authority.size(), names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        EXPECT_EQ(sites.authority[i].placement.pass, static_cast<EcotopePass>(i));
    }
    const auto result = Finish(rules.client(11, window, Forest, sites.authority));
    EXPECT_EQ(result.cosmetic.size(), 16u);
    Rules(cover).front()["excludes"] = requirement(names.front());
    const auto blocked = Compile({cover.dump(), sim.dump()});
    EXPECT_TRUE(Finish(blocked.client(11, window, Forest, sites.authority)).cosmetic.empty());
}

TEST_F(EcotopeTest, ClientReadsFrozenAuthorityFieldsWithoutPlacingServerProps) {
    Rules(cover).front()["requires"] = Json::array({{{"field", "near:log"}, {"radius_m", 12}}});
    const auto rules = Compile({cover.dump(), sim.dump()});
    constexpr EcotopeWindow window{-1, -1, 2, 2};
    const auto sources = Finish(rules.server(10, rules.clientSourceWindow(window), Forest));
    EXPECT_TRUE(Finish(rules.client(10, window, Forest)).cosmetic.empty());
    const auto result = Finish(rules.client(10, window, Forest, sources.authority));
    EXPECT_TRUE(result.authority.empty());
    EXPECT_FALSE(result.cosmetic.empty());
    EXPECT_LT(result.cosmetic.size(), 64u);
}
} // namespace
