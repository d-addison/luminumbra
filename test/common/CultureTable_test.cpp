#include "world/Ecotope.h"
#include "world/TerrainPresetLoader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World;
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr int seed = 4242;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;
const auto fixtures = root / "test/fixtures/world_content";

class CultureTableTest : public ::testing::Test {
protected:
    Json preset = Json::parse(R"({
      "generation_params": {
        "terrain": {"base_frequency":0.01, "base_amplitude":0, "octaves":4,
                    "persistence":0.5, "lacunarity":2, "height_offset":40},
        "features": {"caves_enabled":false, "cave_frequency":0.02, "structures_enabled":true},
        "biomes": {"table":"common/biomes.json", "temperature_frequency":0.02,
                   "culture_table":"common/cultures.json"}
      }
    })");
    Json biomes = Json::parse(R"({"biomes":[
      {"id":93,"name":"highland","climate":{"temperature":[-1,0]},"surface":{}},
      {"id":12,"name":"lowland","climate":{"temperature":[0,1]},"surface":{}}
    ]})");
    Json cultures = Json::parse(std::ifstream(fixtures / "cultures.json"));
    int cultureReads = 0;

    world::TerrainPresetLoadResult load() {
        const auto data = root / "data";
        const auto read = [&](const fs::path& path, std::string& bytes) {
            const auto relative = path.lexically_relative(data);
            if (relative == "common/biomes.json") {
                bytes = biomes.dump();
                return true;
            }
            if (relative == "common/cultures.json") {
                ++cultureReads;
                bytes = cultures.dump();
                return true;
            }
            if (relative == "common/atlas_kit.json") {
                return ReadWorldgenFile(fixtures / "atlas_kit.json", bytes);
            }
            if (relative == "common/prop_kit.json") {
                return ReadWorldgenFile(fixtures / "prop_kit.json", bytes);
            }
            return ReadWorldgenFile(path, bytes);
        };
        return world::LoadTerrainPresetFromJson(
            preset, data, "cultures", ReadWorldgenSymlinkStatus, read);
    }
};

TEST_F(CultureTableTest, OnlyLocalPiecesStampIncludingSocketAttachments) {
    const auto loaded = load();
    ASSERT_TRUE(loaded.ok) << (loaded.errors.empty() ? "" : loaded.errors.front());
    Systems::SHIELD_WorldSystem terrain(nullptr, nullptr, loaded.params, seed);
    ASSERT_TRUE(terrain.biomes_enabled());
    ASSERT_TRUE(terrain.structures_enabled());
    const auto& pools = terrain.structure_pools();
    const auto ruin = std::find_if(
        pools.begin(), pools.end(), [](const auto& pool) { return pool.type == "ruin"; });
    ASSERT_NE(ruin, pools.end());
    EXPECT_FALSE(terrain.LocateStructure("cairn", 0, 0, 8).has_value());

    constexpr int width = CHUNK_SIZE_X + 1;
    constexpr int plane = width * (CHUNK_SIZE_Y + 1);
    std::set<std::string> seen;
    int crossings = 0;
    int foreign = 0;
    for (const auto& site : SitesInArea(*ruin, seed, -2048, -2048, 2048, 2048)) {
        const int x = site.origin.x;
        const int z = site.origin.z;
        const auto biome = [&](int wx, int wz) {
            return terrain.BiomeIdAt(static_cast<float>(wx), static_cast<float>(wz));
        };
        const auto id = biome(x, z);
        ASSERT_TRUE(id == 93 || id == 12);
        const bool quarry = id == 93;
        const u8 material = quarry ? 5 : 1;
        const auto allows =
            terrain.AllowsItemAt(static_cast<float>(x), static_cast<float>(z), "farming-seed");
        EXPECT_EQ(allows, quarry);
        // Negative control: the original seed-only assembly leaks foreign material.
        for (const auto& voxel : AssembleStructure(*ruin, site)) {
            if (voxel.material != material) {
                ++foreign;
            }
        }
        const std::set<std::string> allowed{quarry ? "ruin_base" : "ruin_pillar"};
        const auto expected = AssembleStructure(*ruin, site, &allowed);
        ASSERT_FALSE(expected.empty());
        const bool crosses = std::any_of(expected.begin(), expected.end(), [&](const auto& v) {
            return biome(v.position.x, v.position.z) != id;
        });
        const auto assembled = terrain.AssembleSite(*ruin, site);
        if (crosses) {
            EXPECT_TRUE(assembled.empty());
        } else {
            EXPECT_EQ(ComputeAssembledVoxelHash(assembled), ComputeAssembledVoxelHash(expected));
        }
        EXPECT_EQ(terrain.LocateStructure("ruin", x, z, 0).has_value(), !crosses);
        EXPECT_EQ(terrain.StructureOccupiesSurfaceCell(x, z), !crosses);
        const auto coords = Systems::SHIELD_WorldSystem::world_to_chunk_coords(
            Vec3(static_cast<float>(x), 40.0f, static_cast<float>(z)));
        const IVec3 base = coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        Chunk chunk(coords);
        chunk.sdf_data.assign(plane * (CHUNK_SIZE_Z + 1), 1.0f);
        terrain.StampStructuresIntoChunk(chunk, base);
        if (crosses) {
            ++crossings;
            EXPECT_TRUE(chunk.material_data.empty());
            continue;
        }
        ASSERT_FALSE(chunk.material_data.empty());
        seen.insert(terrain.biome_table().name_for(id));
        for (std::size_t i = 0; i < chunk.material_data.size(); ++i) {
            const auto value = chunk.material_data.at(i);
            if (value != 0) {
                EXPECT_EQ(value, material);
                EXPECT_EQ(biome(base.x + static_cast<int>(i % width),
                                base.z + static_cast<int>(i / plane)),
                          id);
            }
        }
    }
    EXPECT_EQ(seen, (std::set<std::string>{"highland", "lowland"}));
    EXPECT_GT(crossings, 0);
    EXPECT_GT(foreign, 0);
}

