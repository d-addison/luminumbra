// .lmesh v2 (LMS2) +.lanim round-trip coverage.
//
// Builds a tiny rigged glTF (two joints, skinned triangle, one animation with
// rotation + translation channels) programmatically, runs the asset processor
// import, reloads the emitted LMS2 +.lanim files and asserts field-level
// equality against the authored fixture. A double-run bitwise determinism
// check guards the writer.

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "../authoring/GeneratedBodyRigs.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

int asset_processor_main(int argc, char* argv[]);
void process_gltf(const std::string& input_path, const std::string& output_path);
bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace {

using luminumbra::animation::AnimClipAsset;
using luminumbra::animation::AnimTargetType;
using luminumbra::animation::AnimTrack;
using luminumbra::animation::HashJointName;
using luminumbra::animation::kLanimMagic;
using luminumbra::animation::kLms2Magic;
using luminumbra::animation::LoadAnimClipAsset;
using luminumbra::animation::LoadSkinnedMeshAsset;
using luminumbra::animation::SkinnedMeshAsset;
using luminumbra::animation::SkinnedVertexData;

struct BufferView {
    size_t offset;
    size_t length;
};

class TempDirectory {
public:
    TempDirectory() {
        path_ =
            Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_skeletal_round_trip_");
    }

    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

template<typename T>
BufferView AppendValues(std::vector<unsigned char>& buffer, const std::vector<T>& values) {
    while ((buffer.size() % 4) != 0) {
        buffer.push_back(0);
    }

    const size_t offset = buffer.size();
    const size_t length = values.size() * sizeof(T);
    buffer.resize(offset + length);
    std::memcpy(buffer.data() + offset, values.data(), length);
    return {offset, length};
}

std::string Base64Encode(const std::vector<unsigned char>& bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string encoded;
    encoded.reserve(((bytes.size() + 2) / 3) * 4);

    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t octet0 = bytes[i];
        const uint32_t octet1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
        const uint32_t octet2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
        const uint32_t triple = (octet0 << 16) | (octet1 << 8) | octet2;

        encoded.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        encoded.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        encoded.push_back((i + 1 < bytes.size()) ? kAlphabet[(triple >> 6) & 0x3F] : '=');
        encoded.push_back((i + 2 < bytes.size()) ? kAlphabet[triple & 0x3F] : '=');
    }

    return encoded;
}

// Authored animation keys (shared between the glTF fixture and assertions).
const std::vector<float> kAnimTimes = {0.0f, 1.0f};
const std::vector<float> kHeadRotationKeys = {
    0.0f,
    0.0f,
    0.0f,
    1.0f,
    0.0f,
    0.0f,
    0.7071068f,
    0.7071068f,
};
const std::vector<float> kSpineTranslationKeys = {
    0.0f,
    0.0f,
    0.0f,
    0.0f,
    0.25f,
    0.0f,
};

void WriteRiggedTriangleGltf(const std::filesystem::path& path,
                             bool childFirst = false,
                             const std::string& interpolation = "LINEAR") {
    const std::vector<float> positions = {
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
    };
    const std::vector<float> normals = {
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
    };
    const std::vector<float> uvs = {
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
    };
    std::vector<uint8_t> jointIndices = {
        0,
        0,
        0,
        0,
        0,
        1,
        0,
        0,
        1,
        0,
        0,
        0,
    };
    const std::vector<float> jointWeights = {
        1.0f,
        0.0f,
        0.0f,
        0.0f,
        0.5f,
        0.5f,
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        0.0f,
    };
    const std::vector<uint16_t> indices = {0, 1, 2};

    // Column-major inverse bind matrices: spine = identity, head undoes its
    // (0, 1, 0) bind translation.
    std::vector<float> inverseBind(32, 0.0f);
    inverseBind[0] = inverseBind[5] = inverseBind[10] = inverseBind[15] = 1.0f;
    inverseBind[16] = inverseBind[21] = inverseBind[26] = inverseBind[31] = 1.0f;
    inverseBind[29] = -1.0f; // head: translate(0, -1, 0)
    if (childFirst) {
        for (auto& index : jointIndices)
            index = 1 - index;
        std::swap_ranges(inverseBind.begin(), inverseBind.begin() + 16, inverseBind.begin() + 16);
    }

    auto times = kAnimTimes;
    auto rotationKeys = kHeadRotationKeys;
    auto translationKeys = kSpineTranslationKeys;
    if (interpolation == "CUBICSPLINE") {
        times = {0, 2};
        rotationKeys = {0, 0, 0, 0, 0, 0, 0,          1,          0, 0, 0, 0,
                        0, 0, 0, 0, 0, 0, 0.7071068f, 0.7071068f, 0, 0, 0, 0};
        translationKeys = {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.25f, 0, 0, 0, 0};
    }
    std::vector<unsigned char> buffer;
    const std::array<BufferView, 10> views = {
        AppendValues(buffer, positions),
        AppendValues(buffer, normals),
        AppendValues(buffer, uvs),
        AppendValues(buffer, jointIndices),
        AppendValues(buffer, jointWeights),
        AppendValues(buffer, indices),
        AppendValues(buffer, inverseBind),
        AppendValues(buffer, times),
        AppendValues(buffer, rotationKeys),
        AppendValues(buffer, translationKeys),
    };

    std::ostringstream gltf;
    gltf << R"({
  "asset": {"version": "2.0"},
  "buffers": [{
    "byteLength": )"
         << buffer.size() << R"(,
    "uri": "data:application/octet-stream;base64,)"
         << Base64Encode(buffer) << R"("
  }],
  "bufferViews": [
)";

    for (size_t i = 0; i < views.size(); ++i) {
        gltf << R"(    {"buffer": 0, "byteOffset": )" << views[i].offset << R"(, "byteLength": )"
             << views[i].length << "}";
        gltf << ((i + 1 == views.size()) ? "\n" : ",\n");
    }

    gltf << R"(  ],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 3, "componentType": 5121, "count": 3, "type": "VEC4"},
    {"bufferView": 4, "componentType": 5126, "count": 3, "type": "VEC4"},
    {"bufferView": 5, "componentType": 5123, "count": 3, "type": "SCALAR"},
    {"bufferView": 6, "componentType": 5126, "count": 2, "type": "MAT4"},
    {"bufferView": 7, "componentType": 5126, "count": 2, "type": "SCALAR", "min": [0.0], "max": [1.0]},
    {"bufferView": 8, "componentType": 5126, "count": 2, "type": "VEC4"},
    {"bufferView": 9, "componentType": 5126, "count": 2, "type": "VEC3"}
  ],
  "meshes": [{
    "primitives": [
      {"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2, "JOINTS_0": 3, "WEIGHTS_0": 4}, "indices": 5}
    ]
  }],
  "skins": [{"joints": [0, 1], "inverseBindMatrices": 6, "skeleton": 0}],
  "animations": [{
    "name": "wiggle",
    "samplers": [
      {"input": 7, "output": 8, "interpolation": "LINEAR"},
      {"input": 7, "output": 9, "interpolation": "LINEAR"}
    ],
    "channels": [
      {"sampler": 0, "target": {"node": 1, "path": "rotation"}},
      {"sampler": 1, "target": {"node": 0, "path": "translation"}}
    ]
  }],
  "nodes": [
    {"name": "spine", "children": [1]},
    {"name": "head", "translation": [0.0, 1.0, 0.0]},
    {"name": "body", "mesh": 0, "skin": 0}
  ],
  "scenes": [{"nodes": [0, 2]}],
  "scene": 0
}
)";

    std::ofstream out(path);
    auto json = gltf.str();
    if (childFirst)
        json.replace(json.find("\"joints\": [0, 1]"), 16, "\"joints\": [1, 0]");
    for (size_t at = 0; (at = json.find("LINEAR", at)) != std::string::npos;) {
        json.replace(at, 6, interpolation);
        at += interpolation.size();
    }
    if (interpolation == "CUBICSPLINE") {
        const auto timeMax = json.find("\"max\": [1.0]", json.find("\"bufferView\": 7"));
        json.replace(timeMax, 12, "\"max\": [2.0]");
        for (const auto view : {8, 9}) {
            const auto at =
                json.find("\"count\": 2", json.find("\"bufferView\": " + std::to_string(view)));
            json.replace(at, 10, "\"count\": 6");
        }
    }
    out << json;
}

std::vector<char> ReadAllBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

const SkinnedVertexData*
FindVertexByPosition(const SkinnedMeshAsset& mesh, float x, float y, float z) {
    for (const SkinnedVertexData& v : mesh.vertices) {
        if (std::fabs(v.pos[0] - x) < 0.0001f && std::fabs(v.pos[1] - y) < 0.0001f &&
            std::fabs(v.pos[2] - z) < 0.0001f) {
            return &v;
        }
    }
    return nullptr;
}

const AnimTrack*
FindTrack(const AnimClipAsset& clip, uint32_t nameHash, AnimTargetType targetType) {
    for (const AnimTrack& track : clip.tracks) {
        if (track.header.jointNameHash == nameHash &&
            track.header.targetType == static_cast<uint32_t>(targetType)) {
            return &track;
        }
    }
    return nullptr;
}

std::filesystem::path MorphFixture() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/skinned_morph.glb";
}

bool CompileMorph(const std::filesystem::path& input,
                  const std::filesystem::path& output,
                  bool emitLods = true) {
    auto arguments = std::to_array<std::string>(
        {"asset_processor", input.string(), output.string(), "--skinned-morph", "--emit-lods"});
    std::vector<char*> argv;
    for (auto& argument : arguments) {
        argv.push_back(argument.data());
    }
    if (!emitLods) {
        argv.pop_back();
    }
    return asset_processor_main(static_cast<int>(argv.size()), argv.data()) == 0;
}
} // namespace

TEST(SkinnedMorph, RoundTripPreservesNamesDeltasDefaultsAndLods) {
    namespace anim = luminumbra::animation;
    const TempDirectory temp;
    const auto output = temp.path() / "creature.lmesh";
    EXPECT_FALSE(process_gltf_checked(MorphFixture().string(), output.string()));
    ASSERT_TRUE(CompileMorph(MorphFixture(), output));
    ASSERT_TRUE(CompileMorph(MorphFixture(), temp.path() / "second.lmesh"));
    for (const std::string suffix : {".lmesh", ".lod1.lmesh", ".lod2.lmesh", ".Bite.lanim"}) {
        const auto bytes = ReadAllBytes(temp.path() / ("creature" + suffix));
        ASSERT_FALSE(bytes.empty());
        EXPECT_EQ(bytes, ReadAllBytes(temp.path() / ("second" + suffix)));
        if (suffix.ends_with(".lanim")) {
            continue;
        }
        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / ("creature" + suffix)).string(), mesh));
        EXPECT_EQ(mesh.header.version, anim::kLms2MorphVersion);
        EXPECT_EQ(mesh.header.version, 3u);
        EXPECT_EQ(mesh.role, UINT32_MAX);
        EXPECT_TRUE(mesh.lods.empty());
        ASSERT_EQ(mesh.vertices.size(), 3u);
        EXPECT_EQ(mesh.indices.size(), 3u);
        ASSERT_EQ(mesh.morphTargets.size(), 2u);
        EXPECT_STREQ(mesh.morphTargets[0].name.data(), "Jaw");
        EXPECT_STREQ(mesh.morphTargets[1].name.data(), "Fold");
        EXPECT_FLOAT_EQ(mesh.morphTargets[0].weight, 0.25f);
        EXPECT_FLOAT_EQ(mesh.morphTargets[1].weight, 0.75f);
        ASSERT_EQ(mesh.morphDeltas.size(), 6u);
        for (size_t v = 0; v < mesh.vertices.size(); ++v) {
            EXPECT_EQ(mesh.vertices[v].weights[0], 255);
            EXPECT_FLOAT_EQ(mesh.morphDeltas[v].position[0], 0.25f);
            EXPECT_FLOAT_EQ(mesh.morphDeltas[v].normal[0], 1.0f);
            EXPECT_FLOAT_EQ(mesh.morphDeltas[v + 3].position[2], -0.5f);
            EXPECT_FLOAT_EQ(mesh.morphDeltas[v + 3].normal[0], 0.0f);
        }
    }
}

