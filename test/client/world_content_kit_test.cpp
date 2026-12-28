#include "luminumbra_client/app/WorldContentKit.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "rendering/Canopy.h"
#include "rendering/GroundCover.h"
#include "rendering/static_scene/MaterialLibrary.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <iterator>
#include <memory>
#include <meshoptimizer.h>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <utility>

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

namespace Luminumbra::TestSupport {
Client::App::PartSounds& AudioBindings() {
    static Client::App::PartSounds bindings;
    return bindings;
}
} // namespace Luminumbra::TestSupport

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra::Client::App;
using Json = nlohmann::json;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;
constexpr std::string_view pin = "c7f79e0a84ea88d24f9db2980492fa20715744bec93fcfda2514d55e2be03b34";

std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::span<const std::uint8_t> Bytes(const std::string& data) {
    return {reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
}

std::set<std::string> ShippedMaterialIds();

// Enumerate the verified tree independently of the manifest. Keep the backing
// strings alive until admission has checked every span, including shared LODs.
WorldContentKit AdmitSnapshot(const fs::path& directory,
                              std::string_view expected,
                              const KitLoadOptions* variety = nullptr) {
    std::deque<std::string> payloads;
    KitGlbs glbs;
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
        const auto name = entry.path().lexically_relative(directory).generic_string();
        if (entry.is_symlink())
            throw std::invalid_argument("unexpected link " + name);
        if (entry.is_directory() || name == "manifest.json" ||
            (variety && name == "variation_sets.json"))
            continue;
        if (!entry.is_regular_file() ||
            (!name.ends_with(".glb") && !name.ends_with(".fracture.json")))
            throw std::invalid_argument("unexpected kit file " + name);
        glbs.emplace(name, Bytes(payloads.emplace_back(Read(entry.path()))));
    }
    const auto manifest = Read(directory / "manifest.json");
    if (variety) {
        auto kit = LoadAssetKit(manifest, glbs, expected, *variety);
        if (fs::exists(directory / "variation_sets.json"))
            kit.loadVariationSets(Read(directory / "variation_sets.json"));
        return kit;
    }
    const auto materials = ShippedMaterialIds();
    KitLoadOptions options{[&](std::string_view id) {
        return materials.contains(std::string(id));
    }};
    const auto doc = Json::parse(manifest);
    const auto& parts = doc.at("parts");
    if (doc.at("schema") == "luminumbra.asset_kit.v2" &&
        std::all_of(parts.begin(), parts.end(), [](const Json& part) {
            return part.at("kind") == "prop" || part.contains("plant_growth");
        })) {
        return LoadAssetKit(manifest, glbs, expected, options);
    }
    return LoadWorldContentKit(Read(root / "data/common/atlas_biomes.json"),
                               Read(root / "data/common/atlas_content.json"),
                               manifest,
                               glbs,
                               expected,
                               options);
}

class WorldContentKitTest : public testing::Test {
protected:
    std::string atlas = Read(root / "data/common/atlas_biomes.json");
    std::string bindings = Read(root / "data/common/atlas_content.json");
    std::string manifest = Read(root / "test/fixtures/world_content/atlas_kit.json");
    std::string nearMesh = Read(fs::path(KIT_FIXTURE_DIR) / "near.glb");
    std::string farMesh = Read(fs::path(KIT_FIXTURE_DIR) / "far.glb");
    KitGlbs glbs{{"near.glb", Bytes(nearMesh)}, {"far.glb", Bytes(farMesh)}};

    WorldContentKit Load() const {
        return LoadWorldContentKit(atlas, bindings, manifest, glbs, pin);
    }

    void Refuses(std::string_view reason, std::string_view expected = pin) const {
        try {
            (void)LoadWorldContentKit(atlas, bindings, manifest, glbs, expected);
            FAIL() << "accepted broken snapshot, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
                << error.what() << " expected " << reason;
        }
    }

    void
    Change(std::string& document, const char* path, const Json& value, std::string_view reason) {
        SCOPED_TRACE(path);
        const auto original = document;
        auto broken = Json::parse(document);
        broken.at(Json::json_pointer(path)) = value;
        document = broken.dump();
        Refuses(reason);
        document = original;
    }
};

class PartSoundTest : public WorldContentKitTest {
protected:
    Json sounds = Json::parse(Read(root / "parts-library/manifests/atlas-fixture-v1.sound.json"));
    std::string bank = Read(root / "data/audio/sfx_main.bank.json");

    void Reject(std::string_view reason) const {
        const auto kit = Load();
        try {
            (void)LoadPartSounds(kit, sounds.dump(), bank);
            FAIL() << "accepted broken sidecar, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
                << error.what() << " expected " << reason;
        }
    }
};

class VariationSetTest : public PartSoundTest {
protected:
    std::string document = Read(root / "test/fixtures/world_content/variation_sets.json");
    Json cases = Json::parse(Read(root / "test/fixtures/world_content/variation_cases.json"));
};

TEST_F(VariationSetTest, SharesOneOrderedPoolAcrossConsumers) {
    auto kit = Load();
    EXPECT_TRUE(kit.variations.sets.empty());
    kit.loadVariationSets(document);
    const auto& pools = kit.variations;
    const auto& pool = pools.vignetteSlots.at("bank_edge");
    ASSERT_EQ(pool, pools.loot.at("forage"));
    ASSERT_EQ(pool, pools.soundscape.at("forest"));
    ASSERT_EQ(pool->pool.size(), 2u);
    EXPECT_EQ(pool->pool.front().part, "fern");
    EXPECT_EQ(pool->pool.front().weight, 0.5);
    EXPECT_EQ(pool->pool.back().part, "moss");
    EXPECT_EQ(pool->pool.back().weight, 1.5);
    EXPECT_EQ(pool->tintRamp.back().front(), 0.75);
    EXPECT_EQ(pool->wearRange.back(), 1);
    EXPECT_EQ(pool->scaleRange.front(), 0.8);
    EXPECT_EQ(pool->seasonRamp.back(), 0);

    const auto table = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(table.ok());
    const auto scatter = Json::parse(Read(root / "data/common/foliage/scatter_set.json"));
    const auto cover =
        Luminumbra::Rendering::GroundCover::Compile(scatter, &table, 42, std::nullopt, &kit);
    const auto byPart = LoadPartSounds(kit, sounds.dump(), bank);
    const auto tree = Luminumbra::Rendering::Canopy::Compile(
        Read(root / "test/fixtures/world_content/canopy.json"),
        "a448afd8f6b196eb9d0c8b3ff7977bd23d60682258774188aab662d791e7e01d",
        kit,
        byPart,
        fs::path(KIT_FIXTURE_DIR) / "canopy");
    ASSERT_EQ(tree.variation, pool);
    std::size_t bound = 0;
    for (const auto& biome : table.biomes()) {
        for (const auto& key : cover.row(biome.id).keys) {
            if (cover.cards.at(key.first).part != "fern")
                continue;
            ++bound;
            ASSERT_EQ(key.variation, pool);
            for (const auto& pick : cases.at("picks")) {
                const auto seed = pick.at(0).get<std::uint64_t>();
                const auto part = pick.at(1).get<std::string>();
                EXPECT_EQ(pool->select(seed).part, part);
                EXPECT_EQ(pools.loot.at("special")->select(seed).part, "fern");
                EXPECT_EQ(cover.cards.at(key.variants(seed).first).part, part);
                const auto nearSource = tree.source(seed, {}, 0, true);
                EXPECT_EQ(nearSource.sound->soundId, byPart.at(part).soundId);
                EXPECT_EQ(nearSource.sound, tree.source(seed, {}, 100, true).sound);
            }
        }
    }
    EXPECT_EQ(bound, 2u);
}

TEST_F(VariationSetTest, RefusesWrongBiomeWithoutFilteringThePool) {
    auto kit = Load();
    auto data = Json::parse(document);
    data["sets"][0]["pool"][1]["part"] = "cactus";
    kit.loadVariationSets(data.dump());
    const auto table = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    const auto scatter = Json::parse(Read(root / "data/common/foliage/scatter_set.json"));
    EXPECT_THROW(
        (void)Luminumbra::Rendering::GroundCover::Compile(scatter, &table, 42, std::nullopt, &kit),
        std::invalid_argument);
}