EcotopeResult Finish(EcotopePlacement placement) {
    while (!placement.done()) {
        placement.step();
    }
    return placement.result();
}

TEST_F(CultureTableTest, SeededScatterUsesNamedBindingsAndReweightsMixedPools) {
    const auto loaded = load();
    ASSERT_TRUE(loaded.ok);
    Systems::SHIELD_WorldSystem terrain(nullptr, nullptr, loaded.params, seed);
    std::string bytes;
    ASSERT_TRUE(ReadWorldgenFile(fixtures / "ecotope_pools.json", bytes));
    const auto pools =
        Authoring::LoadVariationSets(bytes, "atlas", [](const auto&) { return true; });
    Json cover = Json::parse(std::ifstream(fixtures / "ecotope_cover.json"));
    auto& rows = cover.at("ecotopes");
    rows.front()["biome"] = "highland";
    rows.front()["cultures"] = {"quarry"};
    auto second = rows.front();
    second["id"] = "valley";
    second["biome"] = "lowland";
    second["cultures"] = Json::array();
    rows.push_back(second);
    const auto compile = [&] {
        const std::array files{cover.dump()};
        return EcotopeRules::Compile(files, terrain.biome_table(), pools, [](const auto&) {
            return luminumbra::mods::ModTier::ClientCosmetic;
        });
    };
    const auto rules = compile();
    const auto sample = [&](int x, int z) {
        EcotopeSample local;
        local.biome = terrain.BiomeIdAt(static_cast<float>(x), static_cast<float>(z));
        local.weights.at(3) = 255;
        return local;
    };
    constexpr EcotopeWindow window{-4, -4, 8, 8};
    const auto result = Finish(rules.client(seed, window, sample));
    EXPECT_EQ(result, Finish(rules.client(seed, window, sample)));
    EXPECT_NE(result, Finish(rules.client(seed + 1, window, sample)));
    std::set<std::string> seen;
    for (const auto& site : result.cosmetic) {
        const auto id = sample(site.x, site.z).biome;
        EXPECT_EQ(site.part, id == 93 ? "fern" : "moss");
        seen.insert(site.part);
    }
    EXPECT_EQ(seen, (std::set<std::string>{"fern", "moss"}));
    rows.front()["cultures"] = {"unknown"};
    EXPECT_THROW(compile(), std::invalid_argument);
}