TEST(SkinnedMorph, AuthoredLevelsKeepCompactPalettesAndDistinctDeltas) {
    namespace anim = luminumbra::animation;
    const TempDirectory temp;
    const auto input = temp.path() / "chain.glb";
    const auto output = temp.path() / "chain.lmesh";
    const auto fixture = ReadAllBytes(MorphFixture());
    ASSERT_GT(fixture.size(), 20u);
    uint32_t jsonSize = 0;
    std::memcpy(&jsonSize, fixture.data() + 12, sizeof(jsonSize));
    ASSERT_LT(jsonSize, fixture.size() - 20);
    const auto* start = fixture.data() + 20;
    auto doc = nlohmann::json::parse(start, start + jsonSize);
    doc["asset"]["extras"]["body_role"] = "creature";
    doc["meshes"][0]["extras"]["body_lod"] = 0;
    doc["nodes"][1]["name"] = "finger";
    for (int level = 1; level <= 3; ++level) {
        auto geometry = doc["meshes"][0];
        geometry["extras"]["body_lod"] = level;
        auto node = doc["nodes"][2];
        node["mesh"] = level;
        doc["meshes"].push_back(geometry);
        doc["nodes"].push_back(node);
        doc["scenes"][0]["nodes"].push_back(level + 2);
    }
    // LOD3 moves the jaw by a full unit along X instead of a quarter unit.
    doc["meshes"][3]["primitives"][0]["targets"][0]["POSITION"] = 8;
    const auto writeSource = [&]() {
        auto json = doc.dump();
        while (json.size() % 4 != 0) {
            json.push_back(' ');
        }
        const auto length = static_cast<uint32_t>(fixture.size() - jsonSize + json.size());
        const auto chunk = static_cast<uint32_t>(json.size());
        std::ofstream file(input, std::ios::binary);
        file.write(fixture.data(), 8);
        file.write(reinterpret_cast<const char*>(&length), sizeof(length));
        file.write(reinterpret_cast<const char*>(&chunk), sizeof(chunk));
        file.write("JSON", 4);
        file.write(json.data(), static_cast<std::streamsize>(json.size()));
        file.write(start + jsonSize, static_cast<std::streamsize>(fixture.size() - 20 - jsonSize));
        file.close();
        return static_cast<bool>(file);
    };
    ASSERT_TRUE(writeSource());
    EXPECT_FALSE(CompileMorph(input, output));
    ASSERT_TRUE(CompileMorph(input, output, false));
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_EQ(mesh.header.version, 3u);
    ASSERT_EQ(mesh.role, 4u);
    ASSERT_EQ(mesh.joints.size(), 2u);
    ASSERT_EQ(mesh.lods.size(), 3u);
    ASSERT_EQ(mesh.morphTargets.size(), 2u);
    ASSERT_EQ(mesh.morphDeltas.size(), 6u);
    EXPECT_FLOAT_EQ(mesh.morphDeltas.front().position[0], 0.25f);
    EXPECT_FLOAT_EQ(mesh.header.boundingSphere[0], 1.0f);
    for (size_t i = 0; i < mesh.lods.size(); ++i) {
        const auto& lod = mesh.lods[i];
        EXPECT_EQ(lod.slots, std::vector<uint32_t>{0});
        ASSERT_EQ(lod.vertices.size(), 3u);
        ASSERT_EQ(lod.morphDeltas.size(), 6u);
        EXPECT_FLOAT_EQ(lod.morphDeltas.front().position[0], i == 2 ? 1.0f : 0.25f);
        EXPECT_FLOAT_EQ(lod.morphDeltas.back().position[2], -0.5f);
    }

    const auto published = ReadAllBytes(output);
    doc["meshes"][1]["extras"]["targetNames"] = {"Fold", "Jaw"};
    ASSERT_TRUE(writeSource());
    EXPECT_FALSE(CompileMorph(input, output, false));
    EXPECT_EQ(ReadAllBytes(output), published);

    // The v3 prefix up to the target count is a complete v2 body chain.
    const auto trailer =
        sizeof(uint32_t) + 2 * sizeof(anim::SkinMorphTarget) + 4 * 6 * sizeof(anim::MorphDelta);
    ASSERT_GT(published.size(), trailer + sizeof(anim::Lms2Header));
    auto bytes = published;
    const auto writeOutput = [&]() {
        std::ofstream file(output, std::ios::binary);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        return static_cast<bool>(file);
    };
    // Split the final vertex's weight while retaining its byte sum and valid slots.
    const auto lastWeights = bytes.size() - trailer - 3 * sizeof(uint32_t) - 4;
    bytes[lastWeights] = static_cast<char>(128);
    bytes[lastWeights + 1] = 127;
    ASSERT_TRUE(writeOutput());
    EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), mesh));
    bytes = published;
    bytes.resize(bytes.size() - trailer);
    ASSERT_TRUE(writeOutput());
    EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), mesh));
    EXPECT_EQ(mesh.morphTargets.size(), 2u);
    const uint32_t version = 2;
    std::memcpy(bytes.data() + 4, &version, sizeof(version));
    ASSERT_TRUE(writeOutput());
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    EXPECT_EQ(mesh.header.version, anim::kLms2LodVersion);
    EXPECT_EQ(mesh.lods.size(), 3u);
    EXPECT_TRUE(mesh.morphTargets.empty());
    EXPECT_TRUE(mesh.morphDeltas.empty());

    bytes = published;
    const float invalid = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(bytes.data() + bytes.size() - sizeof(invalid), &invalid, sizeof(invalid));
    ASSERT_TRUE(writeOutput());
    EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), mesh));
    EXPECT_EQ(mesh.header.version, 2u);
}

TEST(SkinnedMorph, ClipSamplesQuantizedWeightsAlongsideJoints) {
    namespace anim = luminumbra::animation;
    const TempDirectory temp;
    const auto output = temp.path() / "creature.lmesh";
    ASSERT_TRUE(CompileMorph(MorphFixture(), output));
    SkinnedMeshAsset mesh;
    AnimClipAsset asset;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "creature.Bite.lanim").string(), asset));
    ASSERT_EQ(asset.header.version, anim::kLanimMorphVersion);
    ASSERT_EQ(asset.tracks.size(), 2u);
    const auto skeleton = anim::BuildSkeleton(mesh);
    const auto defaults = std::to_array<uint8_t>({64, 191, 0, 0});
    EXPECT_EQ(anim::MakeBindPose(skeleton).morphWeights, defaults);
    for (int run = 0; run < 3; ++run) {
        auto clip = anim::BuildClip(asset);
        const auto sample = [&](float time) {
            return anim::SamplePose(skeleton, clip, time);
        };
        EXPECT_EQ(sample(0).morphWeights, std::to_array<uint8_t>({0, 255, 0, 0}));
        EXPECT_EQ(sample(0.25f).morphWeights, defaults);
        EXPECT_EQ(sample(0.5f).morphWeights, std::to_array<uint8_t>({128, 128, 0, 0}));
        EXPECT_EQ(sample(0.75f).morphWeights, std::to_array<uint8_t>({191, 64, 0, 0}));
        EXPECT_EQ(sample(1).morphWeights, std::to_array<uint8_t>({255, 0, 0, 0}));
        const auto middle = sample(0.5f);
        ASSERT_FALSE(middle.joints.empty());
        EXPECT_FLOAT_EQ(middle.joints.front().translation[1], 0.5f);
        entt::registry registry;
        auto& player = registry.emplace<anim::AnimationPlayerComponent>(registry.create());
        player.skeleton = &skeleton;
        player.clip = &clip;
        anim::SamplePosesOnTick(registry, 0.5);
        EXPECT_EQ(player.pose.morphWeights, middle.morphWeights);
        EXPECT_EQ(player.palette.size(), skeleton.joints.size() * 16);
        EXPECT_EQ(anim::BlendPoses(sample(0), sample(1), 0.5f).morphWeights, middle.morphWeights);
        auto neutral = middle;
        neutral.morphWeights = {};
        EXPECT_NE(anim::PoseChecksum(middle), anim::PoseChecksum(neutral));
        clip.tracks.back().interpolation = anim::AnimInterpolation::Step;
        EXPECT_EQ(sample(0.75f).morphWeights, sample(0).morphWeights);
        EXPECT_EQ(sample(1).morphWeights[0], 255);
        clip.tracks.back().jointNameHash ^= 1u;
        EXPECT_EQ(sample(1).morphWeights, defaults);
    }
}

TEST(SkinnedMorph, RefusalsPreservePublishedMeshAndClip) {
    const TempDirectory temp;
    const auto output = temp.path() / "creature.lmesh";
    const auto clipPath = temp.path() / "creature.Bite.lanim";
    ASSERT_TRUE(CompileMorph(MorphFixture(), output));
    const auto original = ReadAllBytes(output);
    const auto clip = ReadAllBytes(clipPath);
    const auto source = ReadAllBytes(MorphFixture());
    ASSERT_GT(source.size(), sizeof(float));
    const auto broken = temp.path() / "broken.glb";
    const auto write = [](const auto& path, const auto& bytes) {
        std::ofstream file(path, std::ios::binary);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        return static_cast<bool>(file);
    };
    // Equal-length substitutions retain the GLB chunk sizes and all binary offsets.
    const auto refuse = [&](std::string_view from, std::string_view to) {
        ASSERT_EQ(from.size(), to.size());
        std::string damaged(source.begin(), source.end());
        const auto offset = damaged.find(from);
        ASSERT_NE(offset, std::string::npos);
        damaged.replace(offset, from.size(), to);
        ASSERT_TRUE(write(broken, damaged));
        EXPECT_FALSE(CompileMorph(broken, output));
        EXPECT_EQ(ReadAllBytes(output), original);
        EXPECT_EQ(ReadAllBytes(clipPath), clip);
    };
    refuse("targetNames", "targetLabel");
    refuse(R"("Jaw")", R"("   ")");
    refuse(R"("skin":0)", R"("skin":1)");
    refuse(R"("node":2,"path":"weights")", R"("node":0,"path":"weights")");
    refuse("LINEAR", "BROKEN");
    refuse(R"("bufferView":7,"componentType":5126,"count":3)",
           R"("bufferView":7,"componentType":5126,"count":2)");
    for (const float invalid : {-0.1f, 2.0f, std::numeric_limits<float>::quiet_NaN()}) {
        auto bytes = source;
        std::memcpy(bytes.data() + bytes.size() - sizeof(float), &invalid, sizeof(float));
        ASSERT_TRUE(write(broken, bytes));
        EXPECT_FALSE(CompileMorph(broken, output));
        EXPECT_EQ(ReadAllBytes(output), original);
        EXPECT_EQ(ReadAllBytes(clipPath), clip);
    }
    SkinnedMeshAsset mesh;
    AnimClipAsset asset;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset(clipPath.string(), asset));
    auto bytes = original;
    const uint32_t excess = luminumbra::animation::kMaxSkinMorphs + 1;
    const auto targetOffset =
        sizeof(luminumbra::animation::Lms2Header) +
        mesh.vertices.size() * sizeof(SkinnedVertexData) + mesh.indices.size() * sizeof(uint32_t) +
        mesh.joints.size() * sizeof(luminumbra::animation::Lms2Joint) + 2 * sizeof(uint32_t);
    ASSERT_GE(bytes.size(), targetOffset + sizeof(excess));
    std::memcpy(bytes.data() + targetOffset, &excess, sizeof(excess));
    ASSERT_TRUE(write(output, bytes));
    EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), mesh));
    bytes = original;
    bytes.pop_back();
    ASSERT_TRUE(write(output, bytes));
    EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), mesh));
    EXPECT_EQ(mesh.morphDeltas.size(), 6u);
    bytes = clip;
    const float invalid = 2.0f;
    std::memcpy(bytes.data() + bytes.size() - sizeof(float), &invalid, sizeof(float));
    ASSERT_TRUE(write(clipPath, bytes));
    EXPECT_FALSE(LoadAnimClipAsset(clipPath.string(), asset));
    EXPECT_EQ(asset.tracks.size(), 2u);
}

TEST(SkeletalAssetRoundTrip, RiggedGltfImportsToLms2AndLanimWithFieldEquality) {
    TempDirectory temp;
    const std::filesystem::path input = temp.path() / "rigged_triangle.gltf";
    const std::filesystem::path output = temp.path() / "rigged_triangle.lmesh";
    const std::filesystem::path animOutput = temp.path() / "rigged_triangle.wiggle.lanim";
    WriteRiggedTriangleGltf(input);

    process_gltf(input.string(), output.string());

    ASSERT_TRUE(std::filesystem::exists(output));
    ASSERT_TRUE(std::filesystem::exists(animOutput));

    // --- LMS2 mesh + skeleton ---
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    EXPECT_EQ(mesh.header.magic, kLms2Magic);
    EXPECT_EQ(mesh.header.version, 1u);
    EXPECT_EQ(mesh.header.vertexCount, 3u);
    EXPECT_EQ(mesh.header.indexCount, 3u);
    ASSERT_EQ(mesh.header.jointCount, 2u);
    EXPECT_NEAR(mesh.header.boundingSphere[0], 0.5f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[1], 0.5f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[2], 0.0f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[3], std::sqrt(0.5f), 0.0001f);

    const auto& spine = mesh.joints[0];
    EXPECT_EQ(spine.nameHash, HashJointName("spine"));
    EXPECT_EQ(spine.parentIndex, -1);
    EXPECT_FLOAT_EQ(spine.inverseBind[0], 1.0f);
    EXPECT_FLOAT_EQ(spine.inverseBind[13], 0.0f);
    EXPECT_FLOAT_EQ(spine.localTranslation[1], 0.0f);
    EXPECT_FLOAT_EQ(spine.localRotation[3], 1.0f);
    EXPECT_FLOAT_EQ(spine.localScale[0], 1.0f);

    const auto& head = mesh.joints[1];
    EXPECT_EQ(head.nameHash, HashJointName("head"));
    EXPECT_EQ(head.parentIndex, 0);
    EXPECT_FLOAT_EQ(head.inverseBind[13], -1.0f);
    EXPECT_FLOAT_EQ(head.localTranslation[0], 0.0f);
    EXPECT_FLOAT_EQ(head.localTranslation[1], 1.0f);
    EXPECT_FLOAT_EQ(head.localTranslation[2], 0.0f);

    // --- Vertices with skinning attributes preserved through the remap ---
    const SkinnedVertexData* v0 = FindVertexByPosition(mesh, 0.0f, 0.0f, 0.0f);
    const SkinnedVertexData* v1 = FindVertexByPosition(mesh, 1.0f, 0.0f, 0.0f);
    const SkinnedVertexData* v2 = FindVertexByPosition(mesh, 0.0f, 1.0f, 0.0f);
    ASSERT_NE(v0, nullptr);
    ASSERT_NE(v1, nullptr);
    ASSERT_NE(v2, nullptr);

    EXPECT_EQ(v0->joints[0], 0);
    EXPECT_EQ(v0->weights[0], 255);
    EXPECT_EQ(v0->weights[1], 0);
    EXPECT_EQ(static_cast<int>(v0->weights[0]) + v0->weights[1] + v0->weights[2] + v0->weights[3],
              255);

    EXPECT_EQ(v1->joints[0], 0);
    EXPECT_EQ(v1->joints[1], 1);
    // 0.5/0.5 quantizes deterministically (largest remainder, lower lane wins
    // ties) to 128/127, summing to exactly 255.
    EXPECT_EQ(v1->weights[0], 128);
    EXPECT_EQ(v1->weights[1], 127);
    EXPECT_EQ(static_cast<int>(v1->weights[0]) + v1->weights[1] + v1->weights[2] + v1->weights[3],
              255);

    EXPECT_EQ(v2->joints[0], 1);
    EXPECT_EQ(v2->weights[0], 255);

    for (uint32_t index : mesh.indices) {
        EXPECT_LT(index, mesh.header.vertexCount);
    }

    // ---.lanim sibling keyed by joint-name-hash ---
    AnimClipAsset clip;
    ASSERT_TRUE(LoadAnimClipAsset(animOutput.string(), clip));
    EXPECT_EQ(clip.header.magic, kLanimMagic);
    EXPECT_EQ(clip.header.version, 2u);
    EXPECT_EQ(clip.header.trackCount, 2u);
    EXPECT_FLOAT_EQ(clip.header.duration, 1.0f);

    const AnimTrack* rotation = FindTrack(clip, HashJointName("head"), AnimTargetType::Rotation);
    ASSERT_NE(rotation, nullptr);
    EXPECT_EQ(rotation->header.keyCount, 2u);
    EXPECT_EQ(rotation->header.componentCount, 4u);
    ASSERT_EQ(rotation->times.size(), kAnimTimes.size());
    ASSERT_EQ(rotation->values.size(), kHeadRotationKeys.size());
    EXPECT_EQ(
        std::memcmp(rotation->times.data(), kAnimTimes.data(), kAnimTimes.size() * sizeof(float)),
        0);
    EXPECT_EQ(std::memcmp(rotation->values.data(),
                          kHeadRotationKeys.data(),
                          kHeadRotationKeys.size() * sizeof(float)),
              0);

    const AnimTrack* translation =
        FindTrack(clip, HashJointName("spine"), AnimTargetType::Translation);
    ASSERT_NE(translation, nullptr);
    EXPECT_EQ(translation->header.keyCount, 2u);
    EXPECT_EQ(translation->header.componentCount, 3u);
    ASSERT_EQ(translation->values.size(), kSpineTranslationKeys.size());
    EXPECT_EQ(std::memcmp(
                  translation->times.data(), kAnimTimes.data(), kAnimTimes.size() * sizeof(float)),
              0);
    EXPECT_EQ(std::memcmp(translation->values.data(),
                          kSpineTranslationKeys.data(),
                          kSpineTranslationKeys.size() * sizeof(float)),
              0);
}