TEST_F(VariationSetTest, MatchesOfflineRefusalsAndPreservesPriorBindings) {
    auto kit = Load();
    kit.loadVariationSets(document);
    const auto previous = kit.variations.loot.at("forage");
    const auto refuse = [&](const std::string& text, const std::string& reason) {
        try {
            kit.loadVariationSets(text);
            FAIL() << "accepted invalid variation set, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_EQ(reason, error.what());
        }
        EXPECT_EQ(kit.variations.loot.at("forage"), previous);
    };
    for (const auto& row : cases.at("refusals")) {
        const auto path = row.at(0).get<std::string>();
        SCOPED_TRACE(path);
        auto data = Json::parse(document);
        data[Json::json_pointer(path)] = row.at(1);
        refuse(data.dump(), row.at(2).get<std::string>());
    }
    for (const auto& raw : cases.at("raw_weights")) {
        auto text = document;
        text.replace(text.find("0.5"), 3, raw.get<std::string>());
        refuse(text, "invalid variation JSON");
    }
    refuse(R"({"sets":[],"sets":[]})", "duplicate JSON key sets");
}

TEST_F(PartSoundTest, RejectsUnsupportedAcousticVersion) {
    sounds["acoustic_version"] = 2;
    Reject("unsupported acoustic version");
    sounds["acoustic_version"] = 1.0;
    Reject("unsupported acoustic version");
}

TEST_F(PartSoundTest, RejectsOrphanEvent) {
    sounds["bindings"][0]["event"] = "sound_stone";
    Reject("orphan event sound_stone");
}

TEST_F(PartSoundTest, RefusesMismatchedOrAmbiguousBindings) {
    const auto original = sounds;
    sounds["schema"] = "luminumbra.part_sound.v2";
    Reject("unsupported part sound schema");
    sounds = original;
    sounds["material_version"] = 2;
    Reject("unsupported material version");
    sounds = original;
    sounds["kit_id"] = "another";
    Reject("sound kit_id mismatch");
    sounds = original;
    sounds["bindings"][0]["sound_id"] = "other";
    Reject("orphan sound_id other");
    sounds = original;
    sounds["bindings"].push_back(original.at("bindings").at(0));
    Reject("duplicate sound binding sound_stone");
    sounds = original;
    sounds["bindings"].erase(0);
    Reject("missing sound binding sound_stone");
    sounds = original;
    sounds["bindings"][0]["acoustic_class"] = "rustle";
    Reject("invalid acoustic class stone");
    sounds = original;
    sounds["bindings"][0]["event"] = "camera_shutter";
    Reject("non-spatial event camera_shutter");
    sounds = original;
    auto damaged = Json::parse(bank);
    damaged["events"]["footstep_stone"]["files"] = Json::array();
    bank = damaged.dump();
    Reject("invalid recording metadata footstep_stone");
}

TEST_F(PartSoundTest, ResolvesEveryPartAndAllowsSharedEvents) {
    const auto kit = Load();
    const auto bindingsByPart = LoadPartSounds(kit, sounds.dump(), bank);
    ASSERT_EQ(bindingsByPart.size(), kit.parts.size());
    for (const auto& [id, part] : kit.parts) {
        const auto& sound = bindingsByPart.at(id);
        EXPECT_EQ(sound.lodCount, part.lodGlbs.size());
        EXPECT_EQ(sound.soundId, part.soundId);
        EXPECT_EQ(sound.acousticClass,
                  part.kind == "surface" ? AcousticClass::Contact : AcousticClass::Rustle);
    }
    EXPECT_EQ(bindingsByPart.at("stone").event, "footstep_stone");
    EXPECT_EQ(bindingsByPart.at("stone").event, bindingsByPart.at("deepslate").event);
}

Json VariantAtlas(std::size_t count) {
    auto doc = Json::parse(Read(root / "test/fixtures/world_content/atlas_kit.json"));
    doc["schema"] = "luminumbra.asset_kit.v2";
    const auto originals = doc.at("parts");
    for (const auto& part : originals) {
        if (part.at("kind") != "scatter")
            continue;
        const auto anchor = part.at("id").get<std::string>();
        auto& variants = doc["species_variants"][anchor];
        variants.push_back(anchor);
        for (std::size_t i = 1; i < count; ++i) {
            auto copy = part;
            const auto id = anchor + "_" + std::to_string(i);
            copy["id"] = id;
            copy["sound_id"] = "sound_" + id;
            variants.push_back(id);
            doc["parts"].push_back(copy);
        }
    }
    return doc;
}

std::string PlantTriangle(bool emptyStart) {
    const auto doc = Json::parse(R"({
      "asset":{"version":"2.0"}, "buffers":[{"byteLength":128}],
      "nodes":[{"mesh":0}], "scenes":[{"nodes":[0]}], "scene":0,
      "bufferViews":[
        {"buffer":0,"byteLength":36},
        {"buffer":0,"byteOffset":36,"byteLength":36},
        {"buffer":0,"byteOffset":72,"byteLength":24},
        {"buffer":0,"byteOffset":96,"byteLength":12},
        {"buffer":0,"byteOffset":108,"byteLength":6},
        {"buffer":0,"byteOffset":116,"byteLength":12}
      ],
      "accessors":[
        {"bufferView":0,"type":"VEC3","componentType":5126,"count":3,
         "min":[0,0,0],"max":[1,1,0]},
        {"bufferView":1,"type":"VEC3","componentType":5126,"count":3},
        {"bufferView":2,"type":"VEC2","componentType":5126,"count":3},
        {"bufferView":3,"type":"VEC4","componentType":5121,"count":3,
         "normalized":true},
        {"bufferView":4,"type":"SCALAR","componentType":5123,"count":3},
        {"bufferView":5,"type":"SCALAR","componentType":5126,"count":3}
      ],
      "meshes":[{"primitives":[{"indices":4,"attributes":{
        "POSITION":0,"NORMAL":1,"TEXCOORD_0":2,"_WIND":3,"_GROWTH_ORDER":5
      }}]}]
    })");
    auto text = doc.dump();
    while (text.size() % 4 != 0) {
        text += ' ';
    }
    std::string bytes = "glTF";
    const auto word = [&](std::uint32_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes += static_cast<char>((value >> shift) & 255U);
        }
    };
    word(2);
    word(static_cast<std::uint32_t>(28 + text.size() + 128));
    word(static_cast<std::uint32_t>(text.size()));
    bytes += "JSON" + text;
    word(128);
    bytes.append("BIN\0", 4);
    for (const float value : std::to_array<float>({
             0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1,
         })) {
        word(std::bit_cast<std::uint32_t>(value));
    }
    bytes.append(12, '\0');
    bytes.append("\0\0\1\0\2\0\0\0", 8);
    for (int i = 0; i < 3; ++i) {
        word(std::bit_cast<std::uint32_t>(emptyStart ? 1.0F : 0.0F));
    }
    return bytes;
}

TEST_F(WorldContentKitTest, PlantGrowthPreservesAdultAndAdvisesAfterMerge) {
    auto doc = VariantAtlas(3);
    doc["tree_species"] = Json::array({"fern"});
    Json growth = {{"schema", "luminumbra.plant_growth.v1"},
                   {"root", Json::array({0, 0, 0})},
                   {"up", "+Y"},
                   {"texture_page", "leaf"},
                   {"grows", true},
                   {"stages", Json::array()}};
    const auto complete = PlantTriangle(false);
    const auto emptyStart = PlantTriangle(true);
    const auto stages = std::to_array<std::string>({"sprout", "young", "adult", "old", "dead"});
    for (const auto& label : stages) {
        const auto file = label + ".glb";
        const auto bytes = Bytes(label == "old" ? emptyStart : complete);
        glbs.emplace(file, bytes);
        doc["glbs"][file] = Luminumbra::Authoring::Detail::Sha256(bytes);
        Json lod = {{"level", 0}, {"glb", file}, {"max_deviation_m", 0.125}};
        Json stage = {{"stage", label}, {"lods", Json::array({lod})}};
        if (label == "adult") {
            stage["closeup_triangles"] = 16000;
            stage["closeup_reason"] = "Visible forks";
        }
        growth.at("stages").push_back(stage);
    }
    for (auto& row : doc.at("parts")) {
        if (row.at("id") == "fern") {
            row["plant_growth"] = growth;
            row["lods"] = growth.at("stages").at(2).at("lods");
        }
    }
    const auto text = doc.dump();
    EXPECT_NO_THROW(ValidateAssetKitManifest(text));
    KitLoadOptions options;
    options.admission = KitAdmission::FirstParty;
    options.strictVariants = true;
    const auto kit = LoadAssetKit(text, glbs, AssetKitDigest(text), options);
    const auto& part = kit.parts.at("fern");
    if (!part.plantGrowth)
        FAIL() << "Expected plant growth data";
    const auto& plant = *part.plantGrowth;
    EXPECT_TRUE(plant.grows);
    EXPECT_EQ(plant.texturePage, "leaf");
    ASSERT_EQ(plant.stages.size(), 5U);
    EXPECT_EQ(plant.stages.front().lodGlbs.at(0), "sprout.glb");
    EXPECT_EQ(plant.stages.back().lodGlbs.at(0), "dead.glb");
    const auto& adult = plant.stages.at(2);
    EXPECT_EQ(adult.closeupTriangles, 16000U);
    EXPECT_EQ(part.TriangleLimit(0), 16000U);
    EXPECT_EQ(part.TriangleLimit(1), 7200U);
    EXPECT_TRUE(ValidatePlantMember(text, "old.glb", glbs.at("old.glb")));
    EXPECT_EQ(adult.closeupReason, "Visible forks");
    EXPECT_EQ(part.lodGlbs, adult.lodGlbs);
    EXPECT_EQ(part.maxDeviationM, adult.maxDeviationM);
    EXPECT_EQ(part.lodGlbs.at(0), "adult.glb");
    EXPECT_FALSE(kit.parts.at("fern_1").plantGrowth);
    const std::span<const WorldContentKit> bundles(&kit, 1);
    EXPECT_NO_THROW(ValidateOfficialModSet(bundles));
    const auto merged = MergeKitBundles(bundles);
    ASSERT_EQ(merged.warnings.size(), 1U);
    EXPECT_EQ(merged.warnings.front(), "plant initial bounds differ by over 25% fern old LOD0");
    EXPECT_TRUE(merged.parts.at("fern").plantGrowth);
}

