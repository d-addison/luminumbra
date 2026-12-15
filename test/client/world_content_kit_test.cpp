#include "luminumbra_client/app/WorldContentKit.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <deque>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <iterator>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

namespace Luminumbra::TestSupport {
Client::App::PartSounds audioBindings;
}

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

// Enumerate the verified tree independently of the manifest. Keep the backing
// strings alive until admission has checked every span, including shared LODs.
WorldContentKit AdmitSnapshot(const fs::path& directory, std::string_view expected) {
    std::deque<std::string> payloads;
    KitGlbs glbs;
    for (const auto& entry : fs::recursive_directory_iterator(directory)) {
        const auto name = entry.path().lexically_relative(directory).generic_string();
        if (entry.is_symlink())
            throw std::invalid_argument("unexpected link " + name);
        if (entry.is_directory() || name == "manifest.json")
            continue;
        if (!entry.is_regular_file() || entry.path().extension() != ".glb")
            throw std::invalid_argument("unexpected kit file " + name);
        glbs.emplace(name, Bytes(payloads.emplace_back(Read(entry.path()))));
    }
    return LoadWorldContentKit(Read(root / "data/common/atlas_biomes.json"),
                               Read(root / "data/common/atlas_content.json"),
                               Read(directory / "manifest.json"),
                               glbs,
                               expected);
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
} // namespace

int main(int argc, char** argv) {
    using Luminumbra::TestSupport::audioBindings;
    testing::InitGoogleTest(&argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "--admit") {
        if (argc != 4 && argc != 6) {
            std::cerr << "expected --admit DIRECTORY WORLD_CONTENT_SHA256 [PART_SOUND SHA256]\n";
            return 2;
        }
        try {
            const auto kit = AdmitSnapshot(argv[2], argv[3]);
            if (argc == 6) {
                const auto sidecar = Read(argv[4]);
                if (Luminumbra::Authoring::Detail::Sha256(Bytes(sidecar)) != argv[5])
                    throw std::invalid_argument("part sound digest mismatch");
                audioBindings =
                    LoadPartSounds(kit, sidecar, Read(root / "data/audio/sfx_main.bank.json"));
                std::cout << "Resolved " << audioBindings.size() << " sound bindings\n";
                testing::GTEST_FLAG(filter) = "PartAudio.*";
                if (RUN_ALL_TESTS() != 0)
                    return 1;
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