TEST(SkeletalAssetRoundTrip, ReimportIsBitwiseDeterministic) {
    TempDirectory temp;
    const std::filesystem::path input = temp.path() / "rigged_triangle.gltf";
    WriteRiggedTriangleGltf(input);

    const std::filesystem::path outputA = temp.path() / "run_a.lmesh";
    const std::filesystem::path outputB = temp.path() / "run_b.lmesh";
    process_gltf(input.string(), outputA.string());
    process_gltf(input.string(), outputB.string());

    const auto meshA = ReadAllBytes(outputA);
    const auto meshB = ReadAllBytes(outputB);
    ASSERT_FALSE(meshA.empty());
    EXPECT_EQ(meshA, meshB);

    const auto animA = ReadAllBytes(temp.path() / "run_a.wiggle.lanim");
    const auto animB = ReadAllBytes(temp.path() / "run_b.wiggle.lanim");
    ASSERT_FALSE(animA.empty());
    EXPECT_EQ(animA, animB);
}

namespace {

bool ChangeRig(const std::filesystem::path& path, const std::string& from, const std::string& to) {
    auto bytes = ReadAllBytes(path);
    std::string text(bytes.begin(), bytes.end());
    const auto at = text.find(from);
    if (at == std::string::npos)
        return false;
    text.replace(at, from.size(), to);
    std::ofstream output(path);
    output << text;
    return static_cast<bool>(output);
}

std::vector<float> BindPalette(const SkinnedMeshAsset& mesh) {
    const auto skeleton = luminumbra::animation::BuildSkeleton(mesh);
    std::vector<float> palette;
    luminumbra::animation::ComputeJointPalette(
        skeleton, luminumbra::animation::MakeBindPose(skeleton), palette);
    return palette;
}

} // namespace

// Packages install the committed files, so they must be what the tracked glTF compiles to.
TEST(SkeletalAssetRoundTrip, CommittedWildlifeModelsMatchTheirSource) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    // Read the table as plain JSON: this tool test does not link the client.
    std::ifstream table(root / "data/common/creatures/presentation.json");
    const auto models = nlohmann::json::parse(table).at("models");
    ASSERT_FALSE(models.empty());
    for (const auto& model : models) {
        const TempDirectory temp;
        const std::filesystem::path mesh = model.at("mesh").get<std::string>();
        auto source = root / mesh;
        source.replace_extension(".glb");
        auto text_source = source;
        text_source.replace_extension(".gltf");
        SCOPED_TRACE(source.string());
        ASSERT_NE(std::filesystem::exists(source), std::filesystem::exists(text_source))
            << "a model needs exactly one source, .glb or .gltf";
        if (!std::filesystem::exists(source))
            source = text_source;
        ASSERT_TRUE(
            process_gltf_checked(source.string(), (temp.path() / mesh.filename()).string()));
        for (const char* key : {"mesh", "idle_clip", "walk_clip"}) {
            const std::filesystem::path committed = model.at(key).get<std::string>();
            const auto bytes = ReadAllBytes(root / committed);
            ASSERT_FALSE(bytes.empty()) << committed;
            EXPECT_EQ(bytes, ReadAllBytes(temp.path() / committed.filename()))
                << committed << " is stale: recompile it with asset_processor";
        }
    }
}

TEST(SkeletalSceneImport, NormalizesJointOrderAndRemapsInfluencesAndInverseBinds) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    const auto expected = ReadAllBytes(output);
    WriteRiggedTriangleGltf(source, true);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    EXPECT_EQ(ReadAllBytes(output), expected);
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    const auto palette = BindPalette(mesh);
    for (size_t i = 0; i < palette.size(); ++i)
        EXPECT_NEAR(palette[i], (i % 16) % 5 == 0 ? 1.0f : 0.0f, 1e-6f);
}

TEST(SkeletalSceneImport, MatrixBindMatchesEquivalentTrs) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    const auto expected = ReadAllBytes(output);
    ASSERT_TRUE(ChangeRig(source,
                          R"("translation": [0.0, 1.0, 0.0])",
                          R"("matrix": [1,0,0,0,0,1,0,0,0,0,1,0,0,1,0,1])"));
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    EXPECT_EQ(ReadAllBytes(output), expected);
}

TEST(SkeletalSceneImport, RetainsNonJointAncestorsAndTheirAnimation) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(ChangeRig(
        source,
        R"({"name": "body", "mesh": 0, "skin": 0})",
        R"({"name": "body", "mesh": 0, "skin": 0}, {"name": "armature", "translation": [2,0,0], "children": [0]})"));
    ASSERT_TRUE(ChangeRig(source, R"("nodes": [0, 2])", R"("nodes": [3, 2])"));
    ASSERT_TRUE(ChangeRig(
        source, R"("node": 0, "path": "translation")", R"("node": 3, "path": "translation")"));
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_EQ(mesh.joints.size(), 3u);
    EXPECT_EQ(mesh.joints[0].nameHash, HashJointName("armature"));
    EXPECT_EQ(mesh.joints[1].parentIndex, 0);
    EXPECT_EQ(mesh.joints[2].parentIndex, 1);
    const auto palette = BindPalette(mesh);
    EXPECT_FLOAT_EQ(palette[16 + 12], 2.0f);
    EXPECT_FLOAT_EQ(palette[32 + 12], 2.0f);
    AnimClipAsset clip;
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
    const auto skeleton = luminumbra::animation::BuildSkeleton(mesh);
    const auto pose =
        luminumbra::animation::SamplePose(skeleton, luminumbra::animation::BuildClip(clip), 0.5f);
    EXPECT_FLOAT_EQ(pose.joints[0].translation[1], 0.125f);
}

TEST(SkeletalSceneImport, UsesSkinReferencedBySceneMesh) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    const auto expected = ReadAllBytes(output);
    ASSERT_TRUE(ChangeRig(source, R"("skins": [)", R"("skins": [{"joints": [1]}, )"));
    ASSERT_TRUE(ChangeRig(source, R"("skin": 0)", R"("skin": 1)"));
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    EXPECT_EQ(ReadAllBytes(output), expected);
}

TEST(SkeletalSceneImport, InvalidRigPreservesExistingMesh) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    const std::vector<std::pair<std::string, std::string>> changes = {
        {R"("name": "head")", R"("name": "spine")"},
        {R"("JOINTS_0": 3)", R"("JOINTS_0": 3, "JOINTS_1": 3, "WEIGHTS_1": 4)"},
        {R"("translation": [0.0, 1.0, 0.0])", R"("matrix": [1,0,0,0,1,1,0,0,0,0,1,0,0,1,0,1])"},
        {R"("NORMAL": 1, )", ""},
        {R"("count": 2, "type": "MAT4")", R"("count": 1, "type": "MAT4")"},
        {R"("joints": [0, 1])", R"("joints": [0, 0])"},
    };
    for (const auto& [from, to] : changes) {
        SCOPED_TRACE(to);
        WriteRiggedTriangleGltf(source);
        ASSERT_TRUE(ChangeRig(source, from, to));
        {
            std::ofstream previous(output);
            previous << "previous-mesh";
        }
        EXPECT_FALSE(process_gltf_checked(source.string(), output.string()));
        const auto bytes = ReadAllBytes(output);
        EXPECT_EQ(std::string(bytes.begin(), bytes.end()), "previous-mesh");
    }
}

TEST(AnimationImport, StepHoldsUntilExactNextKey) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source, false, "STEP");
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    SkinnedMeshAsset mesh;
    AnimClipAsset clip;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
    ASSERT_EQ(clip.header.version, 2u);
    ASSERT_FALSE(clip.tracks.empty());
    for (const auto& track : clip.tracks)
        EXPECT_EQ(track.interpolation, luminumbra::animation::AnimInterpolation::Step);
    const auto skeleton = luminumbra::animation::BuildSkeleton(mesh);
    const auto runtime = luminumbra::animation::BuildClip(clip);
    EXPECT_FLOAT_EQ(
        luminumbra::animation::SamplePose(skeleton, runtime, 0.75f).joints[0].translation[1], 0);
    EXPECT_FLOAT_EQ(
        luminumbra::animation::SamplePose(skeleton, runtime, 1.0f).joints[0].translation[1], 0.25f);
}

TEST(AnimationImport, CubicSplineUsesValuesTangentsAndIntervalLength) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source, false, "CUBICSPLINE");
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    SkinnedMeshAsset mesh;
    AnimClipAsset clip;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
    ASSERT_EQ(clip.header.version, 2u);
    ASSERT_FALSE(clip.tracks.empty());
    for (const auto& track : clip.tracks)
        EXPECT_EQ(track.interpolation, luminumbra::animation::AnimInterpolation::CubicSpline);
    const auto skeleton = luminumbra::animation::BuildSkeleton(mesh);
    const auto runtime = luminumbra::animation::BuildClip(clip);
    const auto middle = luminumbra::animation::SamplePose(skeleton, runtime, 1.0f);
    EXPECT_FLOAT_EQ(middle.joints[0].translation[1], 0.375f);
    EXPECT_NEAR(middle.joints[1].rotation[2], 0.38268343f, 1e-6f);
    EXPECT_NEAR(middle.joints[1].rotation[3], 0.92387953f, 1e-6f);
    EXPECT_FLOAT_EQ(luminumbra::animation::SamplePose(skeleton, runtime, 0).joints[1].rotation[3],
                    1);
    EXPECT_FLOAT_EQ(
        luminumbra::animation::SamplePose(skeleton, runtime, 2).joints[0].translation[1], 0.25f);
}

TEST(AnimationImport, LinearRotationFollowsSphericalInterpolation) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    SkinnedMeshAsset mesh;
    AnimClipAsset clip;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
    ASSERT_EQ(clip.header.version, 2u);
    ASSERT_FALSE(clip.tracks.empty());
    for (const auto& track : clip.tracks)
        EXPECT_EQ(track.interpolation, luminumbra::animation::AnimInterpolation::Linear);
    const auto pose = luminumbra::animation::SamplePose(
        luminumbra::animation::BuildSkeleton(mesh), luminumbra::animation::BuildClip(clip), 0.25f);
    EXPECT_NEAR(pose.joints[1].rotation[2], 0.19509032f, 1e-4f);
    EXPECT_NEAR(pose.joints[1].rotation[3], 0.98078528f, 1e-4f);
}

TEST(AnimationImport, InvalidClipPreservesExistingMeshAndClips) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    const auto animation = temp.path() / "rig.wiggle.lanim";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    const auto originalMesh = ReadAllBytes(output);
    const auto originalClip = ReadAllBytes(animation);
    const std::vector<std::pair<std::string, std::string>> changes = {
        {R"("interpolation": "LINEAR")", R"("interpolation": "UNKNOWN")"},
        {R"("name": "wiggle")", R"("name": "../escape")"},
        {R"("node": 0, "path": "translation")", R"("node": 2, "path": "translation")"},
        {R"("input": 7, "output": 8)", R"("input": 7, "output": 9)"},
    };
    for (const auto& [from, to] : changes) {
        SCOPED_TRACE(to);
        WriteRiggedTriangleGltf(source);
        ASSERT_TRUE(ChangeRig(source, from, to));
        EXPECT_FALSE(process_gltf_checked(source.string(), output.string()));
        EXPECT_EQ(ReadAllBytes(output), originalMesh);
        EXPECT_EQ(ReadAllBytes(animation), originalClip);
    }
}

TEST(SkeletalSceneImport, LoaderRejectsMalformedMeshWithoutReplacingAsset) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
    const auto valid = ReadAllBytes(output);
    const std::vector<std::pair<size_t, uint32_t>> changes = {
        {8, UINT32_MAX},
        {16, 300},
        {36 + 32, 255},
        {36 + 36, 0},
        {36 + 120, 99},
        {36 + 120 + 12 + 4, 1},
        {36 + 120 + 12 + 8 + 12, 1},
        {36 + 120 + 12 + 8, 0},                // Singular inverse bind.
        {36 + 120 + 12 + 112 + 4, UINT32_MAX}, // Second root.
    };
    for (const auto& [offset, value] : changes) {
        SCOPED_TRACE(offset);
        auto bytes = valid;
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
        {
            std::ofstream file(output, std::ios::binary);
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        SkinnedMeshAsset asset;
        asset.header.vertexCount = 42;
        EXPECT_FALSE(LoadSkinnedMeshAsset(output.string(), asset));
        EXPECT_EQ(asset.header.vertexCount, 42u);
    }
}

TEST(SkeletalSceneImport, DecomposesRotatedScaledAndMirroredMatrixBinds) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    for (const int scale : {2, -2}) {
        SCOPED_TRACE(scale);
        WriteRiggedTriangleGltf(source);
        ASSERT_TRUE(ChangeRig(source,
                              R"({"name": "spine", "children": [1]})",
                              R"({"name": "spine", "children": [1], "matrix": [0,)" +
                                  std::to_string(scale) + R"(,0,0,-3,0,0,0,0,0,4,0,5,6,7,1]})"));
        ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
        const auto palette = BindPalette(mesh);
        const float expected[16] = {
            0, static_cast<float>(scale), 0, 0, -3, 0, 0, 0, 0, 0, 4, 0, 5, 6, 7, 1};
        for (size_t i = 0; i < palette.size(); ++i)
            EXPECT_NEAR(palette[i], expected[i % 16], 2e-6f);
        EXPECT_NEAR(mesh.header.boundingSphere[0], 3.5f, 2e-6f);
        EXPECT_NEAR(mesh.header.boundingSphere[1], 6.0f + static_cast<float>(scale) / 2.0f, 2e-6f);
    }
}

TEST(SkeletalSceneImport, RefusesMultipleActiveSkinsBeforeOutput) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteRiggedTriangleGltf(source);
    ASSERT_TRUE(ChangeRig(source, R"("skins": [)", R"("skins": [{"joints": [0,1]}, )"));
    ASSERT_TRUE(ChangeRig(
        source,
        R"({"name": "body", "mesh": 0, "skin": 0})",
        R"({"name": "body", "mesh": 0, "skin": 0}, {"name": "second", "mesh": 0, "skin": 1})"));
    ASSERT_TRUE(ChangeRig(source, R"("nodes": [0, 2])", R"("nodes": [0,2,3])"));
    EXPECT_FALSE(process_gltf_checked(source.string(), output.string()));
    EXPECT_FALSE(std::filesystem::exists(output));
}