TEST_F(WorldContentKitTest, SpeciesVariantsValidateBeforePinAndResolveAllLods) {
    manifest = VariantAtlas(6).dump();
    Refuses("1 to 5");
    auto doc = VariantAtlas(4);
    doc["parts"].back()["lods"] = Json::array({Json{{"level", 0}, {"glb", "far.glb"}}});
    const auto text = doc.dump();
    const auto kit = LoadAssetKit(text, glbs, AssetKitDigest(text));
    std::set<std::string> used;
    for (std::uint64_t seed = 0; seed < 1024; ++seed) {
        const auto& id = kit.scatterPart("tuft", seed);
        used.insert(id);
        EXPECT_EQ(kit.parts.at(id).lodGlbs.front(), id == "tuft_3" ? "far.glb" : "near.glb");
    }
    EXPECT_EQ(used, (std::set<std::string>{"tuft", "tuft_1", "tuft_2", "tuft_3"}));
    for (const auto* invalid : {"fern", "tuft", "stone", "missing"}) {
        doc["species_variants"]["fern"][1] = invalid;
        manifest = doc.dump();
        Refuses("variant");
    }
    const auto legacy = LoadWorldContentKit(
        atlas, bindings, Read(root / "test/fixtures/world_content/atlas_kit.json"), glbs, pin);
    EXPECT_EQ(legacy.scatterPart("fern", 7), "fern");
    EXPECT_FALSE(legacy.warnings.empty());
    KitLoadOptions strict;
    strict.strictVariants = true;
    EXPECT_THROW(
        (void)LoadWorldContentKit(atlas,
                                  bindings,
                                  Read(root / "test/fixtures/world_content/atlas_kit.json"),
                                  glbs,
                                  pin,
                                  strict),
        std::invalid_argument);
}

TEST_F(WorldContentKitTest, UndersizedSpeciesWarnForModsAndBlockPublication) {
    for (const auto count : {1u, 2u}) {
        const auto text = VariantAtlas(count).dump();
        const auto digest = AssetKitDigest(text);
        const auto kit = LoadAssetKit(text, glbs, digest);
        ASSERT_EQ(kit.warnings.size(), kit.speciesVariants.size());
        EXPECT_FALSE(kit.warnings.empty());
        EXPECT_TRUE(kit.parts.contains(kit.scatterPart("fern", 42)));
        for (const auto admission : {KitAdmission::FirstParty, KitAdmission::OfficialServerList}) {
            KitLoadOptions options;
            options.admission = admission;
            EXPECT_THROW((void)LoadAssetKit(text, glbs, digest, options), std::invalid_argument);
        }
    }
}

TEST_F(VariationSetTest, PublicationChecksCurrentSidecarAndFailedReloadIsAtomic) {
    const auto text = VariantAtlas(3).dump();
    const auto digest = AssetKitDigest(text);
    KitLoadOptions options;
    options.admission = KitAdmission::FirstParty;
    auto firstParty = LoadAssetKit(text, glbs, digest, options);
    auto mod = LoadAssetKit(text, glbs, digest);
    auto data = Json::parse(document);
    data.at("sets").erase(1);
    auto& pool = data.at("sets").front().at("pool");
    pool.front().at("weight") = 3;
    pool.back().at("weight") = 2;
    data.at("bindings") = {{"cover", {{"fern", "understory"}}}};
    const auto balanced = data.dump();
    firstParty.loadVariationSets(balanced);
    const auto previous = firstParty.variations.cover.at("fern");
    pool.front().at("weight") = 8;
    EXPECT_THROW(firstParty.loadVariationSets(data.dump()), std::invalid_argument);
    EXPECT_EQ(firstParty.variations.cover.at("fern"), previous);
    EXPECT_TRUE(firstParty.warnings.empty());

    mod.loadVariationSets(data.dump());
    ASSERT_EQ(mod.warnings.size(), 1u);
    EXPECT_EQ(mod.warnings.front(),
              "pool understory part fern exceeds 60% of total weight (about 80%)");
    std::vector<WorldContentKit> mods{firstParty, mod};
    mods.back().warnings.clear();
    EXPECT_THROW(ValidateOfficialModSet(mods), std::invalid_argument);
    mods.back().loadVariationSets(balanced);
    EXPECT_TRUE(mods.back().warnings.empty());
    EXPECT_NO_THROW(ValidateOfficialModSet(mods));
}

TEST_F(WorldContentKitTest, ResolvesShippingAtlas) {
    const auto kit = Load();
    const auto rows = Json::parse(atlas).at("biomes");
    const auto mapping = Json::parse(bindings);
    ASSERT_EQ(kit.biomes.size(), 9u);
    ASSERT_EQ(kit.biomes.size(), rows.size());
    EXPECT_EQ(kit.parts.size(), 14u);
    EXPECT_EQ(kit.kitId, "atlas");
    std::size_t scatterCount = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& biome = kit.biomes[i];
        const auto& row = rows.at(i);
        SCOPED_TRACE(biome.name);
        EXPECT_EQ(row.at("id"), biome.id);
        EXPECT_EQ(row.at("name"), biome.name);
        ASSERT_EQ(biome.surfaceParts.size(), 4u);
        for (const auto& [slot, key] : row.at("surface").items()) {
            const auto& id = biome.surfaceParts.at(slot);
            EXPECT_EQ(mapping.at("surface").at(key.get<std::string>()), id);
            EXPECT_EQ(kit.parts.at(id).kind, "surface");
        }
        const auto& scatter = row.at("vegetation").at("scatter");
        ASSERT_EQ(biome.scatterParts.size(), scatter.size());
        for (std::size_t j = 0; j < scatter.size(); ++j) {
            const auto& id = biome.scatterParts[j];
            EXPECT_EQ(mapping.at("scatter").at(scatter.at(j).get<std::string>()), id);
            const auto& part = kit.parts.at(id);
            EXPECT_EQ(part.kind, "scatter");
            EXPECT_EQ(part.soundId, "sound_" + id);
            EXPECT_EQ(part.lodGlbs, (std::vector<std::string>{"near.glb", "far.glb"}));
            ++scatterCount;
        }
    }
    EXPECT_EQ(scatterCount, 18u);
}

TEST_F(WorldContentKitTest, ReadsSocketAndBoundMaterialFromAdmittedBytes) {
    // Use the asset processor's parser only after admission of this second snapshot.
    constexpr std::string_view readbackPin =
        "4d5dbd63f2f6bfd61459536dc21d9da0e37c5c088af37736d0b91faafb7adc42";
    const auto fixture = Read(fs::path(KIT_FIXTURE_DIR) / "readback.glb");
    glbs.at("near.glb") = Bytes(fixture);
    auto snapshot = Json::parse(manifest);
    snapshot.at("glbs").at("near.glb") =
        "ba3506fc2d1efc44259f706bb06dc7c850e2e03192a6b4fd9119bb35616d29bb";
    const auto kit = LoadWorldContentKit(atlas, bindings, snapshot.dump(), glbs, readbackPin);
    const auto bytes = glbs.at(kit.parts.at("fern").lodGlbs.at(0));
    const cgltf_options options{};
    cgltf_data* parsed = nullptr;
    ASSERT_EQ(cgltf_parse(&options, bytes.data(), bytes.size(), &parsed), cgltf_result_success);
    const std::unique_ptr<cgltf_data, decltype(&cgltf_free)> scene(parsed, cgltf_free);
    ASSERT_EQ(cgltf_load_buffers(&options, scene.get(), nullptr), cgltf_result_success);
    ASSERT_EQ(cgltf_validate(scene.get()), cgltf_result_success);
    ASSERT_EQ(scene->nodes_count, 2u);
    const auto& mesh = scene->nodes[0];
    const auto& socket = scene->nodes[1];
    EXPECT_STREQ(socket.name, "socket_tip");
    EXPECT_EQ(socket.parent, &mesh);
    EXPECT_FLOAT_EQ(socket.translation[1], 0.75f);
    ASSERT_NE(mesh.mesh, nullptr);
    ASSERT_EQ(mesh.mesh->primitives_count, 1u);
    const auto* material = mesh.mesh->primitives[0].material;
    ASSERT_NE(material, nullptr);
    EXPECT_STREQ(material->name, "leaf");
}