TEST_F(CultureTableTest, AuthorityScattersOnlyTheBoundPropKit) {
    auto& quarry = cultures.at("cultures").front();
    quarry["kit"] = "common/prop_kit.json";
    quarry["props"] = {"tin_cup"};
    const auto loaded = load();
    ASSERT_TRUE(loaded.ok);
    const auto& table = loaded.params.worldgen_dependencies->biome_table;
    auto sets = Json::parse(std::ifstream(fixtures / "ecotope_pools.json"));
    sets["kit_id"] = "salvage_props";
    auto cups = sets["sets"].front();
    cups["pool"].front()["part"] = "tin_cup";
    sets["sets"] = Json::array({cups});
    const auto pools = Authoring::LoadVariationSets(
        sets.dump(), "salvage_props", [](const auto& id) { return id == "tin_cup"; });
    auto sim = Json::parse(std::ifstream(fixtures / "ecotope.json"));
    sim["kit_id"] = "salvage_props";
    auto& row = sim["ecotopes"].front();
    row["cultures"] = Json::array();
    auto rule = row["rules"].back();
    rule["density"] = 1;
    row["rules"] = Json::array({rule});
    const auto scatter = [&](const std::string& name, u8 id) {
        row["biome"] = name;
        const std::array files{sim.dump()};
        const auto rules = EcotopeRules::Compile(
            files, table, pools, [](const auto&) { return luminumbra::mods::ModTier::SimData; });
        return Finish(rules.server(seed, {0, 0, 1, 1}, [id](int, int) {
            EcotopeSample sample;
            sample.biome = id;
            sample.weights.at(3) = 255;
            return sample;
        }));
    };
    const auto local = scatter("highland", 93);
    ASSERT_EQ(local.authority.size(), 8u);
    for (const auto& site : local.authority) {
        EXPECT_EQ(site.creation.kit, "salvage_props");
        EXPECT_EQ(site.creation.part, "tin_cup");
    }
    EXPECT_TRUE(scatter("lowland", 12).authority.empty());
}

TEST_F(CultureTableTest, InvalidReferencesAndDuplicateBindingsRefuseTheWholePreset) {
    const auto valid = cultures;
    ASSERT_TRUE(load().ok);
    for (const auto* path : {"/schema",
                             "/cultures/0/props/0",
                             "/cultures/0/items/0",
                             "/cultures/0/structures/ruin/0",
                             "/bindings/0/culture",
                             "/bindings/0/biome",
                             "/cultures/0/kit"}) {
        SCOPED_TRACE(path);
        cultures = valid;
        cultures.at(Json::json_pointer(path)) = "missing";
        const auto refused = load();
        EXPECT_FALSE(refused.ok);
        EXPECT_FALSE(refused.errors.empty());
        EXPECT_FALSE(refused.params.worldgen_dependencies);
        EXPECT_TRUE(refused.preset_content_hash.empty());
    }
    cultures = valid;
    cultures["bindings"].back()["biome"] = "lowland";
    EXPECT_FALSE(load().ok);
    cultures = valid;
    cultures["bindings"].front()["biome"] = 12;
    EXPECT_FALSE(load().ok);
    cultures = valid;
    cultures["cultures"].back()["key"] = "quarry";
    EXPECT_FALSE(load().ok);
}

TEST_F(CultureTableTest, RenumberingAndSnapshotIdentity) {
    const auto first = load();
    ASSERT_TRUE(first.ok);
    const auto& original = first.params.worldgen_dependencies->biome_table;
    EXPECT_TRUE(original.allows_item(93, "farming-seed"));
    EXPECT_FALSE(original.allows_item(12, "farming-seed"));
    biomes["biomes"].front()["id"] = 12;
    biomes["biomes"].back()["id"] = 93;
    const auto swapped = load();
    ASSERT_TRUE(swapped.ok);
    const auto& current = swapped.params.worldgen_dependencies->biome_table;
    EXPECT_FALSE(current.allows_item(93, "farming-seed"));
    EXPECT_TRUE(current.allows_item(12, "farming-seed"));
    cultures["bindings"].front()["culture"] = "quarry";
    const auto edited = load();
    ASSERT_TRUE(edited.ok);
    EXPECT_NE(edited.preset_content_hash, swapped.preset_content_hash);
    EXPECT_NE(edited.params.worldgen_dependencies->biome_table.content_hash(),
              current.content_hash());
    EXPECT_FALSE(current.allows_item(93, "farming-seed"));
}

TEST_F(CultureTableTest, OmissionKeepsLegacyDependenciesAndUnrestrictedChoices) {
    preset["generation_params"]["biomes"].erase("culture_table");
    const auto legacy = load();
    ASSERT_TRUE(legacy.ok);
    const auto& table = legacy.params.worldgen_dependencies->biome_table;
    EXPECT_FALSE(table.has_cultures());
    EXPECT_TRUE(table.allows_item(12, "farming-seed"));
    cultures = Json::object();
    const auto again = load();
    ASSERT_TRUE(again.ok);
    EXPECT_EQ(legacy.preset_content_hash, again.preset_content_hash);
    EXPECT_EQ(cultureReads, 0);
}
} // namespace