TEST(SkinImportQualification, ImportedPoseChecksumsAndMalformedRigRefusal) {
    using namespace luminumbra::animation;
    struct Case {
        const char* mode;
        AnimInterpolation interpolation;
        float duration;
        std::array<float, 7> translations;
        uint64_t checksum;
    };
    const std::array<Case, 3> cases = {{
        {"STEP", AnimInterpolation::Step, 1, {0, 0, 0, 0, 0, 0.25f, 0.25f}, 420054656908606632ull},
        {"LINEAR",
         AnimInterpolation::Linear,
         1,
         {0, 0, 0.0625f, 0.125f, 0.1875f, 0.25f, 0.25f},
         549896588770089375ull},
        {"CUBICSPLINE",
         AnimInterpolation::CubicSpline,
         2,
         {0, 0, 0.3203125f, 0.375f, 0.3046875f, 0.25f, 0.25f},
         9290243922556326714ull},
    }};
    constexpr std::array<float, 7> phases = {-1, 0, 0.25f, 0.5f, 0.75f, 1, 2};
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.mode);
        const TempDirectory temp;
        const auto source = temp.path() / "rig.gltf";
        const auto output = temp.path() / "rig.lmesh";
        const auto animation = temp.path() / "rig.wiggle.lanim";
        std::vector<char> expectedMesh;
        std::vector<char> expectedClip;
        for (const bool childFirst : {false, true}) {
            SCOPED_TRACE(childFirst);
            WriteRiggedTriangleGltf(source, childFirst, sample.mode);
            // Isolate exact dyadic translation samples; quaternion accuracy and
            // its fixed-key checksum have separate runtime coverage.
            ASSERT_TRUE(ChangeRig(
                source, R"({"sampler": 0, "target": {"node": 1, "path": "rotation"}},)", ""));
            ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
            if (!childFirst) {
                expectedMesh = ReadAllBytes(output);
                expectedClip = ReadAllBytes(animation);
            }
            ASSERT_FALSE(expectedMesh.empty());
            ASSERT_FALSE(expectedClip.empty());
            EXPECT_EQ(ReadAllBytes(output), expectedMesh);
            EXPECT_EQ(ReadAllBytes(animation), expectedClip);
            SkinnedMeshAsset mesh;
            AnimClipAsset clip;
            ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
            ASSERT_TRUE(LoadAnimClipAsset(animation.string(), clip));
            ASSERT_EQ(mesh.joints.size(), 2u);
            ASSERT_EQ(clip.tracks.size(), 1u);
            EXPECT_EQ(clip.header.version, 2u);
            EXPECT_EQ(clip.tracks[0].interpolation, sample.interpolation);
            EXPECT_FLOAT_EQ(clip.header.duration, sample.duration);
            const auto skeleton = BuildSkeleton(mesh);
            const auto runtime = BuildClip(clip);
            uint64_t checksum = 14695981039346656037ull;
            for (size_t i = 0; i < phases.size(); ++i) {
                const auto pose = SamplePose(skeleton, runtime, phases[i] * sample.duration);
                Pose expected;
                expected.joints.resize(2);
                expected.joints[0].translation[1] = sample.translations[i];
                expected.joints[1].translation[1] = 1;
                EXPECT_EQ(PoseChecksum(pose), PoseChecksum(expected));
                checksum = PoseChecksum(pose, checksum);
            }
            EXPECT_EQ(checksum, sample.checksum);
            ASSERT_TRUE(ChangeRig(source,
                                  R"("bufferView": 6, "componentType": 5126)",
                                  R"("bufferView": 6, "componentType": 5126, "normalized": true)"));
            const auto freshOutput = temp.path() / "refused.lmesh";
            const auto freshClip = temp.path() / "refused.wiggle.lanim";
            EXPECT_FALSE(process_gltf_checked(source.string(), freshOutput.string()));
            EXPECT_FALSE(std::filesystem::exists(freshOutput));
            EXPECT_FALSE(std::filesystem::exists(freshClip));
            EXPECT_FALSE(process_gltf_checked(source.string(), output.string()));
            EXPECT_EQ(ReadAllBytes(output), expectedMesh);
            EXPECT_EQ(ReadAllBytes(animation), expectedClip);
            ASSERT_TRUE(ChangeRig(source, R"("normalized": true)", R"("normalized": false)"));
            ASSERT_TRUE(process_gltf_checked(source.string(), output.string()));
            EXPECT_EQ(ReadAllBytes(output), expectedMesh);
            EXPECT_EQ(ReadAllBytes(animation), expectedClip);
        }
    }
}

// ---------------------------------------------------------------------------
// Skin and animation import qualification (#144).
//
// The fixtures below are written from scratch (not by the importer) and every
// expectation is derived by an oracle that shares no code with the importer or
// the runtime: exact-integer largest-remainder quantization for weights and a
// double-precision glTF reference for sampled poses.
// ---------------------------------------------------------------------------
namespace {

constexpr float kQuietNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInfinity = std::numeric_limits<float>::infinity();

template<typename T>
std::vector<unsigned char> RawBytes(const std::vector<T>& values) {
    std::vector<unsigned char> bytes(values.size() * sizeof(T));
    if (!bytes.empty())
        std::memcpy(bytes.data(), values.data(), bytes.size());
    return bytes;
}

std::vector<float> InverseBindFor(size_t count, float headY = -1.0f) {
    std::vector<float> matrices(count * 16, 0.0f);
    for (size_t i = 0; i < count; ++i)
        matrices[i * 16] = matrices[i * 16 + 5] = matrices[i * 16 + 10] = matrices[i * 16 + 15] = 1;
    if (count > 1)
        matrices[16 + 13] = headY;
    return matrices;
}

// A skinned triangle on a spine -> head rig. Every binary blob and the node,
// skin and attribute JSON can be replaced to author a specific malformed rig.
struct SkinRig {
    std::vector<unsigned char> joints = {0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0};
    int jointComponent = 5121;
    bool jointsNormalized = false;
    std::vector<unsigned char> weights = RawBytes(
        std::vector<float>{1.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f});
    int weightComponent = 5126;
    bool weightsNormalized = false;
    std::vector<uint8_t> extraJoints;
    std::vector<float> extraWeights;
    std::vector<float> inverseBind = InverseBindFor(2);
    std::vector<float> times = {0.0f, 1.0f};
    std::vector<float> rotation = kHeadRotationKeys;
    std::vector<float> translation = kSpineTranslationKeys;
    std::string interpolation = "LINEAR";
    std::string nodes =
        R"([{"name": "spine", "children": [1]},
            {"name": "head", "translation": [0.0, 1.0, 0.0]},
            {"name": "body", "mesh": 0, "skin": 0}])";
    std::string skinJoints = "[0, 1]";
    std::string sceneNodes = "[0, 2]";
};

void WriteSkinRig(const std::filesystem::path& path, const SkinRig& rig) {
    const std::vector<float> positions = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const std::vector<float> normals = {0, 0, 1, 0, 0, 1, 0, 0, 1};
    const std::vector<float> uvs = {0, 0, 1, 0, 0, 1};
    const std::vector<uint16_t> indices = {0, 1, 2};
    std::vector<unsigned char> buffer;
    const std::array<BufferView, 10> views = {
        AppendValues(buffer, positions),
        AppendValues(buffer, normals),
        AppendValues(buffer, uvs),
        AppendValues(buffer, rig.joints),
        AppendValues(buffer, rig.weights),
        AppendValues(buffer, indices),
        AppendValues(buffer, rig.inverseBind),
        AppendValues(buffer, rig.times),
        AppendValues(buffer, rig.rotation),
        AppendValues(buffer, rig.translation),
    };
    std::array<BufferView, 2> extraViews{};
    if (!rig.extraJoints.empty())
        extraViews = {AppendValues(buffer, rig.extraJoints),
                      AppendValues(buffer, rig.extraWeights)};
    std::ostringstream gltf;
    gltf << R"({"asset": {"version": "2.0"},
  "buffers": [{"byteLength": )"
         << buffer.size() << R"(, "uri": "data:application/octet-stream;base64,)"
         << Base64Encode(buffer) << R"("}],
  "bufferViews": [)";
    const auto writeView = [&](const BufferView& view) {
        gltf << (view.offset ? ", " : "") << R"({"buffer": 0, "byteOffset": )" << view.offset
             << R"(, "byteLength": )" << view.length << "}";
    };
    for (const auto& view : views)
        writeView(view);
    if (!rig.extraJoints.empty())
        for (const auto& view : extraViews)
            writeView(view);
    gltf << R"(],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 3, "componentType": )"
         << rig.jointComponent << R"(, "count": 3, "type": "VEC4", "normalized": )"
         << (rig.jointsNormalized ? "true" : "false") << R"(},
    {"bufferView": 4, "componentType": )"
         << rig.weightComponent << R"(, "count": 3, "type": "VEC4", "normalized": )"
         << (rig.weightsNormalized ? "true" : "false") << R"(},
    {"bufferView": 5, "componentType": 5123, "count": 3, "type": "SCALAR"},
    {"bufferView": 6, "componentType": 5126, "count": )"
         << rig.inverseBind.size() / 16 << R"(, "type": "MAT4"},
    {"bufferView": 7, "componentType": 5126, "count": )"
         << rig.times.size() << R"(, "type": "SCALAR"},
    {"bufferView": 8, "componentType": 5126, "count": )"
         << rig.rotation.size() / 4 << R"(, "type": "VEC4"},
    {"bufferView": 9, "componentType": 5126, "count": )"
         << rig.translation.size() / 3 << R"(, "type": "VEC3"})";
    if (!rig.extraJoints.empty())
        gltf << R"(,
    {"bufferView": 10, "componentType": 5121, "count": 3, "type": "VEC4"},
    {"bufferView": 11, "componentType": 5126, "count": 3, "type": "VEC4"})";
    gltf << R"(
  ],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2, )";
    if (!rig.extraJoints.empty())
        gltf << R"("WEIGHTS_1": 11, "JOINTS_1": 10, )";
    gltf << R"("JOINTS_0": 3, "WEIGHTS_0": 4}, "indices": 5}]}],
  "skins": [{"joints": )"
         << rig.skinJoints << R"(, "inverseBindMatrices": 6}],
  "animations": [{
    "name": "wiggle",
    "samplers": [
      {"input": 7, "output": 8, "interpolation": ")"
         << rig.interpolation << R"("},
      {"input": 7, "output": 9, "interpolation": ")"
         << rig.interpolation << R"("}
    ],
    "channels": [
      {"sampler": 0, "target": {"node": 1, "path": "rotation"}},
      {"sampler": 1, "target": {"node": 0, "path": "translation"}}
    ]
  }],
  "nodes": )"
         << rig.nodes << R"(,
  "scenes": [{"nodes": )"
         << rig.sceneNodes << R"(}],
  "scene": 0
})";
    std::ofstream out(path);
    out << gltf.str();
}

std::vector<std::string> DirectoryEntries(const std::filesystem::path& directory) {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
        names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

struct ImportRun {
    bool ok = false;
    std::string errors;
};

ImportRun RunImport(const std::filesystem::path& source, const std::filesystem::path& output) {
    ImportRun run;
    testing::internal::CaptureStderr();
    run.ok = process_gltf_checked(source.string(), output.string());
    run.errors = testing::internal::GetCapturedStderr();
    return run;
}

// An unsupported rig must be refused with the named rule before any output (the
// mesh or a sibling clip) is created.
void ExpectRefusedBeforeOutput(const SkinRig& rig, const char* rule) {
    SCOPED_TRACE(rule);
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    WriteSkinRig(source, rig);
    const auto run = RunImport(source, temp.path() / "rig.lmesh");
    EXPECT_FALSE(run.ok);
    if (rule[0] != '\0') {
        EXPECT_NE(run.errors.find(std::string("Error [") + rule + "]"), std::string::npos)
            << run.errors;
    }
    EXPECT_EQ(DirectoryEntries(temp.path()), std::vector<std::string>{"rig.gltf"});
}

// Exact-integer largest-remainder quantization of non-negative integer weights
// to a sum of 255: every lane takes its floored share, then the units still
// missing go to the lanes with the largest remainders, lower lane first on ties.
std::array<int, 4> OracleQuantize(const std::array<uint64_t, 4>& weights) {
    const uint64_t total = weights[0] + weights[1] + weights[2] + weights[3];
    std::array<int, 4> result{};
    std::array<uint64_t, 4> remainder{};
    std::array<size_t, 4> order{0, 1, 2, 3};
    int missing = 255;
    for (size_t lane = 0; lane < 4; ++lane) {
        result[lane] = static_cast<int>(weights[lane] * 255 / total);
        remainder[lane] = weights[lane] * 255 % total;
        missing -= result[lane];
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t left, size_t right) {
        return remainder[left] > remainder[right];
    });
    for (int unit = 0; unit < missing; ++unit)
        ++result[order[static_cast<size_t>(unit)]];
    return result;
}

// A chain of `joints` joint nodes (optionally under a non-joint armature
// ancestor) with identity inverse binds; vertices may reference every joint.
SkinRig ChainRig(size_t joints, bool armature = false) {
    SkinRig rig;
    const size_t first = armature ? 1 : 0;
    std::ostringstream nodes, skin;
    nodes << "[";
    if (armature)
        nodes << R"({"name": "armature", "children": [1]},)";
    skin << "[";
    for (size_t i = 0; i < joints; ++i) {
        nodes << R"({"name": "j)" << i << '"';
        if (i + 1 < joints)
            nodes << R"(, "children": [)" << first + i + 1 << "]";
        nodes << "},";
        skin << (i ? ", " : "") << first + i;
    }
    nodes << R"({"name": "body", "mesh": 0, "skin": 0}])";
    skin << "]";
    rig.nodes = nodes.str();
    rig.skinJoints = skin.str();
    rig.sceneNodes = "[0, " + std::to_string(first + joints) + "]";
    rig.inverseBind = InverseBindFor(joints, 0);
    return rig;
}

// A cubic-spline clip with distinct, nonzero in and out tangents on both keys.
SkinRig CubicRig() {
    SkinRig rig;
    rig.interpolation = "CUBICSPLINE";
    rig.times = {0.0f, 2.0f};
    rig.rotation = {0, 0, 0,     0, 0, 0, 0,          1,          0, 0, 0.13f, 0,
                    0, 0, 0.21f, 0, 0, 0, 0.7071068f, 0.7071068f, 0, 0, 0,     0};
    rig.translation = {
        0, 0, 0, 0, 0, 0, 0.43f, 0.231f, 0, 0, 0.47f, -0.29f, 0.113f, 0.271f, 0.531f, 0.77f, 0, 0};
    return rig;
}

using Quat = std::array<double, 4>;    // x, y, z, w
using Matrix = std::array<double, 16>; // Column-major.

Matrix MultiplyMatrices(const Matrix& a, const Matrix& b) {
    Matrix result{};
    for (size_t col = 0; col < 4; ++col) {
        for (size_t row = 0; row < 4; ++row) {
            for (size_t k = 0; k < 4; ++k)
                result[col * 4 + row] += a[k * 4 + row] * b[col * 4 + k];
        }
    }
    return result;
}