TEST_F(WorldContentKitTest, RejectsBrokenJoinsBeforeCheckingPin) {
    Change(bindings, "/kit_id", "foreign", "kit_id mismatch");
    Change(bindings, "/surface/Stone", "fern", "unresolved Stone");
    Change(bindings, "/scatter/grass_tuft", "lost", "unresolved grass_tuft");
    Change(atlas, "/biomes/0/surface/depth", "Unknown", "unmapped biome key Unknown");
    Change(atlas, "/biomes/0/vegetation/scatter/0", "unknown", "unmapped biome key unknown");
    Change(atlas, "/biomes/0/vegetation/scatter", {"lichen", "lichen"}, "duplicate scatter");
    Change(atlas, "/biomes/0/id", 255, "invalid biome id");
    Change(atlas, "/biomes/1/id", 0, "duplicate biome");
    Change(atlas, "/biomes/1/name", "alpine", "duplicate biome");
    auto mapping = Json::parse(bindings);
    mapping["scatter"]["typo"] = "fern";
    bindings = mapping.dump();
    Refuses("unused biome binding");
}

TEST_F(WorldContentKitTest, RejectsUnsupportedOrAmbiguousData) {
    Change(atlas, "/schema", "future", "unsupported biome schema");
    Change(bindings, "/schema", "future", "unsupported bindings schema");
    Change(manifest, "/schema", "future", "unsupported kit schema");
    Change(manifest, "/material_version", 2, "unsupported material version");
    Change(manifest, "/acoustic_version", 1.0, "unsupported acoustic version");
    Change(manifest, "/parts/0/id", "soil", "duplicate part");
    Change(manifest, "/parts/0/sound_id", "", "invalid sound_id");
    Change(manifest, "/parts/0/sound_id", "sound_soil", "duplicate sound_id");
    Change(manifest, "/parts/0/lods", Json::array(), "invalid LOD count");
    Change(manifest, "/parts/5/lods/1/level", 2, "non-contiguous LOD");
    Change(manifest, "/parts/5/lods/1/glb", "near.glb", "repeated LOD");
    Change(manifest, "/parts/5/lods/1/glb", "../far.glb", "unresolved GLB");
}

TEST_F(WorldContentKitTest, RejectsPerLodSoundChange) {
    auto bad = Json::parse(manifest);
    bad["parts"][5]["lods"][1]["sound_id"] = "different";
    Change(manifest, "/parts/5", bad.at("parts").at(5), "per-LOD sound change lichen");
}

TEST_F(WorldContentKitTest, RejectsAmbiguousJson) {
    manifest.insert(manifest.find("\"parts\""), "\"kit_id\":\"other\",");
    Refuses("duplicate JSON key");
    manifest = "{";
    EXPECT_THROW((void)Load(), std::invalid_argument);
}

TEST_F(WorldContentKitTest, AcceptsProducerRelativeGlbPathsOnly) {
    const auto original = manifest;
    const auto files = glbs;
    const auto keyFarMeshAs = [&](const std::string& path) {
        auto doc = Json::parse(original);
        const auto digest = doc.at("glbs").at("far.glb");
        doc.at("glbs").erase("far.glb");
        doc.at("glbs")[path] = digest;
        for (auto& part : doc.at("parts"))
            for (auto& lod : part.at("lods"))
                if (lod.at("glb") == "far.glb")
                    lod.at("glb") = path;
        manifest = doc.dump();
        glbs = files;
        glbs.erase("far.glb");
        glbs.emplace(path, Bytes(farMesh));
    };
    // A valid path passes every structural check; only the content pin, which covers
    // file names, differs from the shipped snapshot.
    for (const auto* path :
         {"parts/tuft/1/default/lod1.glb", "parts/wheel/1.2.0/large-brushed/lod1.glb"}) {
        SCOPED_TRACE(path);
        keyFarMeshAs(path);
        Refuses("digest mismatch");
    }
    for (const auto* path : {"../far.glb",
                             "/far.glb",
                             "parts//far.glb",
                             "parts/../far.glb",
                             "parts/./far.glb",
                             "Parts/far.glb",
                             "parts/far.GLB",
                             "parts/1far.glb",
                             "a/b/c/d/e/f/g/h/far.glb",
                             "parts\\far.glb"}) {
        SCOPED_TRACE(path);
        keyFarMeshAs(path);
        Refuses("invalid GLB name");
    }
}

TEST_F(WorldContentKitTest, RejectsHiddenTrailingInput) {
    manifest.push_back('\0');
    manifest += "{}";
    Refuses("embedded zero byte");
}

TEST_F(WorldContentKitTest, ChecksTheActualSnapshotBytes) {
    farMesh.back() ^= 1;
    Refuses("GLB digest mismatch far.glb");
    glbs.erase("far.glb");
    Refuses("GLB inventory mismatch");
}

TEST_F(WorldContentKitTest, RejectsWrongPinAndOrphanPart) {
    Refuses("world content digest mismatch", std::string(64, '0'));
    auto document = Json::parse(manifest);
    auto orphan = document.at("parts").at(0);
    orphan["id"] = "orphan";
    orphan["sound_id"] = "sound_orphan";
    document.at("parts").push_back(orphan);
    manifest = document.dump();
    Refuses("unused kit part");
}

TEST_F(WorldContentKitTest, PinsContentAndOrderedJoinsButIgnoresFormatting) {
    bindings = Json::parse(bindings).dump();
    manifest = Json::parse(manifest).dump();
    EXPECT_NO_THROW((void)Load());
    Change(manifest, "/parts/0/sound_id", "new_sound", "digest mismatch");
    Change(atlas, "/biomes/0/surface/top", "Grass", "digest mismatch");
    Change(atlas, "/biomes/1/vegetation/scatter", {"dry_shrub", "cactus"}, "digest mismatch");
    auto reordered = Json::parse(atlas);
    std::swap(reordered.at("biomes").at(0), reordered.at("biomes").at(1));
    atlas = reordered.dump();
    Refuses("digest mismatch");
}

// --- asset_kit.v2 prop parts ---------------------------------------------------------------

std::set<std::string> ShippedMaterialIds() {
    std::set<std::string> ids;
    const Json registry = Json::parse(Read(root / "data/common/physical_materials.json"));
    for (const auto& material : registry.at("materials"))
        ids.insert(material.at("id").get<std::string>());
    return ids;
}

class PropKitTest : public testing::Test {
protected:
    std::string manifest = Read(root / "test/fixtures/world_content/prop_kit.json");
    std::string nearMesh = Read(fs::path(KIT_FIXTURE_DIR) / "near.glb");
    std::string farMesh = Read(fs::path(KIT_FIXTURE_DIR) / "far.glb");
    std::string wall = Read(fs::path(FRACTURE_FIXTURE_DIR) / "synthetic_wall.glb");
    std::string sidecar = Read(fs::path(FRACTURE_FIXTURE_DIR) / "synthetic_wall.fracture.json");
    KitGlbs glbs{{"near.glb", Bytes(nearMesh)},
                 {"far.glb", Bytes(farMesh)},
                 {"synthetic_wall.glb", Bytes(wall)},
                 {"synthetic_wall.fracture.json", Bytes(sidecar)}};
    std::set<std::string> materials = ShippedMaterialIds();
    KitLoadOptions options{[this](std::string_view id) {
        return materials.contains(std::string(id));
    }};

    WorldContentKit Load() const {
        return LoadAssetKit(manifest, glbs, AssetKitDigest(manifest), options);
    }

    void Refuses(std::string_view reason) const {
        try {
            (void)Load();
            FAIL() << "accepted broken prop kit, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
                << error.what() << " expected " << reason;
        }
    }

    // Replaces one value, expects the refusal, then restores the document.
    void Change(const char* path, const Json& value, std::string_view reason) {
        SCOPED_TRACE(path);
        const auto original = manifest;
        auto broken = Json::parse(manifest);
        broken[Json::json_pointer(path)] = value;
        manifest = broken.dump();
        Refuses(reason);
        manifest = original;
    }

    void Remove(const char* path, std::string_view reason) {
        SCOPED_TRACE(path);
        const auto original = manifest;
        auto broken = Json::parse(manifest);
        const Json::json_pointer pointer(path);
        broken.at(pointer.parent_pointer()).erase(pointer.back());
        manifest = broken.dump();
        Refuses(reason);
        manifest = original;
    }
};

constexpr const char* kProp = "/parts/0/prop";

TEST_F(PropKitTest, LoadsThePropFixtureEndToEnd) {
    const auto kit = Load();
    EXPECT_EQ(kit.schemaVersion, 2);
    EXPECT_EQ(kit.kitId, "salvage_props");
    EXPECT_EQ(kit.bundle.count, 1u);
    ASSERT_EQ(kit.parts.size(), 1u);
    const auto& part = kit.parts.at("tin_cup");
    EXPECT_EQ(part.kind, "prop");
    EXPECT_TRUE(part.soundId.empty());
    EXPECT_EQ(part.lodGlbs, (std::vector<std::string>{"near.glb", "far.glb"}));
    if (!part.prop.has_value()) {
        FAIL() << "prop part lost its prop block";
    }
    const auto& prop = *part.prop;
    EXPECT_EQ(prop.massGrams, 90u);
    EXPECT_EQ(prop.materialId, "steel");
    EXPECT_EQ(prop.materialSlots.at("handle"), "wood_dry");
    EXPECT_EQ(prop.footprint.size(), 4u);
    EXPECT_DOUBLE_EQ(prop.supportNormal[1], 1.0);
    ASSERT_EQ(prop.proxies.size(), 3u);
    EXPECT_EQ(prop.proxies[0].shape, KitProxy::Shape::Box);
    EXPECT_EQ(prop.proxies[1].shape, KitProxy::Shape::Capsule);
    EXPECT_EQ(prop.proxies[2].shape, KitProxy::Shape::Hull);
    EXPECT_EQ(prop.proxies[2].points.size(), 6u);
    ASSERT_EQ(prop.sockets.size(), 1u);
    EXPECT_EQ(prop.sockets[0].name, "grip");
    EXPECT_EQ(prop.fractureGlb, "synthetic_wall.glb");
    EXPECT_EQ(prop.containerJson, R"({"reserved":true})");
    EXPECT_EQ(kit.glbDigests.size(), 3u);
}

TEST_F(PropKitTest, KeepsDetailMetadataWithTheAuthoredLevels) {
    const auto original = Load();
    const auto& placed = original.parts.at("tin_cup");
    EXPECT_FALSE(placed.held);
    EXPECT_FALSE(placed.hero);
    EXPECT_EQ(placed.TriangleLimit(0), 12000u);
    EXPECT_EQ(placed.LodPixelLimit(), 2u);
    auto doc = Json::parse(manifest);
    auto& part = doc["parts"][0];
    part["detail_role"] = "held";
    part["detail_tier"] = "hero";
    part["lods"][1]["max_deviation_m"] = 0.005;
    manifest = doc.dump();
    const auto kit = Load();
    const auto& held = kit.parts.at("tin_cup");
    EXPECT_TRUE(held.held);
    EXPECT_TRUE(held.hero);
    EXPECT_EQ(held.TriangleLimit(0), 60000u);
    EXPECT_EQ(held.LodPixelLimit(), 1u);
    ASSERT_EQ(held.maxDeviationM.size(), 2u);
    EXPECT_FALSE(held.maxDeviationM[0]);
    EXPECT_EQ(held.maxDeviationM[1], 0.005);
}

TEST(KitLodTest, LockBorderPreservesTheModularJoin) {
    // Vertex 1 subdivides the bottom edge of a tile where two neighbours meet.
    // Removing it costs zero geometric error but creates a T-junction.
    constexpr auto positions = std::to_array<float>({0, 0, 0, 1, 0, 0, 2, 0, 0, 2, 1, 0, 0, 1, 0});
    constexpr auto faces = std::to_array<unsigned>({0, 1, 4, 1, 3, 4, 1, 2, 3});
    const auto preservesJoin = [&](unsigned options) {
        std::array<unsigned, faces.size()> result{};
        const auto count = meshopt_simplify(result.data(),
                                            faces.data(),
                                            faces.size(),
                                            positions.data(),
                                            positions.size() / 3,
                                            3 * sizeof(float),
                                            6,
                                            0.01f,
                                            options,
                                            nullptr);
        const auto hasEdge = [&](unsigned a, unsigned b) {
            for (std::size_t i = 0; i < count; i += 3)
                for (std::size_t j = 0; j < 3; ++j)
                    if (result[i + j] == a && result[i + (j + 1) % 3] == b)
                        return true;
            return false;
        };
        return hasEdge(0, 1) && hasEdge(1, 2);
    };
    EXPECT_FALSE(preservesJoin(meshopt_SimplifyErrorAbsolute));
    EXPECT_TRUE(preservesJoin(meshopt_SimplifyErrorAbsolute | meshopt_SimplifyLockBorder));
}

TEST_F(PropKitTest, EitherHeldOrHeroTightensTheSwitchError) {
    const auto original = Json::parse(manifest);
    for (const auto* key : {"detail_role", "detail_tier"}) {
        auto doc = original;
        doc["parts"][0][key] = std::string_view(key) == "detail_role" ? "held" : "hero";
        manifest = doc.dump();
        const auto kit = Load();
        EXPECT_EQ(kit.parts.at("tin_cup").LodPixelLimit(), 1u);
    }
}

TEST_F(PropKitTest, PropVariationIsBoundedAndRepeatable) {
    using Words = std::array<std::uint32_t, 3>;
    const auto load_variation = [&]() -> std::optional<Luminumbra::Rendering::PropVariationRanges> {
        const auto prop = Load().parts.at("tin_cup").prop;
        if (!prop.has_value()) {
            ADD_FAILURE() << "tin_cup prop metadata missing";
            return std::nullopt;
        }
        return prop->variation;
    };
    const auto defaults = load_variation();
    if (!defaults.has_value())
        return;
    for (const auto seed : {0u, 3u, 14u})
        EXPECT_EQ(std::bit_cast<Words>(defaults->Sample(seed)), Words{});

    auto input = Json::parse(manifest);
    auto& variation = input.at("parts").at(0).at("prop")["variation"];
    variation = {{"tint", .25}, {"dirt", 1}, {"edge_wear", 1}};
    manifest = input.dump();
    const auto ranges = load_variation();
    const auto reloaded = load_variation();
    if (!ranges.has_value() || !reloaded.has_value())
        return;
    // Pin the exact three binary32 words, including dependence on the upper seed bits.
    EXPECT_EQ(std::bit_cast<Words>(ranges->Sample(0)), (Words{0x3e444152, 0x3edcf13e, 0x3cd88ba0}));
    EXPECT_EQ(std::bit_cast<Words>(ranges->Sample(1ull << 32)),
              (Words{0x3e0858b6, 0x3e5eb57c, 0x3f2f5797}));
    for (std::uint64_t seed = 0; seed < 4096; ++seed) {
        const auto sample = ranges->Sample(seed);
        EXPECT_LT(std::abs(sample.tint), .25f);
        EXPECT_GT(sample.dirt, 0.f);
        EXPECT_LT(sample.dirt, 1.f);
        EXPECT_GT(sample.edgeWear, 0.f);
        EXPECT_LT(sample.edgeWear, 1.f);
        EXPECT_EQ(std::bit_cast<Words>(sample), std::bit_cast<Words>(reloaded->Sample(seed)));
    }
    variation = {{"dirt", .125}};
    manifest = input.dump();
    const auto small_spec = load_variation();
    if (!small_spec.has_value())
        return;
    const auto small = small_spec->Sample(3);
    EXPECT_EQ(small.tint, 0.f);
    EXPECT_EQ(small.dirt, ranges->Sample(3).dirt * .125f);
    EXPECT_EQ(small.edgeWear, 0.f);
}

TEST_F(PropKitTest, PropVariationRefusesInvalidRanges) {
    constexpr auto path = "/parts/0/prop/variation";
    Change(path, Json::array(), "unexpected kit fields");
    Change(path, Json{{"seed", 1}}, "unexpected kit fields");
    Change(path, Json{{"tint", .251}}, "tint out of range");
    Change(path, Json{{"dirt", -.1}}, "dirt out of range");
    Change(path, Json{{"edge_wear", 1.01}}, "edge_wear out of range");
    Change(path, Json{{"dirt", true}}, "dirt must be a number");
    Change(path, Json{{"edge_wear", "1"}}, "edge_wear must be a number");
}