Matrix TranslationRotation(const std::array<double, 3>& t, const Quat& q) {
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    const double x = q[0] / n, y = q[1] / n, z = q[2] / n, w = q[3] / n;
    return {1 - 2 * (y * y + z * z),
            2 * (x * y + z * w),
            2 * (x * z - y * w),
            0,
            2 * (x * y - z * w),
            1 - 2 * (x * x + z * z),
            2 * (y * z + x * w),
            0,
            2 * (x * z + y * w),
            2 * (y * z - x * w),
            1 - 2 * (x * x + y * y),
            0,
            t[0],
            t[1],
            t[2],
            1};
}

// The glTF reference interpolation of one channel at time `at`, in double
// precision. `stride` is the number of components per key.
std::vector<double> OracleSample(const std::string& mode,
                                 const std::vector<float>& times,
                                 const std::vector<float>& values,
                                 size_t stride,
                                 bool rotation,
                                 double at) {
    const bool cubic = mode == "CUBICSPLINE";
    const size_t width = cubic ? stride * 3 : stride;
    const auto value = [&](size_t key, size_t part) {
        std::vector<double> out(stride);
        for (size_t c = 0; c < stride; ++c)
            out[c] = values[key * width + (cubic ? part * stride : 0) + c];
        return out;
    };
    at = std::min(std::max(at, static_cast<double>(times.front())),
                  static_cast<double>(times.back()));
    size_t next = 1;
    while (next + 1 < times.size() && at >= times[next])
        ++next;
    if (times.size() == 1 || at >= times.back())
        return value(times.size() - 1, 1);
    const size_t prev = next - 1;
    const double t0 = times[prev], t1 = times[next], span = t1 - t0, u = (at - t0) / span;
    const auto a = value(prev, 1), b = value(next, 1);
    std::vector<double> out(stride);
    if (mode == "STEP")
        return a;
    if (cubic) {
        const auto outTangent = value(prev, 2), inTangent = value(next, 0);
        for (size_t c = 0; c < stride; ++c) {
            out[c] = (2 * u * u * u - 3 * u * u + 1) * a[c] +
                     (u * u * u - 2 * u * u + u) * span * outTangent[c] +
                     (-2 * u * u * u + 3 * u * u) * b[c] +
                     (u * u * u - u * u) * span * inTangent[c];
        }
    } else if (!rotation) {
        for (size_t c = 0; c < stride; ++c)
            out[c] = a[c] + (b[c] - a[c]) * u;
    } else {
        double dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
        const double sign = dot < 0 ? -1 : 1;
        dot = std::abs(dot);
        const double theta = std::acos(std::min(dot, 1.0));
        const double left = std::sin((1 - u) * theta) / std::sin(theta);
        const double right = std::sin(u * theta) / std::sin(theta);
        for (size_t c = 0; c < 4; ++c)
            out[c] = left * a[c] + right * sign * b[c];
    }
    if (rotation) {
        double norm = 0;
        for (const double component : out)
            norm += component * component;
        for (double& component : out)
            component /= std::sqrt(norm);
    }
    return out;
}

// World palette (global * inverse bind) of the spine -> head rig, where the
// spine translates and the head, bound 1 above it, rotates.
std::array<double, 32> OraclePalette(const SkinRig& rig, double at) {
    const auto spineT = OracleSample(rig.interpolation, rig.times, rig.translation, 3, false, at);
    const auto headQ = OracleSample(rig.interpolation, rig.times, rig.rotation, 4, true, at);
    const Matrix spine = TranslationRotation({spineT[0], spineT[1], spineT[2]}, {0, 0, 0, 1});
    const Matrix head = MultiplyMatrices(
        spine, TranslationRotation({0, 1, 0}, {headQ[0], headQ[1], headQ[2], headQ[3]}));
    std::array<double, 32> palette{};
    for (size_t joint = 0; joint < 2; ++joint) {
        Matrix inverse;
        for (size_t i = 0; i < 16; ++i)
            inverse[i] = rig.inverseBind[joint * 16 + i];
        const auto product = MultiplyMatrices(joint ? head : spine, inverse);
        std::copy(product.begin(), product.end(), palette.begin() + static_cast<long>(joint * 16));
    }
    return palette;
}

uint64_t Fnv1a(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

// Qualification checksum only. Round to thousandths, then feed signed 64-bit
// two's-complement values least significant byte first, regardless of host order.
template<typename At>
uint64_t RoundedChecksum(At&& valuesAt, size_t samples) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t sample = 0; sample < samples; ++sample) {
        for (const double v : valuesAt(sample)) {
            const auto bits = static_cast<uint64_t>(std::llround(v * 1000.0));
            for (unsigned shift = 0; shift < 64; shift += 8)
                hash = (hash ^ ((bits >> shift) & 0xffu)) * 1099511628211ull;
        }
    }
    return hash;
}

using Edit = std::pair<std::string, std::string>;

void ExpectRefusedWithEdits(const SkinRig& rig, const std::vector<Edit>& edits, const char* rule) {
    SCOPED_TRACE(rule);
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    WriteSkinRig(source, rig);
    for (const auto& [from, to] : edits) {
        SCOPED_TRACE(from);
        ASSERT_TRUE(ChangeRig(source, from, to));
    }
    const auto run = RunImport(source, temp.path() / "rig.lmesh");
    EXPECT_FALSE(run.ok);
    EXPECT_NE(run.errors.find(std::string("Error [") + rule + "]"), std::string::npos)
        << run.errors;
    EXPECT_EQ(DirectoryEntries(temp.path()), std::vector<std::string>{"rig.gltf"});
}

} // namespace

TEST(SkinImportQualification, ImportedRigControlRigConvertsAndReimportsByteIdentically) {
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    WriteSkinRig(source, SkinRig{});
    const auto first = RunImport(source, temp.path() / "a.lmesh");
    const auto second = RunImport(source, temp.path() / "b.lmesh");
    ASSERT_TRUE(first.ok) << first.errors;
    ASSERT_TRUE(second.ok) << second.errors;
    EXPECT_EQ(ReadAllBytes(temp.path() / "a.lmesh"), ReadAllBytes(temp.path() / "b.lmesh"));
    EXPECT_EQ(ReadAllBytes(temp.path() / "a.wiggle.lanim"),
              ReadAllBytes(temp.path() / "b.wiggle.lanim"));

    // Pin the v1 LMS2 and v2 lanim layouts: any change to the bytes written for
    // this fixed rig is a format change and has to be a deliberate one.
    const auto meshBytes = ReadAllBytes(temp.path() / "a.lmesh");
    const auto clipBytes = ReadAllBytes(temp.path() / "a.wiggle.lanim");
    constexpr uint64_t kBasis = 14695981039346656037ull;
    EXPECT_EQ(meshBytes.size(), 392u);
    EXPECT_EQ(Fnv1a(kBasis, meshBytes.data(), meshBytes.size()), 18427969025078429387ull);
    EXPECT_EQ(clipBytes.size(), 128u);
    EXPECT_EQ(Fnv1a(kBasis, clipBytes.data(), clipBytes.size()), 17604751964397500390ull);
}

TEST(SkinImportQualification, InfluenceWeightsNormalizeToExactlyTwoFiftyFiveByLargestRemainder) {
    struct Case {
        const char* label;
        std::array<std::array<uint64_t, 4>, 3> weights;
        float scale;
    };
    // Integer weights times an exact power of two: the oracle works on the
    // integers, the importer receives the (unnormalized) scaled floats.
    const std::array<Case, 6> cases = {{
        {"unnormalized", {{{2, 1, 1, 0}, {1, 1, 1, 1}, {1, 3, 0, 0}}}, 1.0f},
        {"ties", {{{1, 1, 0, 0}, {1, 2, 4, 0}, {5, 0, 0, 0}}}, 1.0f},
        {"fractional ties", {{{1, 1, 3, 4}, {4, 3, 1, 1}, {1, 3, 4, 1}}}, 1.0f},
        {"four influences", {{{7, 11, 13, 17}, {1, 0, 0, 254}, {3, 3, 3, 3}}}, 1.0f},
        {"huge scale", {{{1, 1, 0, 0}, {2, 1, 1, 0}, {1, 3, 0, 0}}}, 0x1p100f},
        {"tiny scale", {{{1, 1, 0, 0}, {1, 2, 4, 0}, {7, 11, 13, 17}}}, 0x1p-120f},
    }};
    const std::array<std::array<unsigned char, 4>, 3> lanes = {
        {{0, 1, 2, 3}, {3, 2, 1, 0}, {1, 3, 0, 2}}};
    const std::array<std::array<float, 3>, 3> positions = {{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}};
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.label);
        SkinRig rig = ChainRig(4);
        rig.joints.clear();
        std::vector<float> weights;
        for (size_t v = 0; v < 3; ++v) {
            rig.joints.insert(rig.joints.end(), lanes[v].begin(), lanes[v].end());
            for (const uint64_t weight : sample.weights[v])
                weights.push_back(static_cast<float>(weight) * sample.scale);
        }
        rig.weights = RawBytes(weights);
        const TempDirectory temp;
        const auto source = temp.path() / "rig.gltf";
        WriteSkinRig(source, rig);
        const auto run = RunImport(source, temp.path() / "rig.lmesh");
        ASSERT_TRUE(run.ok) << run.errors;
        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "rig.lmesh").string(), mesh));
        for (size_t v = 0; v < 3; ++v) {
            const auto* vertex =
                FindVertexByPosition(mesh, positions[v][0], positions[v][1], positions[v][2]);
            ASSERT_NE(vertex, nullptr);
            const auto expected = OracleQuantize(sample.weights[v]);
            int sum = 0;
            float decoded = 0;
            for (size_t lane = 0; lane < 4; ++lane) {
                SCOPED_TRACE(v * 4 + lane);
                EXPECT_EQ(vertex->weights[lane], expected[lane]);
                EXPECT_EQ(vertex->joints[lane], lanes[v][lane]);
                sum += vertex->weights[lane];
                decoded += static_cast<float>(vertex->weights[lane]) / 255.0f;
            }
            EXPECT_EQ(sum, 255);
            EXPECT_NEAR(decoded, 1.0f, 1e-6f);
        }
    }
}

TEST(SkinImportQualification, NormalizedIntegerWeightsAndSixteenBitJointsAreAccepted) {
    struct Case {
        const char* label;
        int weightComponent;
        std::array<std::array<uint64_t, 4>, 3> raw;
    };
    const std::array<Case, 3> cases = {{
        {"u8", 5121, {{{128, 127, 0, 0}, {255, 0, 0, 0}, {51, 51, 51, 102}}}},
        {"u16", 5123, {{{40000, 25535, 0, 0}, {1, 1, 1, 65532}, {65535, 0, 0, 0}}}},
        {"u16 ties", 5123, {{{1, 1, 3, 4}, {4, 3, 1, 1}, {4, 4, 4, 4}}}},
    }};
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.label);
        SkinRig rig = ChainRig(4);
        rig.jointComponent = 5123;
        rig.joints = RawBytes(std::vector<uint16_t>{0, 1, 2, 3, 3, 2, 1, 0, 1, 3, 0, 2});
        rig.weightComponent = sample.weightComponent;
        rig.weightsNormalized = true;
        std::vector<uint8_t> narrow;
        std::vector<uint16_t> wide;
        for (const auto& vertex : sample.raw) {
            for (const uint64_t weight : vertex) {
                narrow.push_back(static_cast<uint8_t>(weight));
                wide.push_back(static_cast<uint16_t>(weight));
            }
        }
        rig.weights = sample.weightComponent == 5121 ? RawBytes(narrow) : RawBytes(wide);
        const TempDirectory temp;
        const auto source = temp.path() / "rig.gltf";
        WriteSkinRig(source, rig);
        const auto run = RunImport(source, temp.path() / "rig.lmesh");
        ASSERT_TRUE(run.ok) << run.errors;
        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "rig.lmesh").string(), mesh));
        const std::array<std::array<float, 3>, 3> positions = {{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}};
        const std::array<std::array<int, 4>, 3> joints = {
            {{0, 1, 2, 3}, {3, 2, 1, 0}, {1, 3, 0, 2}}};
        for (size_t v = 0; v < 3; ++v) {
            const auto* vertex =
                FindVertexByPosition(mesh, positions[v][0], positions[v][1], positions[v][2]);
            ASSERT_NE(vertex, nullptr);
            const auto expected = OracleQuantize(sample.raw[v]);
            for (size_t lane = 0; lane < 4; ++lane) {
                SCOPED_TRACE(v * 4 + lane);
                EXPECT_EQ(vertex->weights[lane], expected[lane]);
                EXPECT_EQ(vertex->joints[lane], joints[v][lane]);
            }
        }
    }
}

TEST(SkinImportQualification, ReducesAcrossSetsByWeightThenSourceLaneBeforeRemapping) {
    SkinRig rig = ChainRig(8, true);
    rig.joints = {0, 1, 2, 3, 0, 1, 2, 3, 0, 0, 0, 0};
    rig.weights = RawBytes(std::vector<float>{1, 5, 3, 2, 1, 1, 1, 1, 0, 0, 0, 0});
    rig.extraJoints = {4, 5, 6, 7, 7, 6, 5, 4, 6, 0, 0, 0};
    rig.extraWeights = {3, 8, 3, 9, 1, 1, 1, 1, 2, 0, 0, 0};
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    WriteSkinRig(source, rig);
    const auto run = RunImport(source, output);
    ASSERT_TRUE(run.ok) << run.errors;
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    const auto check =
        [&](float x, float y, std::array<int, 4> joints, std::array<uint64_t, 4> weights) {
            const auto* vertex = FindVertexByPosition(mesh, x, y, 0);
            ASSERT_NE(vertex, nullptr);
            const auto expected = OracleQuantize(weights);
            for (size_t i = 0; i < 4; ++i) {
                EXPECT_EQ(vertex->weights[i], expected[i]);
                if (expected[i] != 0) {
                    EXPECT_EQ(vertex->joints[i], joints[i] + 1); // Armature occupies slot zero.
                }
            }
        };
    check(0, 0, {7, 5, 1, 2}, {9, 8, 5, 3});
    check(1, 0, {0, 1, 2, 3}, {1, 1, 1, 1});
    check(0, 1, {6, 0, 0, 0}, {2, 0, 0, 0});
    const auto bytes = ReadAllBytes(output);
    ASSERT_TRUE(ChangeRig(source,
                          R"("WEIGHTS_1": 11, "JOINTS_1": 10, "JOINTS_0": 3, "WEIGHTS_0": 4)",
                          R"("JOINTS_0": 3, "WEIGHTS_0": 4, "JOINTS_1": 10, "WEIGHTS_1": 11)"));
    ASSERT_TRUE(RunImport(source, output).ok);
    EXPECT_EQ(ReadAllBytes(output), bytes);
}