TEST_F(PropKitTest, FracturePinBindsTheExactSidecarBytes) {
    const auto kit = Load();
    const auto& tin_cup = kit.parts.at("tin_cup");
    ASSERT_TRUE(tin_cup.prop.has_value());
    if (!tin_cup.prop) {
        return;
    }
    ASSERT_NE(tin_cup.prop->fractureSet, nullptr);
    EXPECT_EQ(kit.fractureSidecarDigests.size(), 1u);
    Change("/fracture_sidecars/synthetic_wall.fracture.json",
           std::string(64, '0'),
           "fracture sidecar digest mismatch");
    sidecar.push_back(' ');
    glbs.at("synthetic_wall.fracture.json") = Bytes(sidecar);
    Refuses("fracture sidecar digest mismatch");
    glbs.erase("synthetic_wall.fracture.json");
    Refuses("GLB inventory mismatch");
}

TEST_F(PropKitTest, DigestPinsTheManifestButIgnoresFormatting) {
    const auto digest = AssetKitDigest(manifest);
    EXPECT_EQ(digest.size(), 64u);
    EXPECT_EQ(AssetKitDigest(Json::parse(manifest).dump(4)), digest);
    EXPECT_NO_THROW((void)LoadAssetKit(manifest, glbs, digest, options));
    EXPECT_THROW((void)LoadAssetKit(manifest, glbs, std::string(64, '0'), options),
                 std::invalid_argument);
    auto changed = Json::parse(manifest);
    changed.at("parts").at(0).at("prop")["mass_g"] = 91;
    EXPECT_THROW((void)LoadAssetKit(changed.dump(), glbs, digest, options), std::invalid_argument);
}

TEST_F(PropKitTest, ShippedMaterialsCoverTheFixture) {
    for (const auto* id : {"steel", "wood_dry"})
        EXPECT_TRUE(materials.contains(id)) << id;
}

TEST_F(PropKitTest, RefusesMaterialsItCannotResolve) {
    options.hasPhysicalMaterial = nullptr;
    Refuses("prop parts need a physical material registry");
    options.hasPhysicalMaterial = [](std::string_view) {
        return false;
    };
    Refuses("unknown physical material steel");
    options.hasPhysicalMaterial = [this](std::string_view id) {
        return materials.contains(std::string(id));
    };
    Change("/parts/0/prop/material_id", "no_such_material", "unknown physical material");
    Change("/parts/0/prop/material_id", "Steel", "invalid material_id");
    Change("/parts/0/prop/material_id", 7, "material_id must be a string");
    Change("/parts/0/prop/material_slots/handle", "no_such_material", "unknown physical material");
    Change("/parts/0/prop/material_slots", Json::object(), "material_slots needs 1 to 16");
    Change("/parts/0/prop/material_slots", Json{{"bad slot", "steel"}}, "invalid material slot");
    Json many = Json::object();
    for (int i = 0; i < 17; ++i)
        many["slot" + std::to_string(i)] = "steel";
    Change("/parts/0/prop/material_slots", many, "material_slots needs 1 to 16");
}

TEST_F(PropKitTest, RefusesBadBenchFrames) {
    Change("/parts/0/prop/bench_frame/axes/0", Json::array({2, 0, 0}), "out of range");
    Change("/parts/0/prop/bench_frame/axes/0", Json::array({0.5, 0, 0}), "not unit length");
    Change("/parts/0/prop/bench_frame/axes/0", Json::array({0, 1, 0}), "not orthogonal");
    Change("/parts/0/prop/bench_frame/axes/2", Json::array({0, 0, -1}), "not right-handed");
    Change("/parts/0/prop/bench_frame/axes", Json::array({Json::array({1, 0, 0})}), "needs 3 axes");
    Change("/parts/0/prop/bench_frame/origin", Json::array({0, 0, 1000}), "out of range");
    Change("/parts/0/prop/bench_frame/origin", Json::array({0, 0}), "must have 3 numbers");
    Change("/parts/0/prop/bench_frame/origin", Json::array({0, "a", 0}), "must be a number");
    Change("/parts/0/prop/bench_frame", Json{{"origin", {0, 0, 0}}}, "unexpected kit fields");
    Change("/parts/0/prop/item_origin", Json::array({0, 0, 101}), "out of range");
    Change("/parts/0/prop/support_normal", Json::array({0, 2, 0}), "out of range");
    Change("/parts/0/prop/support_normal", Json::array({0, 0.5, 0}), "not unit length");
}

TEST_F(PropKitTest, RefusesBadFootprints) {
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({0, 0}), Json::array({1, 0})}),
           "3 to 32 vertices");
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({-0.04, -0.04}),
                        Json::array({-0.04, 0.04}),
                        Json::array({0.04, 0.04}),
                        Json::array({0.04, -0.04})}),
           "positive area");
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({0, 0}),
                        Json::array({0.1, -0.1}),
                        Json::array({0.2, 0.1}),
                        Json::array({0.2, 0})}),
           "self-intersects");
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({0, 0}),
                        Json::array({0.0001, 0}),
                        Json::array({0.0001, 0.1}),
                        Json::array({0, 0.1})}),
           "edge too short");
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({0, 0}),
                        Json::array({0.1, 0}),
                        Json::array({0.05, 0}),
                        Json::array({0.05, 0.1})}),
           "self-intersects");
    Change("/parts/0/prop/footprint",
           Json::array({Json::array({0, 0, 0}), Json::array({1, 0}), Json::array({1, 1})}),
           "2 numbers");
    Json circle = Json::array();
    for (int i = 0; i < 33; ++i)
        circle.push_back(Json::array({0.05 * std::cos(i * 0.19), 0.05 * std::sin(i * 0.19)}));
    Change("/parts/0/prop/footprint", circle, "3 to 32 vertices");
    Change("/parts/0/prop/contact_centroid", Json::array({0.5, 0}), "outside the footprint hull");
    Change("/parts/0/prop/contact_centroid", Json::array({0}), "needs 2 numbers");
}

TEST_F(PropKitTest, AcceptsAnLShapedFootprintWhoseCentroidIsInItsHull) {
    // Concave footprints are legal; the centroid test uses the convex hull of the contact area.
    auto document = Json::parse(manifest);
    document.at(Json::json_pointer(std::string(kProp) + "/footprint")) =
        Json::array({Json::array({0, 0}),
                     Json::array({0.2, 0}),
                     Json::array({0.2, 0.05}),
                     Json::array({0.05, 0.05}),
                     Json::array({0.05, 0.2}),
                     Json::array({0, 0.2})});
    document.at(Json::json_pointer(std::string(kProp) + "/contact_centroid")) =
        Json::array({0.08, 0.08});
    manifest = document.dump();
    EXPECT_NO_THROW((void)Load());
}

TEST_F(PropKitTest, RefusesBadMassesAndKeys) {
    Change("/parts/0/prop/mass_g", 0, "mass_g out of range");
    Change("/parts/0/prop/mass_g", 10'000'001, "mass_g out of range");
    Change("/parts/0/prop/mass_g", -5, "mass_g out of range");
    Change("/parts/0/prop/mass_g", 1.5, "mass_g out of range");
    Change("/parts/0/prop/mass_g", "90", "mass_g out of range");
    Change("/parts/0/prop/extra", 1, "unexpected kit fields");
    Remove("/parts/0/prop/mass_g", "missing field mass_g");
    Remove("/parts/0/prop/sockets", "missing field sockets");
    Remove("/parts/0/prop/proxies", "missing field proxies");
    Change("/parts/0/sound_id", "sound_cup", "unexpected kit fields");
    Remove("/parts/0/prop", "unexpected kit fields");
}