TEST(SkinImportQualification, ValidatesEvenDiscardedInfluencesBeforeOutput) {
    SkinRig rig = ChainRig(5);
    rig.extraJoints = {4, 0, 0, 0, 4, 0, 0, 0, 4, 0, 0, 0};
    rig.extraWeights = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    rig.extraJoints[3] = 5;
    ExpectRefusedBeforeOutput(rig, "skin.weights");
    rig.extraJoints[3] = 0;
    rig.extraWeights[0] = -1;
    ExpectRefusedBeforeOutput(rig, "skin.weights");
    rig.extraWeights[0] = kQuietNaN;
    ExpectRefusedBeforeOutput(rig, "skin.weights");
    rig.extraWeights[0] = 1;
    ExpectRefusedWithEdits(rig, {{R"("WEIGHTS_1": 11, )", ""}}, "skin.attributes");
    ExpectRefusedWithEdits(
        rig,
        {{R"("JOINTS_1")", R"("JOINTS_2")"}, {R"("WEIGHTS_1")", R"("WEIGHTS_2")"}},
        "skin.attributes");
}

TEST(SkinImportQualification, RefusesMalformedInfluencesByRuleBeforeOutput) {
    const auto withWeights = [](const std::vector<float>& weights) {
        SkinRig rig;
        rig.weights = RawBytes(weights);
        return rig;
    };
    const std::vector<float> valid = {1, 0, 0, 0, 0.5f, 0.5f, 0, 0, 1, 0, 0, 0};
    const auto with = [&](size_t index, float value) {
        auto weights = valid;
        weights[index] = value;
        return withWeights(weights);
    };
    ExpectRefusedBeforeOutput(with(0, -0.5f), "skin.weights");
    ExpectRefusedBeforeOutput(with(1, -0.0f - 1e-30f), "skin.weights");
    ExpectRefusedBeforeOutput(with(5, kQuietNaN), "skin.weights");
    ExpectRefusedBeforeOutput(with(8, kInfinity), "skin.weights");
    ExpectRefusedBeforeOutput(with(0, 0.0f), "skin.weights"); // Vertex 0 sums to zero.
    ExpectRefusedBeforeOutput(withWeights({3e38f, 3e38f, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}),
                              "skin.weights"); // Representable lanes, unrepresentable sum.
    SkinRig outOfRange;
    outOfRange.joints = {0, 0, 0, 0, 0, 2, 0, 0, 1, 0, 0, 0};
    ExpectRefusedBeforeOutput(outOfRange, "skin.weights");
    SkinRig duplicate;
    duplicate.joints = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0}; // Vertex 1: 0.5 and 0.5 on joint 0.
    ExpectRefusedBeforeOutput(duplicate, "skin.weights");
    SkinRig unnormalizedInteger;
    unnormalizedInteger.weightComponent = 5121;
    unnormalizedInteger.weights = {255, 0, 0, 0, 128, 127, 0, 0, 255, 0, 0, 0};
    ExpectRefusedBeforeOutput(unnormalizedInteger, "skin.attributes");
    SkinRig normalizedJoints;
    normalizedJoints.jointsNormalized = true;
    ExpectRefusedBeforeOutput(normalizedJoints, "skin.attributes");
    ExpectRefusedWithEdits(
        SkinRig{},
        {{R"("JOINTS_0": 3)", R"("JOINTS_0": 3, "JOINTS_1": 3, "WEIGHTS_1": 4)"}},
        "skin.influences");
    ExpectRefusedWithEdits(SkinRig{}, {{R"(, "WEIGHTS_0": 4)", ""}}, "skin.attributes");
    ExpectRefusedWithEdits(SkinRig{}, {{R"("JOINTS_0")", R"("JOINTS_bogus")"}}, "skin.influences");
    ExpectRefusedWithEdits(SkinRig{}, {{R"("bufferView": 3, )", ""}}, "skin.attributes");
}

TEST(SkinImportQualification, RefusesMalformedInverseBindsAndJointTransformsByRule) {
    const auto withBind = [](size_t index, float value) {
        SkinRig rig;
        rig.inverseBind[index] = value;
        return rig;
    };
    ExpectRefusedBeforeOutput(withBind(16 + 5, kQuietNaN), "skin.inverse_bind");
    ExpectRefusedBeforeOutput(withBind(5, kInfinity), "skin.inverse_bind");
    ExpectRefusedBeforeOutput(withBind(16 + 3, 0.5f), "skin.inverse_bind"); // Projective row.
    ExpectRefusedBeforeOutput(withBind(16 + 15, 2.0f), "skin.inverse_bind");
    SkinRig singular;
    singular.inverseBind[16 + 10] = 0; // Collapses the head's Z axis.
    ExpectRefusedBeforeOutput(singular, "skin.inverse_bind");
    // The third column is the sum of the first two. A direct double
    // determinant calculation leaves a nonzero cancellation residual.
    const auto dependent = std::to_array<float>(
        {1807086, 1733017, 3521339, 0, 2659506, 2271449, 1607247, 0, 4466592, 4004466, 5128586});
    std::copy(dependent.begin(), dependent.end(), singular.inverseBind.begin() + 16);
    ExpectRefusedBeforeOutput(singular, "skin.inverse_bind");
    SkinRig tooFew;
    tooFew.inverseBind.resize(16);
    ExpectRefusedBeforeOutput(tooFew, "skin.inverse_bind");
    SkinRig tooMany;
    tooMany.inverseBind = InverseBindFor(3);
    ExpectRefusedBeforeOutput(tooMany, "skin.inverse_bind");
    ExpectRefusedWithEdits(SkinRig{}, {{R"(, "inverseBindMatrices": 6)", ""}}, "skin.inverse_bind");

    const auto withHead = [](const std::string& head) {
        SkinRig rig;
        rig.nodes = R"([{"name": "spine", "children": [1]}, )" + head +
                    R"(, {"name": "body", "mesh": 0, "skin": 0}])";
        return rig;
    };
    ExpectRefusedBeforeOutput(withHead(R"({"name": "head", "scale": [0, 1, 1]})"),
                              "skin.transform");
    ExpectRefusedBeforeOutput(
        withHead(
            R"({"name": "head", "translation": [0, 1, 0], "matrix": [1,0,0,0,0,1,0,0,0,0,1,0,0,1,0,1]})"),
        "skin.transform");
    ExpectRefusedBeforeOutput(withHead(R"({"name": "head", "rotation": [0, 0, 0, 2]})"),
                              "skin.rotation");
    ExpectRefusedBeforeOutput(
        withHead(R"({"name": "head", "matrix": [1,0,0,0,1,1,0,0,0,0,1,0,0,1,0,1]})"), "skin.shear");
    ExpectRefusedBeforeOutput(withHead(R"({"name": "spine"})"), "skin.joint_identity");
}

TEST(SkinImportQualification, RefusesUnsupportedRigStructureByRuleBeforeOutput) {
    SkinRig duplicateJoint;
    duplicateJoint.skinJoints = "[0, 0]";
    ExpectRefusedBeforeOutput(duplicateJoint, "skin.duplicate_joint");
    SkinRig splitRoots;
    splitRoots.skinJoints = "[0, 2]";
    ExpectRefusedBeforeOutput(splitRoots, "skin.hierarchy");
    ExpectRefusedWithEdits(SkinRig{},
                           {{R"("joints": [0, 1])", R"("joints": [0, 1], "skeleton": 1)"}},
                           "skin.hierarchy");
    SkinRig outsideScene;
    outsideScene.sceneNodes = "[2]";
    ExpectRefusedBeforeOutput(outsideScene, "skin.scene");
    SkinRig repeated;
    repeated.sceneNodes = "[0, 2, 2]"; // The skinned mesh node is listed twice.
    ExpectRefusedBeforeOutput(repeated, "scene.hierarchy");
    SkinRig mixed;
    mixed.nodes = R"([{"name": "spine", "children": [1]},
                      {"name": "head", "translation": [0.0, 1.0, 0.0]},
                      {"name": "body", "mesh": 0, "skin": 0},
                      {"name": "prop", "mesh": 0}])";
    mixed.sceneNodes = "[0, 2, 3]";
    ExpectRefusedBeforeOutput(mixed, "skin.mixed_geometry");
    ExpectRefusedWithEdits(
        SkinRig{},
        {{R"("skins": [)", R"("skins": [{"joints": [0, 1]}, )"},
         {R"({"name": "body", "mesh": 0, "skin": 0})",
          R"({"name": "body", "mesh": 0, "skin": 0}, {"name": "other", "mesh": 0, "skin": 1})"},
         {R"("nodes": [0, 2])", R"("nodes": [0, 2, 3])"}},
        "skin.multiple");
    ExpectRefusedWithEdits(
        SkinRig{},
        {{R"("scene": 0)", R"("scene": 0, "extensionsRequired": ["EXT_unknown"])"}},
        "extension.unsupported");
    ExpectRefusedBeforeOutput(ChainRig(257), "skin.limit");
    ExpectRefusedBeforeOutput(ChainRig(256, true),
                              "skin.limit"); // 256 joints plus a 257th ancestor.

    // A cyclic hierarchy never reaches the importer rules: glTF parsing refuses it.
    SkinRig cycle;
    cycle.nodes = R"([{"name": "spine", "children": [1]},
                      {"name": "head", "children": [0], "translation": [0.0, 1.0, 0.0]},
                      {"name": "body", "mesh": 0, "skin": 0}])";
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    WriteSkinRig(source, cycle);
    const auto run = RunImport(source, temp.path() / "rig.lmesh");
    EXPECT_FALSE(run.ok);
    EXPECT_NE(run.errors.find("Could not parse glTF file"), std::string::npos) << run.errors;
    EXPECT_EQ(DirectoryEntries(temp.path()), std::vector<std::string>{"rig.gltf"});
}

TEST(SkinImportQualification, AcceptsTheFull256JointPaletteAndKeepsHighJointIndices) {
    SkinRig rig = ChainRig(256);
    rig.joints = {255, 0, 0, 0, 254, 255, 0, 0, 128, 0, 0, 0};
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    WriteSkinRig(source, rig);
    const auto run = RunImport(source, temp.path() / "rig.lmesh");
    ASSERT_TRUE(run.ok) << run.errors;
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "rig.lmesh").string(), mesh));
    ASSERT_EQ(mesh.joints.size(), 256u);
    for (size_t i = 0; i < mesh.joints.size(); ++i) {
        EXPECT_EQ(mesh.joints[i].parentIndex, static_cast<int32_t>(i) - 1);
        EXPECT_EQ(mesh.joints[i].nameHash, HashJointName("j" + std::to_string(i)));
    }
    const auto* a = FindVertexByPosition(mesh, 0, 0, 0);
    const auto* b = FindVertexByPosition(mesh, 1, 0, 0);
    const auto* c = FindVertexByPosition(mesh, 0, 1, 0);
    ASSERT_TRUE(a && b && c);
    EXPECT_EQ(a->joints[0], 255);
    EXPECT_EQ(b->joints[0], 254);
    EXPECT_EQ(b->joints[1], 255);
    EXPECT_EQ(c->joints[0], 128);
}

TEST(SkinImportQualification, RefusesMalformedAnimationByRuleBeforeOutput) {
    const auto withTimes = [](std::vector<float> times) {
        SkinRig rig;
        rig.times = std::move(times);
        return rig;
    };
    ExpectRefusedBeforeOutput(withTimes({1.0f, 0.0f}), "animation.keys");
    ExpectRefusedBeforeOutput(withTimes({0.5f, 0.5f}), "animation.keys");
    ExpectRefusedBeforeOutput(withTimes({-1.0f, 1.0f}), "animation.keys");
    ExpectRefusedBeforeOutput(withTimes({0.0f, kQuietNaN}), "animation.keys");
    ExpectRefusedBeforeOutput(withTimes({0.0f, kInfinity}), "animation.keys");
    SkinRig nanTranslation;
    nanTranslation.translation[4] = kQuietNaN;
    ExpectRefusedBeforeOutput(nanTranslation, "animation.keys");
    SkinRig infiniteTranslation;
    infiniteTranslation.translation[1] = kInfinity;
    ExpectRefusedBeforeOutput(infiniteTranslation, "animation.keys");
    SkinRig scaled;
    scaled.rotation[7] = 2.0f; // Second key (0, 0, 0.707, 2) is not a unit quaternion.
    ExpectRefusedBeforeOutput(scaled, "animation.keys");
    SkinRig zeroQuaternion;
    zeroQuaternion.rotation = {0, 0, 0, 1, 0, 0, 0, 0};
    ExpectRefusedBeforeOutput(zeroQuaternion, "animation.keys");
    SkinRig nanInTangent = CubicRig();
    nanInTangent.translation[9] = kQuietNaN; // Key 1 in-tangent.
    ExpectRefusedBeforeOutput(nanInTangent, "animation.keys");
    SkinRig nanOutTangent = CubicRig();
    nanOutTangent.rotation[10] = kQuietNaN; // Key 0 out-tangent.
    ExpectRefusedBeforeOutput(nanOutTangent, "animation.keys");
    SkinRig infiniteTangent = CubicRig();
    infiniteTangent.rotation[14] = kInfinity; // Key 1 in-tangent.
    ExpectRefusedBeforeOutput(infiniteTangent, "animation.keys");
    SkinRig singleCubicKey = CubicRig();
    singleCubicKey.times = {0.0f};
    singleCubicKey.rotation.resize(12);
    singleCubicKey.translation.resize(9);
    ExpectRefusedBeforeOutput(singleCubicKey, "animation.keys");
    SkinRig nonUnitCubicValue = CubicRig();
    nonUnitCubicValue.rotation[19] = 0.0f; // Key 1 value (0, 0, 0.707, 0).
    ExpectRefusedBeforeOutput(nonUnitCubicValue, "animation.keys");

    ExpectRefusedWithEdits(SkinRig{},
                           {{R"("input": 7, "output": 8)", R"("input": 7, "output": 9)"}},
                           "animation.accessor");
    ExpectRefusedWithEdits(SkinRig{}, {{R"("bufferView": 9, )", ""}}, "animation.accessor");
    ExpectRefusedWithEdits(SkinRig{},
                           // The last view holds only the translation keys. A stride that
                           // passes storage validation still makes the key data non-dense.
                           {{R"("byteLength": 24}],)", R"("byteLength": 24, "byteStride": 12}],)"}},
                           "animation.accessor");
    ExpectRefusedWithEdits(SkinRig{},
                           {{R"({"sampler": 1, "target": {"node": 0, "path": "translation"}})",
                             R"({"sampler": 0, "target": {"node": 1, "path": "rotation"}})"}},
                           "animation.duplicate_track");
    ExpectRefusedWithEdits(
        SkinRig{},
        {{R"("node": 0, "path": "translation")", R"("node": 2, "path": "translation")"}},
        "animation.target");
    ExpectRefusedWithEdits(
        SkinRig{}, {{R"("name": "wiggle")", R"("name": "bad/name")"}}, "animation.name");
    ExpectRefusedWithEdits(
        SkinRig{}, {{R"("name": "wiggle")", R"("name": "wiggle.")"}}, "animation.name");
    ExpectRefusedWithEdits(SkinRig{},
                           {{R"("interpolation": "LINEAR")", R"("interpolation": "SMOOTH")"}},
                           "animation.interpolation");
}

TEST(SkinImportQualification, AcceptsEdgeClipsAndKeepsKeysAndTangentsBitExact) {
    struct Case {
        const char* label;
        SkinRig rig;
        float duration;
    };
    SkinRig single;
    single.times = {0.5f};
    single.rotation = {0, 0, 0, 1};
    single.translation = {1, 2, 3};
    SkinRig step = single;
    step.interpolation = "STEP";
    SkinRig late;
    late.times = {0.5f, 1.5f};
    SkinRig tangents = CubicRig();
    // Tangents are unconstrained, including the rotation's, which need not be unit.
    tangents.rotation[10] = 5.0f;
    tangents.rotation[13] = -3.0f;
    const std::array<Case, 4> cases = {{
        {"single linear key", single, 0.5f},
        {"single step key", step, 0.5f},
        {"clip starts after zero", late, 1.5f},
        {"cubic tangents", tangents, 2.0f},
    }};
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.label);
        const TempDirectory temp;
        const auto source = temp.path() / "rig.gltf";
        WriteSkinRig(source, sample.rig);
        const auto run = RunImport(source, temp.path() / "rig.lmesh");
        ASSERT_TRUE(run.ok) << run.errors;
        AnimClipAsset clip;
        ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
        EXPECT_FLOAT_EQ(clip.header.duration, sample.duration);
        const auto* rotation = FindTrack(clip, HashJointName("head"), AnimTargetType::Rotation);
        const auto* translation =
            FindTrack(clip, HashJointName("spine"), AnimTargetType::Translation);
        ASSERT_TRUE(rotation && translation);
        EXPECT_EQ(rotation->times, sample.rig.times);
        EXPECT_EQ(translation->times, sample.rig.times);
        EXPECT_EQ(rotation->values, sample.rig.rotation);
        EXPECT_EQ(translation->values, sample.rig.translation);
    }
}

TEST(SkinImportQualification, MixedSamplersPinQuantizedLocalPoses) {
    using namespace luminumbra::animation;
    const TempDirectory temp;
    const auto source = temp.path() / "rig.gltf";
    const auto output = temp.path() / "rig.lmesh";
    SkinRig rig = CubicRig();
    rig.rotation = {0, 0, 0, 1, 0, 0, -0.8660254f, -0.5f};
    rig.translation = {0, 0, 0, 1, 1, 1, 2, 1, 1, 0, -1, 0, 0, 1, -1, 0, 0, 0};
    WriteSkinRig(source, rig);
    // Give rotation its own shortest-arc sampler. Reuse the first cubic value
    // and outgoing tangent as the two scale keys in a separate STEP accessor.
    ASSERT_TRUE(ChangeRig(source,
                          R"("output": 8, "interpolation": "CUBICSPLINE")",
                          R"("output": 8, "interpolation": "LINEAR")"));
    ASSERT_TRUE(ChangeRig(source,
                          R"("count": 6, "type": "VEC3"})",
                          R"("count": 6, "type": "VEC3"},
    {"bufferView": 9, "byteOffset": 12, "componentType": 5126, "count": 2, "type": "VEC3"})"));
    ASSERT_TRUE(ChangeRig(source,
                          R"("output": 9, "interpolation": "CUBICSPLINE"})",
                          R"("output": 9, "interpolation": "CUBICSPLINE"},
      {"input": 7, "output": 10, "interpolation": "STEP"})"));
    ASSERT_TRUE(ChangeRig(source, R"("channels": [)", R"("channels": [
      {"sampler": 2, "target": {"node": 0, "path": "scale"}},)"));
    const auto run = RunImport(source, output);
    ASSERT_TRUE(run.ok) << run.errors;
    SkinnedMeshAsset mesh;
    AnimClipAsset clip;
    ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
    ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
    ASSERT_EQ(clip.tracks.size(), 3u);
    EXPECT_EQ(clip.tracks[0].interpolation, AnimInterpolation::Step);
    EXPECT_EQ(clip.tracks[1].interpolation, AnimInterpolation::Linear);
    EXPECT_EQ(clip.tracks[2].interpolation, AnimInterpolation::CubicSpline);
    const auto skeleton = BuildSkeleton(mesh);
    const auto runtime = BuildClip(clip);
    const auto frame = [&](size_t i) {
        const float time = static_cast<float>(i) * 0.5f;
        const auto pose = SamplePose(skeleton, runtime, time);
        const auto t = OracleSample("CUBICSPLINE", rig.times, rig.translation, 3, false, time);
        const auto q = OracleSample("LINEAR", rig.times, rig.rotation, 4, true, time);
        for (size_t c = 0; c < 3; ++c)
            EXPECT_NEAR(pose.joints[0].translation[c], t[c], 2e-4);
        for (size_t c = 0; c < 4; ++c)
            EXPECT_NEAR(pose.joints[1].rotation[c], q[c], 2e-4);
        EXPECT_EQ(pose.joints[0].scale[0], i == 4 ? 2 : 1);
        std::vector<float> values;
        for (const auto& joint : pose.joints) {
            values.insert(values.end(), std::begin(joint.translation), std::end(joint.translation));
            values.insert(values.end(), std::begin(joint.rotation), std::end(joint.rotation));
            values.insert(values.end(), std::begin(joint.scale), std::end(joint.scale));
        }
        return values;
    };
    EXPECT_EQ(RoundedChecksum(frame, 5), 13570587652185323032ull);
}

TEST(SkinImportQualification, SampledJointPalettesMatchTheReferenceInterpolation) {
    struct Case {
        const char* mode;
        SkinRig rig;
        std::array<double, 6> times;
        uint64_t checksum;
    };
    SkinRig linear;
    linear.rotation = {0, 0, 0, 1, 0, 0, 0.7071068f, 0.7071068f};
    linear.translation = {0, 0, 0, 0.3f, 0.5f, -0.17f};
    SkinRig step = linear;
    step.interpolation = "STEP";
    const std::array<Case, 3> cases = {{
        {"LINEAR", linear, {-0.5, 0, 0.1, 0.5, 0.9, 1}, 329339031981874973ull},
        {"STEP", step, {-0.5, 0, 0.1, 0.5, 0.999, 1}, 5528502488906385538ull},
        {"CUBICSPLINE", CubicRig(), {-0.5, 0, 0.25, 1, 1.75, 2.5}, 17102065596370436896ull},
    }};
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.mode);
        const TempDirectory temp;
        const auto source = temp.path() / "rig.gltf";
        const auto output = temp.path() / "rig.lmesh";
        WriteSkinRig(source, sample.rig);
        ASSERT_TRUE(RunImport(source, output).ok);
        SkinnedMeshAsset mesh;
        AnimClipAsset clip;
        ASSERT_TRUE(LoadSkinnedMeshAsset(output.string(), mesh));
        ASSERT_TRUE(LoadAnimClipAsset((temp.path() / "rig.wiggle.lanim").string(), clip));
        const auto skeleton = luminumbra::animation::BuildSkeleton(mesh);
        const auto runtime = luminumbra::animation::BuildClip(clip);
        const auto imported = [&](size_t index) {
            std::vector<float> palette;
            luminumbra::animation::ComputeJointPalette(
                skeleton,
                luminumbra::animation::SamplePose(
                    skeleton, runtime, static_cast<float>(sample.times[index])),
                palette);
            return std::vector<double>(palette.begin(), palette.end());
        };
        const auto reference = [&](size_t index) {
            const auto palette = OraclePalette(sample.rig, sample.times[index]);
            return std::vector<double>(palette.begin(), palette.end());
        };
        for (size_t index = 0; index < sample.times.size(); ++index) {
            SCOPED_TRACE(sample.times[index]);
            const auto got = imported(index), want = reference(index);
            ASSERT_EQ(got.size(), want.size());
            for (size_t i = 0; i < got.size(); ++i) {
                EXPECT_NEAR(got[i], want[i], 2e-4) << i;
                // The rounded checksum is only stable away from rounding boundaries.
                const double scaled = want[i] * 1000.0;
                EXPECT_GT(std::abs(scaled - std::floor(scaled) - 0.5), 0.03) << i;
            }
        }
        EXPECT_EQ(RoundedChecksum(imported, sample.times.size()),
                  RoundedChecksum(reference, sample.times.size()));
        EXPECT_EQ(RoundedChecksum(reference, sample.times.size()), sample.checksum);
    }
}

// ---------------------------------------------------------------------------
// Body rig companion: semantic roles bound to the expanded skeleton at import.
// ---------------------------------------------------------------------------
namespace {

namespace rigs = Luminumbra::TestRigs;
using luminumbra::body::RigCompanion;
using luminumbra::body::RigError;
using luminumbra::body::RigGeneration;

SkinRig RigFrom(const rigs::Generated& g) {
    SkinRig rig;
    rig.nodes = g.nodes;
    rig.skinJoints = g.skinJoints;
    rig.sceneNodes = g.sceneNodes;
    rig.inverseBind = g.inverseBind;
    return rig;
}

void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

std::string ReadText(const std::filesystem::path& path) {
    const auto bytes = ReadAllBytes(path);
    return std::string(bytes.begin(), bytes.end());
}

bool Replace(std::string& text, const std::string& from, const std::string& to) {
    const auto at = text.find(from);
    if (at == std::string::npos)
        return false;
    text.replace(at, from.size(), to);
    return true;
}

bool ReplaceAll(std::string& text, const std::string& from, const std::string& to) {
    bool any = false;
    for (size_t at = text.find(from); at != std::string::npos;
         at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
        any = true;
    }
    return any;
}

// Writes rig.gltf and its sibling authored companion source, imports into the same directory.
ImportRun ImportGenerated(const std::filesystem::path& dir,
                          const rigs::Generated& g,
                          const std::string* authoredOverride = nullptr,
                          const SkinRig* rigOverride = nullptr) {
    WriteSkinRig(dir / "rig.gltf", rigOverride ? *rigOverride : RigFrom(g));
    WriteText(dir / "rig.body_rig_source.json", authoredOverride ? *authoredOverride : g.authored);
    return RunImport(dir / "rig.gltf", dir / "rig.lmesh");
}

const std::vector<std::string> kRigOutputs = {
    "rig.body_rig.json", "rig.body_rig.manifest.json", "rig.lmesh", "rig.wiggle.lanim"};

std::vector<std::string> SourceFiles() {
    return {"rig.body_rig_source.json", "rig.gltf"};
}

std::vector<std::string> WithOutputs() {
    auto names = SourceFiles();
    names.insert(names.end(), kRigOutputs.begin(), kRigOutputs.end());
    std::sort(names.begin(), names.end());
    return names;
}

RigCompanion LoadCompanion(const std::filesystem::path& dir) {
    RigCompanion companion;
    RigError error;
    const auto text = ReadText(dir / "rig.body_rig.json");
    EXPECT_TRUE(luminumbra::body::ReadRigCompanion(text, companion, error))
        << error.rule << ": " << error.message;
    return companion;
}

uint32_t CapabilityBit(const std::string& name) {
    using namespace luminumbra::body;
    if (name == "view")
        return kCapView;
    if (name == "item_use")
        return kCapItemUse;
    if (name == "gait.biped")
        return kCapBipedGait;
    if (name == "gait.quadruped")
        return kCapQuadrupedGait;
    if (name == "lift")
        return kCapLift;
    if (name == "swim")
        return kCapSwim;
    return 0;
}

int ExpandedIndex(const rigs::Generated& g, const std::string& path) {
    const auto it = std::find(g.expandedPaths.begin(), g.expandedPaths.end(), path);
    return it == g.expandedPaths.end() ? -1 : static_cast<int>(it - g.expandedPaths.begin());
}

std::vector<rigs::Generated> AllPlans() {
    rigs::Options helper;
    helper.extraHelper = true;
    return {rigs::GenerateBiped(),
            rigs::GenerateQuadruped(),
            rigs::GenerateFish(),
            rigs::GenerateBird(),
            rigs::GenerateBiped(helper)};
}

} // namespace

TEST(RigRoleReadback, ExpandedTree) {
    for (const auto& g : AllPlans()) {
        SCOPED_TRACE(g.plan + " helpers=" + std::to_string(g.helperCount));
        const TempDirectory temp;
        const auto run = ImportGenerated(temp.path(), g);
        ASSERT_TRUE(run.ok) << run.errors;
        EXPECT_EQ(DirectoryEntries(temp.path()), WithOutputs());

        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "rig.lmesh").string(), mesh));
        // The independent tables: skin joints plus every non-joint ancestor, parent first.
        ASSERT_EQ(mesh.joints.size(), g.expandedNames.size());
        ASSERT_EQ(mesh.joints.size(), g.jointCount + g.helperCount);
        for (size_t i = 0; i < mesh.joints.size(); ++i) {
            EXPECT_EQ(mesh.joints[i].nameHash, HashJointName(g.expandedNames[i])) << i;
            EXPECT_EQ(mesh.joints[i].parentIndex, g.expandedParents[i]) << i;
        }
        for (const char* ancestor : {"armature", "pelvis_helper"})
            EXPECT_TRUE(std::find(g.expandedNames.begin(), g.expandedNames.end(), ancestor) !=
                        g.expandedNames.end());

        const auto companion = LoadCompanion(temp.path());
        ASSERT_TRUE(companion.geometry);
        ASSERT_TRUE(companion.visual);
        const auto& geometry = *companion.geometry;
        ASSERT_EQ(geometry.roles.size(), g.roles.size());
        for (size_t i = 0; i < g.roles.size(); ++i) {
            const auto& want = g.roles[i];
            const auto& got = geometry.roles[i];
            EXPECT_EQ(got.id, want.id);
            EXPECT_EQ(got.parent, want.parent) << want.id;
            EXPECT_EQ(got.local.position.x, want.position[0]) << want.id;
            EXPECT_EQ(got.local.position.y, want.position[1]) << want.id;
            EXPECT_EQ(got.local.position.z, want.position[2]) << want.id;
            EXPECT_EQ(got.local.rotation.x, want.rotation[0]) << want.id;
            EXPECT_EQ(got.local.rotation.y, want.rotation[1]) << want.id;
            EXPECT_EQ(got.local.rotation.z, want.rotation[2]) << want.id;
            EXPECT_EQ(got.local.rotation.w, want.rotation[3]) << want.id;
        }
        // Every bound role resolves to the expanded joint with the same full source path.
        for (const auto& binding : companion.visual->bindings) {
            const int expected = ExpandedIndex(g, binding.path);
            ASSERT_GE(expected, 0) << binding.path;
            EXPECT_EQ(binding.joint, static_cast<uint32_t>(expected)) << binding.path;
            EXPECT_EQ(binding.nameHash, HashJointName(g.expandedNames[expected])) << binding.path;
        }
        EXPECT_EQ(companion.pins.jointCount, mesh.joints.size());
        EXPECT_EQ(companion.pins.namesSha256,
                  luminumbra::body::NamesSha256(g.expandedPaths, mesh.joints));
        EXPECT_EQ(companion.pins.projectionSha256, luminumbra::body::ProjectionSha256(mesh.joints));
        EXPECT_TRUE(ExpandedIndex(g, g.firstBoundPath) >= 0);

        RigGeneration generation;
        RigError error;
        EXPECT_TRUE(luminumbra::body::VerifyRigGeneration(
            temp.path() / "rig.body_rig.manifest.json", generation, error))
            << error.rule << ": " << error.message;
        EXPECT_EQ(generation.clipCount, 1u);
    }
}