TEST_F(PropKitTest, ProxyCapsAndShapes) {
    const Json box = {
        {"shape", "box"}, {"center", {0, 0.05, 0}}, {"half_extents", {0.04, 0.05, 0.04}}};
    Json eight = Json::array();
    for (int i = 0; i < 8; ++i)
        eight.push_back(box);
    auto document = Json::parse(manifest);
    document.at(Json::json_pointer(std::string(kProp) + "/proxies")) = eight;
    manifest = document.dump();
    EXPECT_NO_THROW((void)Load()) << "eight proxies is the structural budget";
    eight.push_back(box);
    Change("/parts/0/prop/proxies", eight, "proxies needs 1 to 8 shapes");
    Change("/parts/0/prop/proxies", Json::array(), "proxies needs 1 to 8 shapes");
    Change("/parts/0/prop/proxies", Json::array({Json{{"shape", "cone"}}}), "unknown proxy shape");
    Change(
        "/parts/0/prop/proxies", Json::array({Json{{"center", {0, 0, 0}}}}), "proxy needs a shape");
    Change("/parts/0/prop/proxies/0/half_extents", Json::array({0, 0.05, 0.04}), "out of range");
    Change(
        "/parts/0/prop/proxies/0/half_extents", Json::array({0.04, 0.05}), "must have 3 numbers");
    Change("/parts/0/prop/proxies/0/rotation", Json::array({0, 0, 0}), "unexpected kit fields");
    document = Json::parse(manifest);
    document.at("parts").at(0).at("prop").at("proxies").at(1) = Json{
        {"shape", "capsule"}, {"center", {0.05, 0.05, 0}}, {"radius", 0.01}, {"half_height", 0.03}};
    manifest = document.dump();
    EXPECT_NO_THROW((void)Load());
    Change("/parts/0/prop/proxies/1/radius", -0.01, "out of range");
    Change("/parts/0/prop/proxies/1/half_height", 0, "out of range");
    document = Json::parse(manifest);
    document.at("parts").at(0).at("prop").at("proxies").at(1) =
        Json{{"shape", "sphere"}, {"center", {0, 0, 0}}, {"radius", 0.02}};
    manifest = document.dump();
    EXPECT_NO_THROW((void)Load());
    document.at("parts").at(0).at("prop").at("proxies").at(1)["spin"] = 1;
    manifest = document.dump();
    Refuses("unexpected kit fields");
}

TEST_F(PropKitTest, HullCapsAndDegeneracy) {
    const auto points = [](int count) {
        Json out = Json::array();
        for (int i = 0; i < count; ++i)
            out.push_back(Json::array({0.01 * std::cos(i), 0.01 * std::sin(i), 0.002 * i}));
        return out;
    };
    Change("/parts/0/prop/proxies/2/points", points(33), "hull needs 4 to 32 points");
    Change("/parts/0/prop/proxies/2/points", points(3), "hull needs 4 to 32 points");
    Change("/parts/0/prop/proxies/2/points",
           Json::array({Json::array({0, 0, 0}),
                        Json::array({1, 0, 0}),
                        Json::array({0, 1, 0}),
                        Json::array({1, 1, 0})}),
           "hull is degenerate");
    Change("/parts/0/prop/proxies/2/points",
           Json::array({Json::array({0, 0, 0}),
                        Json::array({0, 0, 0}),
                        Json::array({0, 1, 0}),
                        Json::array({0, 0, 1})}),
           "duplicate points");
    auto document = Json::parse(manifest);
    document.at(Json::json_pointer("/parts/0/prop/proxies/2/points")) = points(32);
    manifest = document.dump();
    EXPECT_NO_THROW((void)Load()) << "32 hull points is the cap";
}

TEST_F(PropKitTest, SocketsFractureAndContainer) {
    Change("/parts/0/prop/sockets/0/name", "Grip", "invalid name");
    Change("/parts/0/prop/sockets/0/axes/1", Json::array({0, 0, 1}), "not orthogonal");
    Json sockets = Json::array();
    for (int i = 0; i < 17; ++i)
        sockets.push_back(Json{{"name", "s" + std::to_string(i)},
                               {"origin", {0, 0, 0}},
                               {"axes", {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}});
    Change("/parts/0/prop/sockets", sockets, "too many sockets");
    auto duplicated =
        Json::array({Json::parse(manifest).at("parts").at(0).at("prop").at("sockets").at(0)});
    duplicated.push_back(duplicated.at(0));
    Change("/parts/0/prop/sockets", duplicated, "duplicate socket grip");
    Change("/parts/0/prop/fracture", "missing.glb", "unresolved fracture GLB");
    Change("/parts/0/prop/fracture", "near.glb", "fracture GLB is also a LOD");
    Remove("/parts/0/prop/fracture", "unused GLB");
    Change("/parts/0/prop/container", Json::array({1}), "container must be an object");
    Change("/parts/0/prop/morph", 1, "morph must be a boolean");
    Change(
        "/parts/0/prop/container", Json{{"blob", std::string(17000, 'x')}}, "container too large");
    auto document = Json::parse(manifest);
    document.at("parts").at(0).at("prop").erase("container");
    manifest = document.dump();
    const auto without_container = Load().parts.at("tin_cup").prop;
    if (!without_container.has_value()) {
        FAIL() << "prop block lost when the container was removed";
    }
    EXPECT_TRUE(without_container->containerJson.empty()) << "container is optional";
    EXPECT_FALSE(without_container->morph) << "morph defaults to false";
    document.at("parts").at(0).at("prop")["morph"] = true;
    manifest = document.dump();
    const auto with_morph = Load().parts.at("tin_cup").prop;
    if (!with_morph.has_value()) {
        FAIL() << "prop block lost when morph was set";
    }
    EXPECT_TRUE(with_morph->morph);
}

TEST_F(PropKitTest, SharedFractureFileIsRefused) {
    auto document = Json::parse(manifest);
    auto second = document.at("parts").at(0);
    second["id"] = "tin_cup_b";
    document.at("parts").push_back(second);
    manifest = document.dump();
    Refuses("fracture GLB shared by two parts");
}

TEST_F(PropKitTest, VersionOneStaysClosedToProps) {
    auto document = Json::parse(manifest);
    document.erase("fracture_sidecars");
    glbs.erase("synthetic_wall.fracture.json");
    document["schema"] = "luminumbra.asset_kit.v1";
    manifest = document.dump();
    EXPECT_THROW((void)LoadAssetKit(manifest, glbs, AssetKitDigest(manifest), options),
                 std::invalid_argument)
        << "the v2-only entry point refuses v1";
    try {
        (void)LoadWorldContentKit("{}", "{}", manifest, glbs, "", options);
        FAIL() << "accepted a v1 manifest with a prop part";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("missing field sound_id"),
                  std::string_view::npos)
            << error.what();
    }
    document.at("parts").at(0)["sound_id"] = "sound_cup";
    document.at("parts").at(0).erase("prop");
    document.at("parts").at(0)["kind"] = "prop";
    manifest = document.dump();
    try {
        (void)LoadWorldContentKit("{}", "{}", manifest, glbs, "", options);
        FAIL() << "accepted kind prop in a v1 manifest";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("unknown part kind"), std::string_view::npos)
            << error.what();
    }
}

TEST_F(PropKitTest, BundleRecordIsValidated) {
    Change("/bundle", Json{{"index", 0}, {"count", 0}}, "invalid bundle record");
    auto document = Json::parse(manifest);
    document["bundle"] = Json{{"index", 2}, {"count", 2}};
    manifest = document.dump();
    Refuses("invalid bundle record");
    document["bundle"] = Json{{"index", 0}, {"count", 17}};
    manifest = document.dump();
    Refuses("invalid bundle record");
    document["bundle"] = Json{{"index", 1}, {"count", 2}};
    manifest = document.dump();
    const auto kit = Load();
    EXPECT_EQ(kit.bundle.index, 1u);
    EXPECT_EQ(kit.bundle.count, 2u);
}

class SplitKitTest : public PropKitTest {
protected:
    WorldContentKit LoadBundle(std::uint32_t index,
                               std::uint32_t count,
                               const char* partId,
                               const char* kitId = "salvage_props") {
        auto document = Json::parse(manifest);
        document["bundle"] = Json{{"index", index}, {"count", count}};
        document["kit_id"] = kitId;
        document.at("parts").at(0)["id"] = partId;
        const auto text = document.dump();
        return LoadAssetKit(text, glbs, AssetKitDigest(text), options);
    }

    void MergeRefuses(std::vector<WorldContentKit> bundles, std::string_view reason) {
        try {
            (void)MergeKitBundles(bundles);
            FAIL() << "merged broken bundles, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
                << error.what();
        }
    }
};

TEST_F(SplitKitTest, MergesEveryBundleOfOneKit) {
    // Shared GLBs are allowed across bundles when their digests agree.
    const std::vector<WorldContentKit> bundles{LoadBundle(1, 2, "tin_cup_b"),
                                               LoadBundle(0, 2, "tin_cup_a")};
    const auto merged = MergeKitBundles(bundles);
    EXPECT_EQ(merged.parts.size(), 2u);
    EXPECT_TRUE(merged.parts.contains("tin_cup_a"));
    EXPECT_TRUE(merged.parts.contains("tin_cup_b"));
    EXPECT_EQ(merged.bundle.count, 1u);
    EXPECT_EQ(merged.glbDigests.size(), 3u);
}