TEST(RigRoleReadback, ExpandedTreeNegatives) {
    const auto g = rigs::GenerateBiped();
    {
        // An authored path that skips a non-joint ancestor names a node that does not exist.
        auto authored = g.authored;
        ASSERT_TRUE(ReplaceAll(authored, "armature/pelvis_helper/", "armature/"));
        const TempDirectory temp;
        const auto run = ImportGenerated(temp.path(), g, &authored);
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find("Error [binding.missing]"), std::string::npos) << run.errors;
        EXPECT_EQ(DirectoryEntries(temp.path()), SourceFiles());
    }
    {
        // A '/' in a joint name would make source paths ambiguous.
        auto rig = RigFrom(g);
        ASSERT_TRUE(Replace(rig.nodes, R"("name":"head")", R"("name":"he/ad")"));
        const TempDirectory temp;
        const auto run = ImportGenerated(temp.path(), g, nullptr, &rig);
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find("Error [rig.path]"), std::string::npos) << run.errors;
        EXPECT_EQ(DirectoryEntries(temp.path()), SourceFiles());
    }
    {
        // The engine palette limit still counts ancestors and leaves earlier output in place.
        const TempDirectory temp;
        ASSERT_TRUE(ImportGenerated(temp.path(), g).ok);
        const auto before = ReadAllBytes(temp.path() / "rig.lmesh");
        const auto manifest = ReadAllBytes(temp.path() / "rig.body_rig.manifest.json");
        WriteSkinRig(temp.path() / "rig.gltf", ChainRig(256, true));
        const auto run = RunImport(temp.path() / "rig.gltf", temp.path() / "rig.lmesh");
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find("Error [skin.limit]"), std::string::npos) << run.errors;
        EXPECT_EQ(ReadAllBytes(temp.path() / "rig.lmesh"), before);
        EXPECT_EQ(ReadAllBytes(temp.path() / "rig.body_rig.manifest.json"), manifest);
        WriteSkinRig(temp.path() / "rig.gltf", ChainRig(255, true));
        std::filesystem::remove(temp.path() / "rig.body_rig_source.json");
        EXPECT_TRUE(RunImport(temp.path() / "rig.gltf", temp.path() / "chain.lmesh").ok);
        SkinnedMeshAsset mesh;
        ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "chain.lmesh").string(), mesh));
        EXPECT_EQ(mesh.joints.size(), 256u);
    }
}

TEST(RigRoleReadback, SplitDigests) {
    const auto g = rigs::GenerateBiped();
    // Rejected authoring leaves no output at all.
    struct Refusal {
        const char* name;
        rigs::Options options;
        const char* rule;
    };
    rigs::Options swapped, noEye, scaled;
    swapped.swapSides = true;
    noEye.omitEye = true;
    scaled.scaleSocket = true;
    const std::vector<Refusal> refusals = {
        {"swapped sides", swapped, "binding.side"},
        {"required eye omitted", noEye, "capability.view"},
        {"scaled socket", scaled, "socket.scaled"},
    };
    for (const auto& refusal : refusals) {
        SCOPED_TRACE(refusal.name);
        const auto bad = rigs::GenerateBiped(refusal.options);
        const TempDirectory temp;
        const auto run = ImportGenerated(temp.path(), bad);
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find(std::string("Error [") + refusal.rule + "]"), std::string::npos)
            << run.errors;
        EXPECT_EQ(DirectoryEntries(temp.path()), SourceFiles());
    }
    {
        // A mirrored armature has no rigid role frame.
        auto rig = RigFrom(g);
        ASSERT_TRUE(Replace(rig.nodes,
                            R"("rotation":[0,0.70710678,0,0.70710678])",
                            R"("rotation":[0,0.70710678,0,0.70710678],"scale":[-1,1,1])"));
        const TempDirectory temp;
        const auto run = ImportGenerated(temp.path(), g, nullptr, &rig);
        EXPECT_FALSE(run.ok);
        EXPECT_NE(run.errors.find("Error [basis."), std::string::npos) << run.errors;
        EXPECT_EQ(DirectoryEntries(temp.path()), SourceFiles());
    }

    const TempDirectory temp;
    ASSERT_TRUE(ImportGenerated(temp.path(), g).ok);
    const auto base = LoadCompanion(temp.path());
    SkinnedMeshAsset mesh;
    ASSERT_TRUE(LoadSkinnedMeshAsset((temp.path() / "rig.lmesh").string(), mesh));

    {
        // Name aliases are refused through the compile API on the expanded skeleton itself.
        RigCompanion out;
        RigError error;
        auto joints = mesh.joints;
        joints[3].nameHash = joints[2].nameHash;
        EXPECT_FALSE(
            luminumbra::body::CompileRigCompanion(g.authored, g.expandedPaths, joints, out, error));
        EXPECT_EQ(error.rule, "skeleton.hash_alias");
        auto paths = g.expandedPaths;
        paths[3] = paths[2];
        EXPECT_FALSE(
            luminumbra::body::CompileRigCompanion(g.authored, paths, mesh.joints, out, error));
        EXPECT_EQ(error.rule, "skeleton.path_alias");
        EXPECT_TRUE(luminumbra::body::CompileRigCompanion(
            g.authored, g.expandedPaths, mesh.joints, out, error))
            << error.rule;
        EXPECT_EQ(out.bytes, base.bytes);
    }

    // Authority rows: virtual eye, view origin, pole, reach and capabilities.
    const auto& geometry = *base.geometry;
    EXPECT_EQ(geometry.viewOrigin.x, g.viewOrigin[0]);
    EXPECT_EQ(geometry.viewOrigin.y, g.viewOrigin[1]);
    EXPECT_EQ(geometry.viewOrigin.z, g.viewOrigin[2]);
    ASSERT_EQ(geometry.eyeRoles.size(), g.eyeRoles.size());
    for (size_t i = 0; i < g.eyeRoles.size(); ++i) {
        EXPECT_EQ(geometry.eyeRoles[i], g.eyeRoles[i]);
        EXPECT_TRUE(geometry.roles[geometry.eyeRoles[i]].isVirtual);
    }
    ASSERT_EQ(geometry.protectedRoles.size(), g.protectedRoles.size());
    for (size_t i = 0; i < g.protectedRoles.size(); ++i)
        EXPECT_EQ(geometry.protectedRoles[i], g.protectedRoles[i]);
    ASSERT_EQ(geometry.chains.size(), g.chainIds.size());
    for (size_t i = 0; i < g.chainIds.size(); ++i) {
        EXPECT_EQ(geometry.chains[i].id, g.chainIds[i]);
        EXPECT_EQ(geometry.chains[i].reach, g.chainReach[i]) << g.chainIds[i];
        EXPECT_EQ(geometry.chains[i].pole.z, 1'000'000) << g.chainIds[i];
    }
    ASSERT_EQ(geometry.sockets.size(), g.socketIds.size());
    for (size_t i = 0; i < g.socketIds.size(); ++i) {
        EXPECT_EQ(geometry.sockets[i].id, g.socketIds[i]);
        EXPECT_EQ(geometry.sockets[i].requiredReach, g.socketReach[i]) << g.socketIds[i];
    }
    uint32_t bits = 0;
    for (const auto& name : g.capabilities)
        bits |= CapabilityBit(name);
    EXPECT_EQ(geometry.capabilities, bits);

    // A rename with its updated map moves only the visual digest.
    {
        auto rig = RigFrom(g);
        auto authored = g.authored;
        ASSERT_TRUE(Replace(rig.nodes, R"("name":"head")", R"("name":"skull")"));
        ASSERT_TRUE(Replace(authored, "/head\"", "/skull\""));
        const TempDirectory renamed;
        const auto run = ImportGenerated(renamed.path(), g, &authored, &rig);
        ASSERT_TRUE(run.ok) << run.errors;
        const auto other = LoadCompanion(renamed.path());
        EXPECT_EQ(other.authoritySha256, base.authoritySha256);
        EXPECT_NE(other.visualSha256, base.visualSha256);
        EXPECT_NE(other.pins.namesSha256, base.pins.namesSha256);
    }
    // A changed reach moves only the authority digest.
    {
        auto authored = g.authored;
        const auto at = authored.find("\"extent\":");
        ASSERT_NE(at, std::string::npos);
        const auto begin = at + 9;
        auto end = begin;
        while (end < authored.size() &&
               (std::isdigit(static_cast<unsigned char>(authored[end])) || authored[end] == '.'))
            ++end;
        authored.replace(begin, end - begin, "0.31");
        const TempDirectory longer;
        const auto run = ImportGenerated(longer.path(), g, &authored);
        ASSERT_TRUE(run.ok) << run.errors;
        const auto other = LoadCompanion(longer.path());
        EXPECT_NE(other.authoritySha256, base.authoritySha256);
        EXPECT_EQ(other.visualSha256, base.visualSha256);
        EXPECT_NE(other.geometry->chains[0].reach, base.geometry->chains[0].reach);
    }
}

TEST(RigRoleReadback, PublishComplete) {
    const auto g = rigs::GenerateBiped();
    const TempDirectory temp;
    const auto live = temp.path() / "live";
    std::filesystem::create_directories(live);
    ASSERT_TRUE(ImportGenerated(live, g).ok);
    EXPECT_EQ(DirectoryEntries(live), WithOutputs());
    std::map<std::string, std::vector<char>> good;
    for (const auto& name : WithOutputs())
        good[name] = ReadAllBytes(live / name);
    const auto expectUnchanged = [&](const std::filesystem::path& dir) {
        EXPECT_EQ(DirectoryEntries(dir), WithOutputs());
        for (const auto& [name, bytes] : good)
            EXPECT_EQ(ReadAllBytes(dir / name), bytes) << name;
    };
    const auto verify = [](const std::filesystem::path& dir, RigError& error) {
        RigGeneration generation;
        return luminumbra::body::VerifyRigGeneration(
            dir / "rig.body_rig.manifest.json", generation, error);
    };
    RigError error;
    ASSERT_TRUE(verify(live, error)) << error.rule;

    // A refused reimport never touches the published generation or leaves staging behind.
    rigs::Options swapped;
    swapped.swapSides = true;
    const auto bad = rigs::GenerateBiped(swapped);
    const auto run = ImportGenerated(live, bad);
    EXPECT_FALSE(run.ok);
    EXPECT_NE(run.errors.find("Error [binding.side]"), std::string::npos) << run.errors;
    WriteText(live / "rig.body_rig_source.json", g.authored);
    WriteSkinRig(live / "rig.gltf", RigFrom(g));
    good["rig.body_rig_source.json"] = ReadAllBytes(live / "rig.body_rig_source.json");
    good["rig.gltf"] = ReadAllBytes(live / "rig.gltf");
    expectUnchanged(live);

    // A valid reimport reproduces every byte, and the clip and mesh bytes match a legacy import
    // of the same asset without any rig source.
    ASSERT_TRUE(RunImport(live / "rig.gltf", live / "rig.lmesh").ok);
    expectUnchanged(live);
    const auto legacy = temp.path() / "legacy";
    std::filesystem::create_directories(legacy);
    WriteSkinRig(legacy / "rig.gltf", RigFrom(g));
    ASSERT_TRUE(RunImport(legacy / "rig.gltf", legacy / "rig.lmesh").ok);
    EXPECT_EQ(DirectoryEntries(legacy),
              (std::vector<std::string>{"rig.gltf", "rig.lmesh", "rig.wiggle.lanim"}));
    EXPECT_EQ(ReadAllBytes(legacy / "rig.lmesh"), ReadAllBytes(live / "rig.lmesh"));
    EXPECT_EQ(ReadAllBytes(legacy / "rig.wiggle.lanim"), ReadAllBytes(live / "rig.wiggle.lanim"));
    const auto mesh = ReadAllBytes(live / "rig.lmesh");
    EXPECT_EQ(std::string(mesh.data(), 4), "LMS2");

    // Parse failures: the manifest itself is unreadable or malformed.
    {
        const auto copy = temp.path() / "parse";
        std::filesystem::copy(live, copy, std::filesystem::copy_options::recursive);
        WriteText(copy / "rig.body_rig.manifest.json", "{\"schema\":");
        EXPECT_FALSE(verify(copy, error));
        EXPECT_EQ(error.rule.rfind("manifest.", 0), 0u) << error.rule;
        std::filesystem::remove(copy / "rig.body_rig.manifest.json");
        EXPECT_FALSE(verify(copy, error));
        EXPECT_EQ(error.rule, "manifest.missing");
    }
    // Late failures: the manifest parses, then a file it names is wrong. Each is refused while
    // the previous complete generation stays readable.
    {
        const auto copy = temp.path() / "late_companion";
        std::filesystem::copy(live, copy, std::filesystem::copy_options::recursive);
        auto companion = ReadText(copy / "rig.body_rig.json");
        companion.back() = companion.back() == '}' ? ' ' : '}';
        WriteText(copy / "rig.body_rig.json", companion);
        EXPECT_FALSE(verify(copy, error));
        EXPECT_EQ(error.rule, "generation.digest");
        std::filesystem::remove(copy / "rig.lmesh");
        EXPECT_FALSE(verify(copy, error));
        EXPECT_EQ(error.rule, "generation.missing");
        ASSERT_TRUE(verify(live, error)) << error.rule;
    }
    {
        // Rebuild a manifest around a mesh whose skeleton no longer matches the pinned names:
        // every digest is consistent, so only the skeleton pin can refuse it.
        const auto copy = temp.path() / "late_pin";
        std::filesystem::copy(live, copy, std::filesystem::copy_options::recursive);
        auto meshBytes = ReadText(copy / "rig.lmesh");
        meshBytes[meshBytes.size() - 4] ^= 0x01;
        WriteText(copy / "rig.lmesh", meshBytes);
        const auto describe = [&](const std::string& name) {
            const auto bytes = ReadText(copy / name);
            return luminumbra::body::RigGenerationFile{
                name, bytes.size(), luminumbra::body::Sha256Hex(bytes)};
        };
        const auto companion = LoadCompanion(copy);
        const auto manifest = luminumbra::body::BuildRigManifest(describe("rig.lmesh"),
                                                                 {describe("rig.wiggle.lanim")},
                                                                 describe("rig.body_rig.json"),
                                                                 companion,
                                                                 std::string(64, 'a'),
                                                                 std::string(64, 'b'));
        WriteText(copy / "rig.body_rig.manifest.json", manifest);
        EXPECT_FALSE(verify(copy, error));
        EXPECT_EQ(error.rule, "pins.mismatch") << error.message;
        ASSERT_TRUE(verify(live, error)) << error.rule;
    }
    expectUnchanged(live);
}