TEST_F(SplitKitTest, ChecksMaterialSharingAcrossTheWholeKit) {
    options.admission = KitAdmission::FirstParty;
    std::vector<WorldContentKit> bundles;
    for (std::uint32_t index = 0; index < 5; ++index) {
        const auto id = "cup_" + std::to_string(index);
        auto bundle = LoadBundle(index, 5, id.c_str());
        bundle.librarySlots["synthetic_wall.glb"].push_back(
            {"handle", "pin", "wood", "", "matte_dielectric"});
        bundles.push_back(std::move(bundle));
    }
    MergeRefuses(bundles, "material wood shared by 5 parts needs macro tint");
    bundles.front().admission = KitAdmission::Mod;
    MergeRefuses(bundles, "bundle admission mismatch");
}

TEST_F(SplitKitTest, RefusesIncompleteOrConflictingBundles) {
    MergeRefuses({}, "no bundles to merge");
    MergeRefuses({LoadBundle(0, 2, "tin_cup_a")}, "bundle count mismatch");
    MergeRefuses({LoadBundle(0, 2, "tin_cup_a"), LoadBundle(0, 2, "tin_cup_b")},
                 "duplicate bundle index");
    MergeRefuses({LoadBundle(0, 2, "tin_cup"), LoadBundle(1, 2, "tin_cup")},
                 "duplicate part tin_cup");
    MergeRefuses({LoadBundle(0, 2, "tin_cup_a"), LoadBundle(1, 2, "tin_cup_b", "other_kit")},
                 "bundle kit_id mismatch");
    MergeRefuses({LoadBundle(0, 2, "tin_cup_a"), LoadBundle(1, 3, "tin_cup_b")},
                 "bundle count mismatch");
    auto conflicting = LoadBundle(1, 2, "tin_cup_b");
    conflicting.glbDigests["near.glb"] = std::string(64, 'a');
    MergeRefuses({LoadBundle(0, 2, "tin_cup_a"), conflicting},
                 "bundle GLB digest conflict near.glb");
    auto v1 = LoadBundle(0, 1, "tin_cup_a");
    v1.schemaVersion = 1;
    MergeRefuses({v1}, "only v2 kits can be split");
}

TEST_F(SplitKitTest, BiomeBindingRefusesAnUnmergedBundle) {
    auto document = VariantAtlas(3);
    document["bundle"] = Json{{"index", 0}, {"count", 2}};
    const auto text = document.dump();
    const auto atlas = Read(root / "data/common/atlas_biomes.json");
    const auto bindings = Read(root / "data/common/atlas_content.json");
    const auto near = Read(fs::path(KIT_FIXTURE_DIR) / "near.glb");
    const auto far = Read(fs::path(KIT_FIXTURE_DIR) / "far.glb");
    const KitGlbs files{{"near.glb", Bytes(near)}, {"far.glb", Bytes(far)}};
    try {
        (void)LoadWorldContentKit(atlas, bindings, text, files, "");
        FAIL() << "bound biomes against one bundle of a split kit";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("must be merged before biome binding"),
                  std::string_view::npos)
            << error.what();
    }
}

TEST_F(SplitKitTest, PropsAreExemptFromBiomeBindingAndCannotBeBound) {
    // Same atlas kit as version 2 plus the prop part. Resolution runs before the pin check, so
    // reaching the digest mismatch proves every join passed without an "unused kit part".
    auto document = VariantAtlas(3);
    const auto prop = Json::parse(manifest).at("parts").at(0);
    document["fracture_sidecars"] = Json::parse(manifest).at("fracture_sidecars");
    document.at("glbs")["synthetic_wall.glb"] =
        Json::parse(manifest).at("glbs").at("synthetic_wall.glb");
    document.at("parts").push_back(prop);
    const auto text = document.dump();
    const auto atlas = Read(root / "data/common/atlas_biomes.json");
    auto bindings = Read(root / "data/common/atlas_content.json");
    const KitGlbs files{{"near.glb", Bytes(nearMesh)},
                        {"far.glb", Bytes(farMesh)},
                        {"synthetic_wall.glb", Bytes(wall)},
                        {"synthetic_wall.fracture.json", Bytes(sidecar)}};
    std::string digest;
    try {
        (void)LoadWorldContentKit(atlas, bindings, text, files, "", options);
        FAIL() << "pin mismatch expected";
    } catch (const std::invalid_argument& error) {
        const std::string_view message = error.what();
        ASSERT_NE(message.find("world content digest mismatch "), std::string_view::npos)
            << message;
        digest = std::string(message.substr(message.rfind(' ') + 1));
    }
    const auto kit = LoadWorldContentKit(atlas, bindings, text, files, digest, options);
    EXPECT_EQ(kit.parts.size(), 33u);
    EXPECT_EQ(kit.parts.at("tin_cup").kind, "prop");
    EXPECT_EQ(kit.biomes.size(), 9u);

    // Binding a surface slot to the prop part is an unresolved reference, not a free pass.
    auto broken = Json::parse(bindings);
    broken.at("surface").begin().value() = "tin_cup";
    bindings = broken.dump();
    EXPECT_THROW((void)LoadWorldContentKit(atlas, bindings, text, files, digest, options),
                 std::invalid_argument);
}
} // namespace

int main(int argc, char** argv) {
    auto& audioBindings = Luminumbra::TestSupport::AudioBindings();
    testing::InitGoogleTest(&argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "--variety") {
        if (argc != 5 && argc != 7)
            return 2;
        try {
            KitLoadOptions options;
            const std::string_view policy(argv[4]);
            if (policy == "first-party")
                options.admission = KitAdmission::FirstParty;
            else if (policy == "official-server-list")
                options.admission = KitAdmission::OfficialServerList;
            else if (policy != "mod")
                return 2;
            if (argc == 7) {
                auto library = Luminumbra::Rendering::MaterialLibrary::Load(
                    argv[5], argv[6], root / "data/common/physical_materials.json");
                options.hasMacroTint = [generation = std::move(library),
                                        expected =
                                            std::string(argv[6])](const KitLibrarySlot& slot) {
                    if (slot.pin != expected)
                        throw std::invalid_argument("matlib.pin");
                    const auto& surface = generation.Resolve(slot.id, slot.strip);
                    const auto& wear = surface.material->wear;
                    return wear.enabled && wear.macro_amplitude > 0;
                };
            }
            const auto kit = AdmitSnapshot(argv[2], argv[3], &options);
            for (const auto& message : kit.warnings)
                std::cerr << message << '\n';
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    if (argc > 1 && std::string_view(argv[1]) == "--admit") {
        if (argc != 4 && argc != 6) {
            std::cerr << "expected --admit DIRECTORY WORLD_CONTENT_SHA256 [PART_SOUND SHA256]\n";
            return 2;
        }
        try {
            const auto kit = AdmitSnapshot(argv[2], argv[3]);
            for (const auto& warning : kit.warnings)
                std::cerr << "Warning: " << warning << '\n';
            if (argc == 6) {
                const auto sidecar = Read(argv[4]);
                if (Luminumbra::Authoring::Detail::Sha256(Bytes(sidecar)) != argv[5])
                    throw std::invalid_argument("part sound digest mismatch");
                audioBindings =
                    LoadPartSounds(kit, sidecar, Read(root / "data/audio/sfx_main.bank.json"));
                if (audioBindings.empty()) {
                    throw std::invalid_argument("prop audio comes from physical materials");
                }
                std::cout << "Resolved " << audioBindings.size() << " sound bindings\n";
                // The Atlas mixer fixture requires both contact and foliage bindings.
                // Standalone plants have only scatter sounds, checked by LoadPartSounds.
                if (!kit.biomes.empty()) {
                    testing::GTEST_FLAG(filter) = "PartAudio.*";
                    if (RUN_ALL_TESTS() != 0) {
                        return 1;
                    }
                }
            }
            std::cout << "Admitted " << kit.kitId << " (" << kit.parts.size() << " parts, "
                      << kit.biomes.size() << " biomes)\n";
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    const auto nearMesh = Read(fs::path(KIT_FIXTURE_DIR) / "near.glb");
    const auto farMesh = Read(fs::path(KIT_FIXTURE_DIR) / "far.glb");
    const auto kit =
        LoadWorldContentKit(Read(root / "data/common/atlas_biomes.json"),
                            Read(root / "data/common/atlas_content.json"),
                            Read(root / "test/fixtures/world_content/atlas_kit.json"),
                            {{"near.glb", Bytes(nearMesh)}, {"far.glb", Bytes(farMesh)}},
                            pin);
    audioBindings =
        LoadPartSounds(kit,
                       Read(root / "parts-library/manifests/atlas-fixture-v1.sound.json"),
                       Read(root / "data/audio/sfx_main.bank.json"));
    return RUN_ALL_TESTS();
}
