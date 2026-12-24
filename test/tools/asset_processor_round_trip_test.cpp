#include "../support/InlineTextureFixture.h"
#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// stb_image declarations only; the implementation is compiled into
// asset_processor.cpp which is linked into this test executable.
#include "stb_image.h"
#include "stb_image_write.h"

void process_gltf(const std::string& input_path, const std::string& output_path);
bool process_texture(const std::string& input_path, const std::string& output_path);
bool process_gltf_checked(const std::string& input_path, const std::string& output_path);
int asset_processor_main(int argc, char* argv[]);

namespace {

constexpr uint32_t kLmeshMagic = 0x48534D4C;

struct LMeshHeader {
    uint32_t magic;
    uint32_t vertexCount;
    uint32_t indexCount;
    float boundingSphere[4];
};

struct Vertex {
    float pos[3];
    float norm[3];
    float uv[2];
};

struct BufferView {
    size_t offset;
    size_t length;
};

struct ExpectedVertex {
    std::array<float, 3> pos;
    std::array<float, 3> norm;
    std::array<float, 2> uv;
};

struct ProcessedMesh {
    LMeshHeader header;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
};

class TempDirectory {
public:
    TempDirectory() {
        path_ = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_asset_round_trip_");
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

int Import(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "asset_processor");
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return asset_processor_main(static_cast<int>(argv.size()), argv.data());
}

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

std::vector<ExpectedVertex> WriteTwoPrimitiveGltf(const std::filesystem::path& path,
                                                  float firstX = 0.0f) {
    const std::vector<float> positions0 = {
        firstX,
        0.0f,
        0.0f,
        2.0f,
        0.0f,
        0.0f,
        0.0f,
        2.0f,
        0.0f,
    };
    const std::vector<float> positions1 = {
        4.0f,
        0.0f,
        0.0f,
        4.0f,
        2.0f,
        0.0f,
        2.0f,
        2.0f,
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
    const std::vector<float> uvs0 = {
        0.0f,
        0.0f,
        1.0f,
        0.0f,
        0.0f,
        1.0f,
    };
    const std::vector<float> uvs1 = {
        1.0f,
        0.0f,
        1.0f,
        1.0f,
        0.0f,
        1.0f,
    };
    const std::vector<uint16_t> indices = {0, 1, 2};

    std::vector<unsigned char> buffer;
    const std::array<BufferView, 8> views = {
        AppendValues(buffer, positions0),
        AppendValues(buffer, normals),
        AppendValues(buffer, uvs0),
        AppendValues(buffer, indices),
        AppendValues(buffer, positions1),
        AppendValues(buffer, normals),
        AppendValues(buffer, uvs1),
        AppendValues(buffer, indices),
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
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [2, 2, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"},
    {"bufferView": 4, "componentType": 5126, "count": 3, "type": "VEC3", "min": [2, 0, 0], "max": [4, 2, 0]},
    {"bufferView": 5, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 6, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 7, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ],
  "meshes": [{
    "primitives": [
      {"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3},
      {"attributes": {"POSITION": 4, "NORMAL": 5, "TEXCOORD_0": 6}, "indices": 7}
    ]
  }],
  "nodes": [{"mesh": 0}],
  "scenes": [{"nodes": [0]}],
  "scene": 0
}
)";

    std::ofstream out(path);
    out << gltf.str();

    return {
        {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{2.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        {{0.0f, 2.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f}},
        {{4.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        {{4.0f, 2.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f}},
        {{2.0f, 2.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f}},
    };
}

ProcessedMesh ReadLmesh(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto fileSize = in.tellg();
    in.seekg(0);
    ProcessedMesh mesh{};

    in.read(reinterpret_cast<char*>(&mesh.header), sizeof(mesh.header));
    const uint64_t expectedSize = sizeof(LMeshHeader) +
                                  uint64_t(mesh.header.vertexCount) * sizeof(Vertex) +
                                  uint64_t(mesh.header.indexCount) * sizeof(uint32_t);
    if (!in || mesh.header.magic != kLmeshMagic || fileSize < 0 ||
        static_cast<uint64_t>(fileSize) != expectedSize) {
        throw std::runtime_error("Invalid compiled mesh size or header");
    }
    // Readback allocations cannot exceed the payload in this same open stream.
    mesh.vertices.resize(mesh.header.vertexCount);
    mesh.indices.resize(mesh.header.indexCount);
    in.read(reinterpret_cast<char*>(mesh.vertices.data()),
            static_cast<std::streamsize>(mesh.vertices.size() * sizeof(Vertex)));
    in.read(reinterpret_cast<char*>(mesh.indices.data()),
            static_cast<std::streamsize>(mesh.indices.size() * sizeof(uint32_t)));
    if (!in) {
        throw std::runtime_error("Incomplete compiled mesh payload");
    }

    return mesh;
}

bool NearlyEqual(float lhs, float rhs) {
    return std::fabs(lhs - rhs) < 0.0001f;
}

bool MatchesVertex(const Vertex& actual, const ExpectedVertex& expected) {
    return NearlyEqual(actual.pos[0], expected.pos[0]) &&
           NearlyEqual(actual.pos[1], expected.pos[1]) &&
           NearlyEqual(actual.pos[2], expected.pos[2]) &&
           NearlyEqual(actual.norm[0], expected.norm[0]) &&
           NearlyEqual(actual.norm[1], expected.norm[1]) &&
           NearlyEqual(actual.norm[2], expected.norm[2]) &&
           NearlyEqual(actual.uv[0], expected.uv[0]) && NearlyEqual(actual.uv[1], expected.uv[1]);
}

} // namespace

TEST(AssetProcessorRoundTrip, WritesCombinedLmeshThatCanBeReadBack) {
    static_assert(sizeof(LMeshHeader) == 28);
    static_assert(sizeof(Vertex) == 32);

    TempDirectory temp;
    const std::filesystem::path input = temp.path() / "two_primitives.gltf";
    const std::filesystem::path output = temp.path() / "two_primitives.lmesh";
    const std::vector<ExpectedVertex> expectedVertices = WriteTwoPrimitiveGltf(input);

    process_gltf(input.string(), output.string());

    ASSERT_TRUE(std::filesystem::exists(output));
    const ProcessedMesh mesh = ReadLmesh(output);

    EXPECT_EQ(mesh.header.magic, kLmeshMagic);
    EXPECT_EQ(mesh.header.vertexCount, expectedVertices.size());
    EXPECT_EQ(mesh.header.indexCount, 6u);
    EXPECT_NEAR(mesh.header.boundingSphere[0], 2.0f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[1], 1.0f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[2], 0.0f, 0.0001f);
    EXPECT_NEAR(mesh.header.boundingSphere[3], std::sqrt(5.0f), 0.0001f);

    ASSERT_EQ(mesh.vertices.size(), expectedVertices.size());
    ASSERT_EQ(mesh.indices.size(), 6u);

    for (const ExpectedVertex& expected : expectedVertices) {
        const auto found =
            std::find_if(mesh.vertices.begin(), mesh.vertices.end(), [&](const Vertex& actual) {
                return MatchesVertex(actual, expected);
            });

        EXPECT_NE(found, mesh.vertices.end());
    }

    std::vector<bool> referenced(mesh.vertices.size(), false);
    for (uint32_t index : mesh.indices) {
        ASSERT_LT(index, mesh.vertices.size());
        referenced[index] = true;
    }

    EXPECT_TRUE(
        std::all_of(referenced.begin(), referenced.end(), [](bool value) { return value; }));
}

TEST(AssetProcessorRoundTrip, AppliesMaterialTextureTransformAndItsUvSetOverride) {
    TempDirectory temp;
    const auto input = temp.path() / "transformed.gltf";
    const auto output = temp.path() / "transformed.lmesh";
    auto expected = WriteTwoPrimitiveGltf(input);
    std::ifstream source(input);
    std::string json((std::istreambuf_iterator<char>(source)), {});
    source.close();
    const std::string attribute = "\"TEXCOORD_0\": 2}, \"indices\": 3";
    const auto location = json.find(attribute);
    ASSERT_NE(location, std::string::npos);
    json.replace(location,
                 attribute.size(),
                 "\"TEXCOORD_0\": 2, \"TEXCOORD_1\": 6}, \"indices\": 3, \"material\": 0");
    json.insert(1, R"(
      "extensionsUsed": ["KHR_texture_transform"],
      "images": [{"uri": "unused.png"}],
      "textures": [{"source": 0}],
      "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {
        "index": 0, "texCoord": 0, "extensions": {"KHR_texture_transform": {
          "texCoord": 1, "offset": [0.25, 0.5], "scale": [2, 3], "rotation": 1.5707963267948966
        }}
      }}}],
    )");
    std::ofstream modified(input);
    modified << json;
    modified.close();
    expected[0].uv = {0.25f, 2.5f};
    expected[1].uv = {-2.75f, 2.5f};
    expected[2].uv = {-2.75f, 0.5f};
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto mesh = ReadLmesh(output);
    ASSERT_EQ(mesh.vertices.size(), expected.size());
    for (const auto& vertex : expected)
        EXPECT_TRUE(
            std::any_of(mesh.vertices.begin(), mesh.vertices.end(), [&](const Vertex& actual) {
                return MatchesVertex(actual, vertex);
            }));
}

TEST(AssetProcessorRoundTrip, CommandReportsMissingInputAndLodWriteFailure) {
    TempDirectory temp;
    const auto input = temp.path() / "source.gltf";
    const auto output = temp.path() / "mesh.lmesh";
    EXPECT_NE(Import({input.string(), output.string()}), 0);
    EXPECT_FALSE(std::filesystem::exists(output));
    WriteTwoPrimitiveGltf(input);
    std::filesystem::create_directory(temp.path() / "mesh.lod1.lmesh");
    EXPECT_NE(Import({input.string(), output.string(), "--emit-lods"}), 0);
    EXPECT_TRUE(std::filesystem::is_regular_file(output));
}

namespace {

bool ReplaceGltf(const std::filesystem::path& path,
                 const std::string& from,
                 const std::string& to) {
    std::ifstream input(path);
    std::string json((std::istreambuf_iterator<char>(input)), {});
    input.close();
    const auto position = json.find(from);
    if (position == std::string::npos)
        return false;
    json.replace(position, from.size(), to);
    std::ofstream output(path);
    output << json;
    return static_cast<bool>(output);
}

TEST(AssetProcessorRoundTrip, LeafLightKeepsColorAlphaInTheNormal) {
    TempDirectory temp;
    const auto input = temp.path() / "leaves.gltf";
    const auto output = temp.path() / "leaves.lmesh";
    WriteTwoPrimitiveGltf(input);
    // Without the colour the flag has nothing to keep.
    EXPECT_NE(Import({input.string(), output.string(), "--leaf-light"}), 0);

    // Read the normals (0, 0, 1.0f) as bytes: the alphas are 0, 0 and 63.
    ASSERT_TRUE(ReplaceGltf(input,
                            R"("count": 3, "type": "SCALAR"}
  ],)",
                            R"("count": 3, "type": "SCALAR"},
    {"bufferView": 1, "componentType": 5121, "normalized": true, "count": 3, "type": "VEC4"}
  ],)"));
    ASSERT_TRUE(ReplaceGltf(
        input, R"("NORMAL": 1, "TEXCOORD_0")", R"("COLOR_0": 8, "NORMAL": 1, "TEXCOORD_0")"));
    // One primitive still lacks it.
    EXPECT_NE(Import({input.string(), output.string(), "--leaf-light"}), 0);
    ASSERT_TRUE(ReplaceGltf(
        input, R"("NORMAL": 5, "TEXCOORD_0")", R"("COLOR_0": 8, "NORMAL": 5, "TEXCOORD_0")"));

    ASSERT_EQ(Import({input.string(), output.string(), "--leaf-light"}), 0);
    std::size_t lit = 0;
    for (const auto& vertex : ReadLmesh(output).vertices) {
        EXPECT_EQ(vertex.norm[0], 0.0f);
        EXPECT_EQ(vertex.norm[1], 0.0f);
        const bool light = vertex.norm[2] > 1.0f;
        lit += light;
        EXPECT_NEAR(vertex.norm[2], light ? 1.0f + 63.0f / 255.0f : 1.0f, 1e-6f);
    }
    EXPECT_EQ(lit, 2u);
    ASSERT_EQ(Import({input.string(), output.string()}), 0);
    for (const auto& vertex : ReadLmesh(output).vertices)
        EXPECT_EQ(vertex.norm[2], 1.0f);
}

std::string FileBytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), {});
}

void ExpectVertices(const ProcessedMesh& mesh, const std::vector<ExpectedVertex>& expected) {
    ASSERT_EQ(mesh.vertices.size(), expected.size());
    for (const auto& vertex : expected) {
        EXPECT_TRUE(
            std::any_of(mesh.vertices.begin(), mesh.vertices.end(), [&](const Vertex& actual) {
                return MatchesVertex(actual, vertex);
            }));
    }
}

} // namespace

TEST(StaticSceneImport, PreservesAuthoredBoundsNormalsAndWinding) {
    static_assert(sizeof(LMeshHeader) == 28);
    static_assert(sizeof(Vertex) == 32);
    struct Placement {
        const char* node;
        std::array<float, 3> minimum;
        std::array<float, 3> maximum;
        std::array<float, 3> normal;
    };
    const Placement placements[] = {
        {R"({"mesh": 0})", {0, 0, 0}, {4, 2, 0}, {0, 0, 1}},
        {R"({"mesh": 0, "translation": [3,-2,5]})", {3, -2, 5}, {7, 0, 5}, {0, 0, 1}},
        {R"({"mesh": 0, "rotation": [0,0,0,-1]})", {0, 0, 0}, {4, 2, 0}, {0, 0, 1}},
        {R"({"mesh": 0, "rotation": [0,0,0,1.00004]})", {0, 0, 0}, {4, 2, 0}, {0, 0, 1}},
        {R"({"mesh": 0, "translation": [3,-1,2], "scale": [2,3,1],
             "rotation": [0,0,0.7071067811865476,0.7071067811865476]})",
         {-3, -1, 2},
         {3, 7, 2},
         {0, 0, 1}},
        {R"({"mesh": 0, "translation": [5,-1,2], "scale": [2,3,4],
             "rotation": [0.7071067811865476,0,0,0.7071067811865476]})",
         {5, -1, 2},
         {13, -1, 8},
         {0, -1, 0}},
        {R"({"mesh": 0, "translation": [5,-1,2], "scale": [-2,3,1]})",
         {-3, -1, 2},
         {5, 5, 2},
         {0, 0, 1}},
        {R"({"mesh": 0, "translation": [5,-1,2], "scale": [-2,-3,1]})",
         {-3, -7, 2},
         {5, -1, 2},
         {0, 0, 1}},
        {R"({"mesh": 0, "translation": [5,-1,2], "scale": [-2,3,-1]})",
         {-3, -1, 2},
         {5, 5, 2},
         {0, 0, -1}},
        {R"({"mesh": 0, "matrix": [2,0,1,0, 0,3,0,0, 0,0,4,0, 5,-1,2,1]})",
         {5, -1, 2},
         {13, 5, 6},
         {-1 / std::sqrt(5.0f), 0, 2 / std::sqrt(5.0f)}},
        {R"({"mesh": 0, "matrix": [-2,0,-1,0, 0,3,0,0, 0,0,4,0, 5,-1,2,1]})",
         {-3, -1, -2},
         {5, 5, 2},
         {-1 / std::sqrt(5.0f), 0, 2 / std::sqrt(5.0f)}},
    };
    const TempDirectory temp;
    const auto input = temp.path() / "placement.gltf";
    const auto output = temp.path() / "placement.lmesh";
    // Eleven placements, each with six vertices and two triangles.
    for (const auto& placement : placements) {
        SCOPED_TRACE(placement.node);
        WriteTwoPrimitiveGltf(input);
        ASSERT_TRUE(ReplaceGltf(input,
                                R"("nodes": [{"mesh": 0}])",
                                std::string(R"("nodes": [)") + placement.node + "]"));
        ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
        const auto mesh = ReadLmesh(output);
        ASSERT_EQ(mesh.vertices.size(), 6u);
        ASSERT_EQ(mesh.indices.size(), 6u);
        std::array<float, 3> minimum{};
        std::copy_n(mesh.vertices.front().pos, 3, minimum.begin());
        auto maximum = minimum;
        for (const auto& vertex : mesh.vertices) {
            for (size_t axis = 0; axis < 3; ++axis) {
                minimum[axis] = std::min(minimum[axis], vertex.pos[axis]);
                maximum[axis] = std::max(maximum[axis], vertex.pos[axis]);
                EXPECT_NEAR(vertex.norm[axis], placement.normal[axis], 0.0001f);
            }
        }
        float radiusSquared = 0;
        for (size_t axis = 0; axis < 3; ++axis) {
            EXPECT_NEAR(minimum[axis], placement.minimum[axis], 0.0001f);
            EXPECT_NEAR(maximum[axis], placement.maximum[axis], 0.0001f);
            const float center = (placement.minimum[axis] + placement.maximum[axis]) / 2;
            EXPECT_NEAR(mesh.header.boundingSphere[axis], center, 0.0001f);
            const float extent = placement.maximum[axis] - center;
            radiusSquared += extent * extent;
        }
        EXPECT_NEAR(mesh.header.boundingSphere[3], std::sqrt(radiusSquared), 0.0001f);
        for (size_t index = 0; index < mesh.indices.size(); index += 3) {
            for (size_t lane = 0; lane < 3; ++lane) {
                ASSERT_LT(mesh.indices[index + lane], mesh.vertices.size());
            }
            const auto& a = mesh.vertices[mesh.indices[index]];
            const auto& b = mesh.vertices[mesh.indices[index + 1]];
            const auto& c = mesh.vertices[mesh.indices[index + 2]];
            std::array<float, 3> cross{};
            float alignment = 0;
            for (size_t axis = 0; axis < 3; ++axis) {
                const size_t next = (axis + 1) % 3;
                const size_t last = (axis + 2) % 3;
                cross[axis] = (b.pos[next] - a.pos[next]) * (c.pos[last] - a.pos[last]) -
                              (b.pos[last] - a.pos[last]) * (c.pos[next] - a.pos[next]);
                alignment += cross[axis] * a.norm[axis];
            }
            EXPECT_GT(alignment, 0);
        }
        const auto first = FileBytes(output);
        ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
        EXPECT_EQ(FileBytes(output), first);
    }
}

TEST(StaticSceneImport, RefusesInvalidRotationsBeforeOutput) {
    const char* rotations[] = {
        "[0,0,0,0]", "[0,0,0,0.5]", "[0,0,0,2]", "[1,0,0,1]", "[0,0,0,1e38]", "[0,0,0,1e999]"};
    const TempDirectory temp;
    const auto input = temp.path() / "rotation.gltf";
    const auto output = temp.path() / "rotation.lmesh";
    const auto previous = temp.path() / "previous.lmesh";
    // Six invalid rotations on a mesh, an ancestor, and a later selected instance.
    for (const auto* rotation : rotations) {
        const std::string property = std::string(R"("rotation": )") + rotation;
        const std::string nodeSets[] = {
            R"("nodes": [{"mesh": 0, )" + property + "}]",
            R"("nodes": [{"children": [1], )" + property + R"(}, {"mesh": 0}])",
            R"("nodes": [{"children": [1,2]}, {"mesh": 0}, {"mesh": 0, )" + property + "}]",
        };
        for (const auto& nodes : nodeSets) {
            SCOPED_TRACE(nodes);
            WriteTwoPrimitiveGltf(input);
            ASSERT_TRUE(process_gltf_checked(input.string(), previous.string()));
            const auto previousBytes = FileBytes(previous);
            ASSERT_TRUE(ReplaceGltf(input, R"("nodes": [{"mesh": 0}])", nodes));
            EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
            EXPECT_FALSE(std::filesystem::exists(output));
            EXPECT_NE(Import({input.string(), previous.string()}), 0);
            EXPECT_EQ(FileBytes(previous), previousBytes);
        }
    }
}

TEST(StaticSceneImport, ExcludesInvalidRotationsOutsideSelectedScene) {
    const TempDirectory temp;
    const auto input = temp.path() / "selection.gltf";
    const auto output = temp.path() / "selection.lmesh";
    WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto identityBytes = FileBytes(output);
    ASSERT_TRUE(ReplaceGltf(input,
                            R"("nodes": [{"mesh": 0}])",
                            R"("nodes": [{"mesh": 0}, {"mesh": 0, "rotation": [0,0,0,0]}])"));
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    EXPECT_EQ(FileBytes(output), identityBytes);
}

TEST(AssetProcessorRoundTrip, RejectsIncompleteOrMismatchedReadback) {
    const TempDirectory temp;
    const auto input = temp.path() / "readback.gltf";
    const auto output = temp.path() / "readback.lmesh";
    WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto bytes = FileBytes(output);
    ASSERT_EQ(bytes.size(), sizeof(LMeshHeader) + 6 * sizeof(Vertex) + 6 * sizeof(uint32_t));
    EXPECT_THROW(ReadLmesh(temp.path() / "missing.lmesh"), std::runtime_error);
    const auto withHeader = [&](uint32_t magic, uint32_t vertices, uint32_t indices) {
        std::string modified = bytes;
        const LMeshHeader header{magic, vertices, indices, {0, 0, 0, 0}};
        std::memcpy(modified.data(), &header, sizeof(header));
        return modified;
    };
    const std::string malformed[] = {
        "",
        bytes.substr(0, sizeof(LMeshHeader) - 1),
        bytes.substr(0, bytes.size() - 1),
        bytes + "extra",
        withHeader(0, 6, 6),
        withHeader(kLmeshMagic, 7, 6),
        withHeader(kLmeshMagic, 6, 7),
    };
    // Seven payload mutations remain bounded by the 244-byte fixture plus five bytes.
    for (const auto& payload : malformed) {
        {
            std::ofstream corrupted(output, std::ios::binary);
            corrupted.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            corrupted.close();
            ASSERT_TRUE(corrupted);
        }
        EXPECT_THROW(ReadLmesh(output), std::runtime_error);
    }
}

TEST(StaticSceneImport, PreservesNestedTransformsAndRepeatedInstances) {
    const TempDirectory temp;
    const auto input = temp.path() / "scene.gltf";
    const auto output = temp.path() / "scene.lmesh";
    const auto authored = WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(input, R"("nodes": [{"mesh": 0}])", R"("nodes": [
      {"translation": [3,1,-2], "rotation": [0,0,0.7071067811865476,0.7071067811865476],
       "scale": [2,3,1], "children": [1,2]},
      {"mesh": 0}, {"mesh": 0, "translation": [-1,0,2], "scale": [-1,1,1]}])"));
    std::vector<ExpectedVertex> expected;
    for (auto v : authored) {
        const auto p = v.pos;
        v.pos = {3 - 3 * p[1], 1 + 2 * p[0], -2};
        expected.push_back(v);
        v.pos = {3 - 3 * p[1], -1 - 2 * p[0], 0};
        expected.push_back(v);
    }
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto mesh = ReadLmesh(output);
    EXPECT_EQ(mesh.indices.size(), 12u);
    ExpectVertices(mesh, expected);
    const auto first = FileBytes(output);
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    EXPECT_EQ(first, FileBytes(output));
}

TEST(StaticSceneImport, UsesSelectedSceneAndExcludesOtherInstances) {
    const TempDirectory temp;
    const auto input = temp.path() / "scene.gltf";
    const auto output = temp.path() / "scene.lmesh";
    auto expected = WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(
        input,
        R"("nodes": [{"mesh": 0}])",
        R"("nodes": [{"mesh": 0, "translation": [10,0,0]}, {"mesh": 0, "translation": [100,0,0]}])"));
    ASSERT_TRUE(ReplaceGltf(
        input, R"("scenes": [{"nodes": [0]}])", R"("scenes": [{"nodes": [0]}, {"nodes": [1]}])"));
    ASSERT_TRUE(ReplaceGltf(input, R"("scene": 0)", R"("scene": 1)"));
    for (auto& v : expected)
        v.pos[0] += 100;
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    ExpectVertices(ReadLmesh(output), expected);
}

TEST(StaticSceneImport, BakesShearWithInverseTransposeNormals) {
    const TempDirectory temp;
    const auto input = temp.path() / "shear.gltf";
    const auto output = temp.path() / "shear.lmesh";
    auto expected = WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(
        ReplaceGltf(input,
                    R"("nodes": [{"mesh": 0}])",
                    R"("nodes": [{"mesh": 0, "matrix": [2,0,1,0, 0,3,0,0, 0,0,4,0, 5,-1,2,1]}])"));
    for (auto& v : expected) {
        const auto p = v.pos;
        v.pos = {2 * p[0] + 5, 3 * p[1] - 1, p[0] + 2};
        v.norm = {-1 / std::sqrt(5.0f), 0, 2 / std::sqrt(5.0f)};
    }
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    ExpectVertices(ReadLmesh(output), expected);
}

TEST(StaticSceneImport, ReversesMirroredTriangleWinding) {
    const TempDirectory temp;
    const auto input = temp.path() / "mirror.gltf";
    const auto output = temp.path() / "mirror.lmesh";
    auto expected = WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(
        input, R"("nodes": [{"mesh": 0}])", R"("nodes": [{"mesh": 0, "scale": [-2,3,1]}])"));
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto mesh = ReadLmesh(output);
    for (auto& v : expected) {
        v.pos[0] *= -2;
        v.pos[1] *= 3;
    }
    ExpectVertices(mesh, expected);
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto& a = mesh.vertices[mesh.indices[i]];
        const auto& b = mesh.vertices[mesh.indices[i + 1]];
        const auto& c = mesh.vertices[mesh.indices[i + 2]];
        const float crossZ = (b.pos[0] - a.pos[0]) * (c.pos[1] - a.pos[1]) -
                             (b.pos[1] - a.pos[1]) * (c.pos[0] - a.pos[0]);
        EXPECT_GT(crossZ * a.norm[2], 0);
    }
}

TEST(StaticSceneImport, PrimitiveSelectionKeepsEverySelectedInstance) {
    const TempDirectory temp;
    const auto input = temp.path() / "parts.gltf";
    const auto output = temp.path() / "parts.lmesh";
    WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(input,
                            R"("nodes": [{"mesh": 0}])",
                            R"("nodes": [{"mesh": 0}, {"mesh": 0, "translation": [0,0,2]}])"));
    ASSERT_TRUE(
        ReplaceGltf(input, R"("scenes": [{"nodes": [0]}])", R"("scenes": [{"nodes": [0,1]}])"));
    ASSERT_EQ(Import({input.string(), output.string(), "--primitive", "1"}), 0);
    const auto mesh = ReadLmesh(output);
    EXPECT_EQ(mesh.indices.size(), 6u);
    for (const auto& v : mesh.vertices)
        EXPECT_GE(v.pos[0], 2.0f);
    // Reset the CLI's per-part selection before subsequent public function calls.
    ASSERT_EQ(Import({input.string(), output.string()}), 0);
}

TEST(StaticSceneImport, InvalidSelectedGeometryRetainsPreviousOutput) {
    const TempDirectory temp;
    const auto input = temp.path() / "invalid.gltf";
    const auto output = temp.path() / "valid.lmesh";
    const std::vector<std::pair<std::string, std::string>> mutations = {
        {R"("nodes": [{"mesh": 0}])", R"("nodes": [{"mesh": 0, "scale": [0,1,1]}])"},
        {R"("POSITION": 0, "NORMAL": 1,)", R"("POSITION": 0,)"},
        {R"("indices": 3})", R"("indices": 3, "mode": 1})"},
        {R"("asset": {"version": "2.0"})",
         R"("asset": {"version": "2.0"}, "extensionsRequired": ["UNKNOWN_required"])"},
        {R"("nodes": [{"mesh": 0}])",
         R"("nodes": [{"mesh": 0, "matrix": [1,0,0,1,0,1,0,0,0,0,1,0,0,0,0,1]}])"},
        {R"("indices": 3})", R"("indices": 3, "targets": [{"POSITION": 0}]})"},
        {R"(, "indices": 3})", R"(})"},
        {R"("TEXCOORD_0": 2)", R"("TEXCOORD_1": 2)"},
        {R"("scenes": [{"nodes": [0]}])", R"("scenes": [{"nodes": [0,0]}])"},
        {R"("nodes": [{"mesh": 0}])",
         R"("nodes": [{"mesh": 0, "translation": [0,0,0], "matrix": [1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]}])"},
        {R"("bufferView": 3, "componentType": 5123)",
         R"("bufferView": 3, "sparse": {"count": 1, "indices": {"bufferView": 3, "componentType": 5123}, "values": {"bufferView": 3, "byteOffset": 2}}, "componentType": 5123)"},
    };
    for (const auto& [from, to] : mutations) {
        SCOPED_TRACE(to);
        WriteTwoPrimitiveGltf(input);
        ASSERT_TRUE(ReplaceGltf(input, from, to));
        {
            std::ofstream previous(output);
            previous << "last-valid-generation";
        }
        EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
        EXPECT_EQ(FileBytes(output), "last-valid-generation");
    }
}

TEST(StaticSceneImport, RefusesNonfiniteVertexAttributes) {
    const TempDirectory temp;
    const auto input = temp.path() / "nonfinite.gltf";
    const auto output = temp.path() / "nonfinite.lmesh";
    for (const float value : {std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::max()}) {
        SCOPED_TRACE(value);
        WriteTwoPrimitiveGltf(input, value);
        EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
        EXPECT_FALSE(std::filesystem::exists(output));
    }
}

TEST(StaticSceneImport, RefusesStaticMorphTargetsAndGpuInstances) {
    const TempDirectory temp;
    const auto input = temp.path() / "deformed.gltf";
    const auto output = temp.path() / "deformed.lmesh";
    WriteTwoPrimitiveGltf(input);
    // Match target counts on both primitives so this reaches static conversion.
    ASSERT_TRUE(
        ReplaceGltf(input, R"("indices": 3})", R"("indices": 3, "targets": [{"POSITION": 0}]})"));
    ASSERT_TRUE(
        ReplaceGltf(input, R"("indices": 7})", R"("indices": 7, "targets": [{"POSITION": 4}]})"));
    EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
    EXPECT_FALSE(std::filesystem::exists(output));
    WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(
        input,
        R"("nodes": [{"mesh": 0}])",
        R"("nodes": [{"mesh": 0, "extensions": {"EXT_mesh_gpu_instancing": {"attributes": {"TRANSLATION": 0}}}}])"));
    EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
    EXPECT_FALSE(std::filesystem::exists(output));
}

TEST(StaticSceneImport, ResolvesUnambiguousDocumentsWithoutDefaultScene) {
    const TempDirectory temp;
    const auto input = temp.path() / "library.gltf";
    const auto output = temp.path() / "library.lmesh";
    const auto expected = WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    const auto identityBytes = FileBytes(output);
    // A sole scene, an implicit set of node roots, and a mesh-only library all
    // retain legacy identity geometry, including the exact compiled layout.
    ASSERT_TRUE(ReplaceGltf(input,
                            R"(,
  "scene": 0)",
                            ""));
    for (const auto& member : {R"("scenes": [{"nodes": [0]}])", R"("nodes": [{"mesh": 0}])"}) {
        ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
        EXPECT_EQ(FileBytes(output), identityBytes);
        ASSERT_TRUE(ReplaceGltf(input, std::string(",\n  ") + member, ""));
    }
    ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
    EXPECT_EQ(FileBytes(output), identityBytes);
    ExpectVertices(ReadLmesh(output), expected);
}

TEST(StaticSceneImport, RefusesAmbiguousScenesAndEmptySelectedScene) {
    const TempDirectory temp;
    const auto input = temp.path() / "scene.gltf";
    const auto output = temp.path() / "scene.lmesh";
    WriteTwoPrimitiveGltf(input);
    ASSERT_TRUE(ReplaceGltf(
        input, R"("scenes": [{"nodes": [0]}])", R"("scenes": [{"nodes": []}, {"nodes": [0]}])"));
    EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
    EXPECT_FALSE(std::filesystem::exists(output));
    ASSERT_TRUE(ReplaceGltf(input,
                            R"(,
  "scene": 0)",
                            ""));
    EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
    EXPECT_FALSE(std::filesystem::exists(output));
}

namespace {

using Vec3 = std::array<double, 3>;
using Mat4 = std::array<double, 16>; // Column-major, matching glTF.

Mat4 MultiplyMatrices(const Mat4& parent, const Mat4& local) {
    Mat4 result{};
    for (size_t col = 0; col < 4; ++col) {
        for (size_t row = 0; row < 4; ++row) {
            for (size_t k = 0; k < 4; ++k)
                result[col * 4 + row] += parent[k * 4 + row] * local[col * 4 + k];
        }
    }
    return result;
}

struct PlacedNode {
    Vec3 translation{0, 0, 0};
    Vec3 rotationAxis{0, 0, 1};
    double rotationDegrees = 0;
    Vec3 scale{1, 1, 1};
    int parent = -1;
    bool hasMesh = false;
    bool useMatrix = false; // Serialize the same transform as a glTF matrix.
};

Mat4 LocalMatrix(const PlacedNode& node) {
    const double angle = node.rotationDegrees * 3.14159265358979323846 / 180.0;
    const double axisLength = std::sqrt(node.rotationAxis[0] * node.rotationAxis[0] +
                                        node.rotationAxis[1] * node.rotationAxis[1] +
                                        node.rotationAxis[2] * node.rotationAxis[2]);
    const double s = std::sin(angle / 2) / axisLength;
    const double x = node.rotationAxis[0] * s;
    const double y = node.rotationAxis[1] * s;
    const double z = node.rotationAxis[2] * s;
    const double w = std::cos(angle / 2);
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    Mat4 matrix{};
    for (size_t col = 0; col < 3; ++col) {
        for (size_t row = 0; row < 3; ++row)
            matrix[col * 4 + row] = r[row][col] * node.scale[col];
        matrix[12 + col] = node.translation[col];
    }
    matrix[15] = 1;
    return matrix;
}

std::string Number(double value) {
    char text[40];
    std::snprintf(text, sizeof(text), "%.9g", value);
    return text;
}

std::string NodeJson(const PlacedNode& node, const std::vector<int>& children) {
    std::string json = "{";
    if (node.hasMesh)
        json += R"("mesh": 0, )";
    if (!children.empty()) {
        json += R"("children": [)";
        for (size_t i = 0; i < children.size(); ++i)
            json += (i ? "," : "") + std::to_string(children[i]);
        json += "], ";
    }
    if (node.useMatrix) {
        const Mat4 matrix = LocalMatrix(node);
        json += R"("matrix": [)";
        for (size_t i = 0; i < matrix.size(); ++i)
            json += (i ? "," : "") + Number(matrix[i]);
        json += "]}";
        return json;
    }
    const double angle = node.rotationDegrees * 3.14159265358979323846 / 180.0;
    const double axisLength = std::sqrt(node.rotationAxis[0] * node.rotationAxis[0] +
                                        node.rotationAxis[1] * node.rotationAxis[1] +
                                        node.rotationAxis[2] * node.rotationAxis[2]);
    json += R"("translation": [)" + Number(node.translation[0]) + "," +
            Number(node.translation[1]) + "," + Number(node.translation[2]) + R"(], "rotation": [)";
    for (const double axis : node.rotationAxis)
        json += Number(axis * std::sin(angle / 2) / axisLength) + ",";
    json += Number(std::cos(angle / 2)) + R"(], "scale": [)" + Number(node.scale[0]) + "," +
            Number(node.scale[1]) + "," + Number(node.scale[2]) + "]}";
    return json;
}

std::string HierarchyJson(const std::vector<PlacedNode>& nodes) {
    std::string json = R"("nodes": [)";
    for (size_t i = 0; i < nodes.size(); ++i) {
        std::vector<int> children;
        for (size_t c = 0; c < nodes.size(); ++c)
            if (nodes[c].parent == static_cast<int>(i))
                children.push_back(static_cast<int>(c));
        json += (i ? "," : "") + NodeJson(nodes[i], children);
    }
    return json + "]";
}

std::string RootList(const std::vector<PlacedNode>& nodes) {
    std::string roots;
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].parent < 0)
            roots += (roots.empty() ? "" : ",") + std::to_string(i);
    return R"("scenes": [{"nodes": [)" + roots + "]}]";
}

Vec3 Transform(const Mat4& m, const Vec3& p) {
    Vec3 result{m[12], m[13], m[14]};
    for (size_t row = 0; row < 3; ++row)
        for (size_t col = 0; col < 3; ++col)
            result[row] += m[col * 4 + row] * p[col];
    return result;
}

Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

double Determinant3(const Mat4& m) {
    const Vec3 c0{m[0], m[1], m[2]}, c1{m[4], m[5], m[6]}, c2{m[8], m[9], m[10]};
    const Vec3 c = Cross(c1, c2);
    return c0[0] * c[0] + c0[1] * c[1] + c0[2] * c[2];
}

Vec3 Sub(const Vec3& a, const Vec3& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

// Independent oracle for one placed instance of the two-triangle fixture. The
// expected normal comes from the transformed counter-clockwise triangle edges,
// not from the inverse transpose, so it is checked by a different derivation.
void AppendExpected(const Mat4& world,
                    const std::vector<ExpectedVertex>& authored,
                    std::vector<ExpectedVertex>& expected) {
    const double orientation = Determinant3(world) < 0 ? -1 : 1;
    for (size_t triangle = 0; triangle < authored.size(); triangle += 3) {
        Vec3 corner[3];
        for (size_t lane = 0; lane < 3; ++lane) {
            const auto& p = authored[triangle + lane].pos;
            corner[lane] = Transform(world, {p[0], p[1], p[2]});
        }
        Vec3 normal = Cross(Sub(corner[1], corner[0]), Sub(corner[2], corner[0]));
        const double length =
            std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
        for (size_t lane = 0; lane < 3; ++lane) {
            ExpectedVertex vertex = authored[triangle + lane];
            for (size_t axis = 0; axis < 3; ++axis) {
                vertex.pos[axis] = static_cast<float>(corner[lane][axis]);
                vertex.norm[axis] = static_cast<float>(orientation * normal[axis] / length);
            }
            expected.push_back(vertex);
        }
    }
}

// Absolute tolerance for coordinates below 100 after float composition.
constexpr float kPlacementTolerance = 2e-4f;

void ExpectPlacedMesh(const ProcessedMesh& mesh, const std::vector<ExpectedVertex>& expected) {
    ASSERT_EQ(mesh.vertices.size(), expected.size());
    ASSERT_EQ(mesh.indices.size(), expected.size());
    std::array<float, 3> minimum = {expected[0].pos[0], expected[0].pos[1], expected[0].pos[2]};
    auto maximum = minimum;
    for (const auto& vertex : expected) {
        for (size_t axis = 0; axis < 3; ++axis) {
            minimum[axis] = std::min(minimum[axis], vertex.pos[axis]);
            maximum[axis] = std::max(maximum[axis], vertex.pos[axis]);
        }
        EXPECT_TRUE(std::any_of(
            mesh.vertices.begin(),
            mesh.vertices.end(),
            [&](const Vertex& actual) {
                for (size_t axis = 0; axis < 3; ++axis) {
                    if (std::fabs(actual.pos[axis] - vertex.pos[axis]) > kPlacementTolerance ||
                        std::fabs(actual.norm[axis] - vertex.norm[axis]) > kPlacementTolerance)
                        return false;
                }
                return std::fabs(actual.uv[0] - vertex.uv[0]) < kPlacementTolerance &&
                       std::fabs(actual.uv[1] - vertex.uv[1]) < kPlacementTolerance;
            }))
            << "missing vertex " << vertex.pos[0] << "," << vertex.pos[1] << "," << vertex.pos[2];
    }
    float radiusSquared = 0;
    for (size_t axis = 0; axis < 3; ++axis) {
        const float center = (minimum[axis] + maximum[axis]) / 2;
        EXPECT_NEAR(mesh.header.boundingSphere[axis], center, kPlacementTolerance);
        radiusSquared += (maximum[axis] - center) * (maximum[axis] - center);
    }
    EXPECT_NEAR(mesh.header.boundingSphere[3], std::sqrt(radiusSquared), kPlacementTolerance);
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto& a = mesh.vertices[mesh.indices[i]];
        const auto& b = mesh.vertices[mesh.indices[i + 1]];
        const auto& c = mesh.vertices[mesh.indices[i + 2]];
        const Vec3 geometric = Cross(
            {double(b.pos[0]) - a.pos[0], double(b.pos[1]) - a.pos[1], double(b.pos[2]) - a.pos[2]},
            {double(c.pos[0]) - a.pos[0],
             double(c.pos[1]) - a.pos[1],
             double(c.pos[2]) - a.pos[2]});
        EXPECT_GT(geometric[0] * a.norm[0] + geometric[1] * a.norm[1] + geometric[2] * a.norm[2], 0)
            << "triangle " << i / 3 << " winding disagrees with its normal";
    }
}

std::string ErrorsOf(const std::filesystem::path& input, const std::filesystem::path& output) {
    testing::internal::CaptureStderr();
    const bool converted = process_gltf_checked(input.string(), output.string());
    const std::string errors = testing::internal::GetCapturedStderr();
    EXPECT_FALSE(converted) << errors;
    return errors;
}

void WriteGlb(const std::filesystem::path& gltf, const std::filesystem::path& glb) {
    std::string json = FileBytes(gltf);
    while (json.size() % 4 != 0)
        json.push_back(' ');
    const auto put = [](std::string& out, uint32_t value) {
        out.append(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    std::string bytes;
    put(bytes, 0x46546C67); // "glTF"
    put(bytes, 2);
    put(bytes, static_cast<uint32_t>(12 + 8 + json.size()));
    put(bytes, static_cast<uint32_t>(json.size()));
    put(bytes, 0x4E4F534A); // "JSON"
    bytes += json;
    std::ofstream out(glb, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

} // namespace

TEST(StaticSceneImport, ComposesDeepHierarchiesWithMirroringAndNonuniformScaleAgainstOracle) {
    struct Case {
        const char* name;
        std::vector<PlacedNode> nodes;
    };
    const std::vector<Case> cases = {
        {"two mirrors cancel and keep winding",
         {{{1, 2, 3}, {0, 0, 1}, 30, {-1, 1, 1}, -1, false},
          {{0, 0, 0}, {1, 0, 0}, 50, {1, 2, 3}, 0, false},
          {{-4, 1, 0}, {0, 1, 0}, -20, {2, -1, 1}, 1, true}}},
        {"ancestor mirror alone reverses winding",
         {{{0, 0, 0}, {0, 0, 1}, 0, {1, 1, -1}, -1, false},
          {{2, 1, 0}, {0, 0, 1}, 90, {1, 3, 1}, 0, true}}},
        {"rotated child of a nonuniformly scaled ancestor shears",
         {{{0, 0, 0}, {0, 1, 0}, 90, {1, 5, 1}, -1, false},
          {{1, 1, 1}, {0, 0, 1}, 45, {1, 1, 1}, 0, true},
          {{0, 0, 3}, {1, 1, 0}, 0, {-1, -1, -1}, 0, true}}},
        {"matrix ancestor with a mirrored column and a TRS leaf",
         {{{3, -2, 1}, {1, 1, 1}, 70, {-2, 1, 4}, -1, false, true},
          {{0.5, 0, 0}, {0, 0, 1}, 15, {1, -2, 1}, 0, true}}},
        {"sibling instances under one transform stay independent",
         {{{10, 0, 0}, {0, 0, 1}, 180, {1, 1, -1}, -1, false},
          {{0, 0, 0}, {0, 0, 1}, 0, {1, 1, 1}, 0, true},
          {{0, 5, 0}, {0, 0, 1}, 0, {1, -1, 1}, 0, true},
          {{0, 0, 2}, {0, 0, 1}, 0, {1, 1, 1}, -1, true}}},
    };
    const TempDirectory temp;
    const auto input = temp.path() / "hierarchy.gltf";
    const auto output = temp.path() / "hierarchy.lmesh";
    for (const auto& scenario : cases) {
        SCOPED_TRACE(scenario.name);
        const auto authored = WriteTwoPrimitiveGltf(input);
        ASSERT_TRUE(ReplaceGltf(input, R"("nodes": [{"mesh": 0}])", HierarchyJson(scenario.nodes)));
        ASSERT_TRUE(ReplaceGltf(input, R"("scenes": [{"nodes": [0]}])", RootList(scenario.nodes)));
        std::vector<Mat4> worlds(scenario.nodes.size());
        std::vector<ExpectedVertex> expected;
        for (size_t i = 0; i < scenario.nodes.size(); ++i) {
            const auto& node = scenario.nodes[i];
            worlds[i] = node.parent < 0 ? LocalMatrix(node)
                                        : MultiplyMatrices(worlds[static_cast<size_t>(node.parent)],
                                                           LocalMatrix(node));
            if (node.hasMesh)
                AppendExpected(worlds[i], authored, expected);
        }
        ASSERT_TRUE(process_gltf_checked(input.string(), output.string()));
        ExpectPlacedMesh(ReadLmesh(output), expected);
        // Conversion is byte-repeatable and independent of the output name.
        const auto first = FileBytes(output);
        const auto second = temp.path() / "hierarchy-again.lmesh";
        ASSERT_TRUE(process_gltf_checked(input.string(), second.string()));
        EXPECT_EQ(FileBytes(second), first);
    }
}

TEST(StaticSceneImport, GlbContainerPreservesPlacementBytesOfGltf) {
    const TempDirectory temp;
    const auto gltf = temp.path() / "placed.gltf";
    const auto glb = temp.path() / "placed.glb";
    const auto fromGltf = temp.path() / "from-gltf.lmesh";
    const auto fromGlb = temp.path() / "from-glb.lmesh";
    const std::vector<PlacedNode> nodes = {{{3, -1, 2}, {0, 1, 0}, 35, {-2, 3, 1}, -1, true}};
    const auto authored = WriteTwoPrimitiveGltf(gltf);
    ASSERT_TRUE(ReplaceGltf(gltf, R"("nodes": [{"mesh": 0}])", HierarchyJson(nodes)));
    WriteGlb(gltf, glb);
    ASSERT_TRUE(process_gltf_checked(gltf.string(), fromGltf.string()));
    ASSERT_TRUE(process_gltf_checked(glb.string(), fromGlb.string()));
    EXPECT_EQ(FileBytes(fromGlb), FileBytes(fromGltf));
    std::vector<ExpectedVertex> expected;
    AppendExpected(LocalMatrix(nodes[0]), authored, expected);
    ExpectPlacedMesh(ReadLmesh(fromGlb), expected);
    // The compiled layout is the fixed 28-byte header, 32-byte vertices and
    // 32-bit indices, with no node, placement or provenance fields.
    EXPECT_EQ(FileBytes(fromGlb).size(), sizeof(LMeshHeader) + 6 * sizeof(Vertex) + 6 * 4);
    EXPECT_EQ(FileBytes(fromGlb).substr(0, 4), "LMSH");
}

TEST(StaticSceneImport, RefusesUnsupportedPrimitiveModesAndSingularPlacementsByRule) {
    struct Refusal {
        std::string from;
        std::string to;
        const char* rule;
    };
    std::vector<Refusal> refusals;
    for (const int mode : {0, 1, 2, 3, 5, 6})
        refusals.push_back({R"("indices": 3})",
                            R"("indices": 3, "mode": )" + std::to_string(mode) + "}",
                            "mesh.topology"});
    const std::string nodes = R"("nodes": [{"mesh": 0}])";
    refusals.push_back(
        {nodes, R"("nodes": [{"mesh": 0, "scale": [0,1,1]}])", "scene.singular_transform"});
    refusals.push_back(
        {nodes, R"("nodes": [{"mesh": 0, "scale": [1,-0.0,1]}])", "scene.singular_transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"children": [1], "scale": [1,1,0]}, {"mesh": 0}])",
                        "scene.singular_transform"});
    // Rounding the composed matrix can hide a zero scale between two rotations.
    refusals.push_back({nodes,
                        R"("nodes": [{"children":[1], "rotation":[0,0,0.6,0.8]},
                                     {"children":[2], "scale":[0,1,1]},
                                     {"mesh":0, "rotation":[0,0,0.8,0.6]}])",
                        "scene.singular_transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"children":[1], "rotation":[0,0,0.6,0.8]},
                                     {"children":[2], "matrix":[0,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]},
                                     {"mesh":0, "rotation":[0,0,0.8,0.6]}])",
                        "scene.singular_transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"mesh": 0, "matrix": [1,2,3,0, 2,4,6,0, 0,0,1,0, 0,0,0,1]}])",
                        "scene.singular_transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"children": [1], "scale": [1e30,1e30,1e30]},
                                     {"mesh": 0, "scale": [1e30,1e30,1e30]}])",
                        "scene.transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"mesh": 0, "matrix": [1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1],
                                      "scale": [2,2,2]}])",
                        "scene.transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"mesh": 0, "matrix": [1,0,0,0.5,0,1,0,0,0,0,1,0,0,0,0,1]}])",
                        "scene.transform"});
    refusals.push_back({nodes,
                        R"("nodes": [{"children": [1], "rotation": [0,0,0,3]}, {"mesh": 0}])",
                        "scene.rotation"});
    refusals.push_back(
        {R"("scenes": [{"nodes": [0]}])", R"("scenes": [{"nodes": [0,0]}])", "scene.hierarchy"});
    refusals.push_back(
        {R"("asset": {"version": "2.0"})",
         R"("asset": {"version": "2.0"}, "extensionsRequired": ["UNKNOWN_required"])",
         "extension.unsupported"});
    const TempDirectory temp;
    const auto input = temp.path() / "refused.gltf";
    const auto output = temp.path() / "refused.lmesh";
    for (const auto& refusal : refusals) {
        SCOPED_TRACE(refusal.to);
        WriteTwoPrimitiveGltf(input);
        ASSERT_TRUE(ReplaceGltf(input, refusal.from, refusal.to));
        const std::string errors = ErrorsOf(input, output);
        EXPECT_NE(errors.find(std::string("[") + refusal.rule + "]"), std::string::npos) << errors;
        EXPECT_FALSE(std::filesystem::exists(output));
    }
}

TEST(StaticSceneImport, RefusesMissingAndMisboundedStorageBeforeWriting) {
    const TempDirectory temp;
    const auto input = temp.path() / "storage.gltf";
    const auto output = temp.path() / "storage.lmesh";
    struct Case {
        const char* from;
        const char* to;
        const char* rule;
    };
    const std::vector<Case> cases = {
        {R"("uri":)", R"("extras":)", "mesh.buffer"},
        {R"("uri":)", R"("uri":"missing.bin", "extras":)", "mesh.buffer"},
        {R"("bufferView": 0,)", "", "mesh.accessor"},
        {R"("bufferView": 3,)", "", "mesh.accessor"},
        {R"("byteLength": 36)", R"("byteLength": 32)", "mesh.accessor"},
        {R"("byteLength": 36)", R"("byteLength": 36, "byteStride": 8)", "mesh.accessor"},
        {R"("bufferView": 3,)", R"("bufferView": 3, "byteOffset": 2,)", "mesh.accessor"},
        {R"("byteOffset": 0)", R"("byteOffset": 1)", "mesh.accessor"},
        {R"("byteOffset": 0)", R"("byteOffset": 400)", "mesh.buffer"},
    };
    for (const auto& sample : cases) {
        SCOPED_TRACE(sample.to);
        WriteTwoPrimitiveGltf(input);
        ASSERT_TRUE(ReplaceGltf(input, sample.from, sample.to));
        std::filesystem::remove(output);
        const auto error = ErrorsOf(input, output);
        EXPECT_NE(error.find(std::string("[") + sample.rule + "]"), std::string::npos) << error;
        EXPECT_FALSE(std::filesystem::exists(output));
        std::ofstream(output) << "retained";
        EXPECT_FALSE(process_gltf_checked(input.string(), output.string()));
        EXPECT_EQ(FileBytes(output), "retained");
    }
}

// ---------------------------------------------------------------------------
//.ltex texture round-trip
// ---------------------------------------------------------------------------

namespace {

constexpr uint32_t kLtexMagic = 0x5845544C; // 'LTEX' little-endian
constexpr uint16_t kLtexVersionExpected = 1;

struct LtexHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t mip_count;
    uint32_t width;
    uint32_t height;
    uint8_t channels;
};

struct LtexMipLevel {
    uint32_t width;
    uint32_t height;
    std::vector<uint8_t> pixels;
};

struct LtexImage {
    LtexHeader header{};
    std::vector<LtexMipLevel> mips;
};

// Reads the.ltex layout written by asset_processor's WriteLtex (field-by-field
// header, then the raw mip chain).
LtexImage ReadLtex(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    LtexImage image;
    in.read(reinterpret_cast<char*>(&image.header.magic), sizeof(image.header.magic));
    in.read(reinterpret_cast<char*>(&image.header.version), sizeof(image.header.version));
    in.read(reinterpret_cast<char*>(&image.header.mip_count), sizeof(image.header.mip_count));
    in.read(reinterpret_cast<char*>(&image.header.width), sizeof(image.header.width));
    in.read(reinterpret_cast<char*>(&image.header.height), sizeof(image.header.height));
    in.read(reinterpret_cast<char*>(&image.header.channels), sizeof(image.header.channels));

    uint32_t w = image.header.width;
    uint32_t h = image.header.height;
    for (uint16_t level = 0; level < image.header.mip_count; ++level) {
        LtexMipLevel mip;
        mip.width = w;
        mip.height = h;
        const size_t byte_count = static_cast<size_t>(w) * h * image.header.channels;
        mip.pixels.resize(byte_count);
        in.read(reinterpret_cast<char*>(mip.pixels.data()),
                static_cast<std::streamsize>(byte_count));
        image.mips.push_back(std::move(mip));
        w = std::max(1u, w / 2u);
        h = std::max(1u, h / 2u);
    }
    return image;
}

std::filesystem::path TestTexturePath(const char* name) {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "textures" / "test" / name;
}

// Expected mip count for a (w,h) base: levels until both dims reach 1.
uint16_t ExpectedMipCount(uint32_t w, uint32_t h) {
    uint16_t count = 1;
    while (w > 1u || h > 1u) {
        w = std::max(1u, w / 2u);
        h = std::max(1u, h / 2u);
        ++count;
    }
    return count;
}

} // namespace

TEST(LtexRoundTrip, ImportsPngAndPreservesMip0Pixels) {
    static_assert(sizeof(LtexHeader::magic) == 4);

    const std::filesystem::path source = TestTexturePath("checker_16.png");
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();

    TempDirectory temp;
    const std::filesystem::path output = temp.path() / "checker_16.ltex";
    ASSERT_TRUE(process_texture(source.string(), output.string()));
    ASSERT_TRUE(std::filesystem::exists(output));

    const LtexImage image = ReadLtex(output);
    EXPECT_EQ(image.header.magic, kLtexMagic);
    EXPECT_EQ(image.header.version, kLtexVersionExpected);
    EXPECT_EQ(image.header.channels, 4u);
    EXPECT_EQ(image.header.width, 16u);
    EXPECT_EQ(image.header.height, 16u);

    // Load the source PNG the same way the importer does (no flip, force RGBA)
    // and assert byte-for-byte equality at mip 0.
    int w = 0, h = 0, c = 0;
    stbi_set_flip_vertically_on_load(false);
    unsigned char* png = stbi_load(source.string().c_str(), &w, &h, &c, 4);
    ASSERT_NE(png, nullptr);
    ASSERT_EQ(w, 16);
    ASSERT_EQ(h, 16);

    ASSERT_FALSE(image.mips.empty());
    const LtexMipLevel& mip0 = image.mips.front();
    ASSERT_EQ(mip0.width, 16u);
    ASSERT_EQ(mip0.height, 16u);
    ASSERT_EQ(mip0.pixels.size(), static_cast<size_t>(16 * 16 * 4));
    EXPECT_EQ(0, std::memcmp(mip0.pixels.data(), png, mip0.pixels.size()));
    stbi_image_free(png);
}

TEST(LtexRoundTrip, BuildsHalvingMipChainDownToOne) {
    const std::filesystem::path source = TestTexturePath("checker_16.png");
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();

    TempDirectory temp;
    const std::filesystem::path output = temp.path() / "checker_16.ltex";
    ASSERT_TRUE(process_texture(source.string(), output.string()));

    const LtexImage image = ReadLtex(output);
    // 16x16 -> 8 -> 4 -> 2 -> 1 == 5 levels.
    EXPECT_EQ(image.header.mip_count, ExpectedMipCount(16u, 16u));
    ASSERT_EQ(image.mips.size(), image.header.mip_count);

    uint32_t expected_w = 16u;
    uint32_t expected_h = 16u;
    for (const LtexMipLevel& mip : image.mips) {
        EXPECT_EQ(mip.width, expected_w);
        EXPECT_EQ(mip.height, expected_h);
        EXPECT_EQ(mip.pixels.size(),
                  static_cast<size_t>(expected_w) * expected_h * image.header.channels);
        expected_w = std::max(1u, expected_w / 2u);
        expected_h = std::max(1u, expected_h / 2u);
    }
    const LtexMipLevel& smallest = image.mips.back();
    EXPECT_EQ(smallest.width, 1u);
    EXPECT_EQ(smallest.height, 1u);
}

TEST(LtexRoundTrip, NonSquareTextureHalvesEachDimensionIndependently) {
    const std::filesystem::path source = TestTexturePath("framed_32x8.png");
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();

    TempDirectory temp;
    const std::filesystem::path output = temp.path() / "framed_32x8.ltex";
    ASSERT_TRUE(process_texture(source.string(), output.string()));

    const LtexImage image = ReadLtex(output);
    EXPECT_EQ(image.header.width, 32u);
    EXPECT_EQ(image.header.height, 8u);
    // 32x8 -> 16x4 -> 8x2 -> 4x1 -> 2x1 -> 1x1 == 6 levels (width still halving
    // after height floors at 1).
    EXPECT_EQ(image.header.mip_count, ExpectedMipCount(32u, 8u));
    ASSERT_EQ(image.mips.size(), image.header.mip_count);

    // Height must floor at 1 and stay there while width keeps halving.
    EXPECT_EQ(image.mips.back().width, 1u);
    EXPECT_EQ(image.mips.back().height, 1u);
    // Level 3 (0-indexed) should be 4x1: height already floored.
    ASSERT_GE(image.mips.size(), 4u);
    EXPECT_EQ(image.mips[3].width, 4u);
    EXPECT_EQ(image.mips[3].height, 1u);
}

TEST(LtexRoundTrip, GradientMip0RoundTripsExactly) {
    const std::filesystem::path source = TestTexturePath("gradient_16.png");
    ASSERT_TRUE(std::filesystem::exists(source)) << source.string();

    TempDirectory temp;
    const std::filesystem::path output = temp.path() / "gradient_16.ltex";
    ASSERT_TRUE(process_texture(source.string(), output.string()));

    const LtexImage image = ReadLtex(output);
    int w = 0, h = 0, c = 0;
    stbi_set_flip_vertically_on_load(false);
    unsigned char* png = stbi_load(source.string().c_str(), &w, &h, &c, 4);
    ASSERT_NE(png, nullptr);
    ASSERT_FALSE(image.mips.empty());
    ASSERT_EQ(image.mips.front().pixels.size(),
              static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    EXPECT_EQ(0,
              std::memcmp(image.mips.front().pixels.data(), png, image.mips.front().pixels.size()));
    stbi_image_free(png);
}

TEST(LtexRoundTrip, MaterialColorMipsFilterInLinearLight) {
    TempDirectory temp;
    const auto input = temp.path() / "contrast.png";
    const auto output = temp.path() / "contrast.ltex";
    const std::array<uint8_t, 16> pixels = {
        0, 0, 0, 255, 255, 255, 255, 255, 0, 0, 0, 255, 255, 255, 255, 255};
    ASSERT_NE(stbi_write_png(input.string().c_str(), 2, 2, 4, pixels.data(), 8), 0);
    ASSERT_EQ(Import({input.string(), output.string(), "--srgb"}), 0);
    const auto image = ReadLtex(output);
    ASSERT_EQ(image.mips.size(), 2u);
    for (std::size_t channel = 0; channel < 3; ++channel)
        EXPECT_NEAR(image.mips.back().pixels[channel], 188, 1);
    EXPECT_EQ(image.mips.back().pixels[3], 255);
    ASSERT_EQ(Import({input.string(), output.string(), "--linear"}), 0);
    const auto linear = ReadLtex(output);
    for (std::size_t channel = 0; channel < 3; ++channel)
        EXPECT_NEAR(linear.mips.back().pixels[channel], 128, 1);
}

TEST(LtexRoundTrip, NormalMipsStayLinearAndUnitLength) {
    TempDirectory temp;
    const auto input = temp.path() / "normal.png";
    const auto output = temp.path() / "normal.ltex";
    const std::array<uint8_t, 16> pixels = {
        255, 128, 128, 255, 128, 255, 128, 255, 255, 128, 128, 255, 128, 255, 128, 255};
    ASSERT_NE(stbi_write_png(input.string().c_str(), 2, 2, 4, pixels.data(), 8), 0);
    ASSERT_EQ(Import({input.string(), output.string(), "--normal-map"}), 0);
    const auto image = ReadLtex(output);
    ASSERT_EQ(image.mips.size(), 2u);
    const auto& normal = image.mips.back().pixels;
    EXPECT_NEAR(normal[0], 218, 1);
    EXPECT_NEAR(normal[1], 218, 1);
    EXPECT_NEAR(normal[2], 128, 1);
}

TEST(LtexRoundTrip, LeafCutoutUsesAuthoredOpacityRegardlessOfColor) {
    TempDirectory temp;
    const auto input = temp.path() / "albedo.png";
    const auto mask = temp.path() / "mask.png";
    const auto output = temp.path() / "leaf.ltex";
    // All-black leaf color must retain opaque portions of its authored mask.
    std::array<uint8_t, 8 * 8 * 4> pixels{};
    std::array<uint8_t, 8 * 8> opacity{};
    for (size_t i = 0; i < opacity.size(); ++i) {
        pixels[i * 4 + 3] = 255;
        opacity[i] = i % 8 < 4 ? 255 : 0;
    }
    ASSERT_NE(stbi_write_png(input.string().c_str(), 8, 8, 4, pixels.data(), 32), 0);
    ASSERT_NE(stbi_write_png(mask.string().c_str(), 8, 8, 1, opacity.data(), 8), 0);
    ASSERT_EQ(Import({input.string(), output.string(), "--alpha-mask", mask.string()}), 0);
    const auto image = ReadLtex(output);
    ASSERT_EQ(image.mips.size(), 4u);
    for (const auto& mip : image.mips) {
        if (mip.width == 1)
            continue; // A single texel cannot express half coverage with a binary cutoff.
        size_t covered = 0;
        for (size_t i = 3; i < mip.pixels.size(); i += 4)
            covered += mip.pixels[i] >= 128;
        EXPECT_EQ(covered, static_cast<size_t>(mip.width * mip.height / 2));
    }
    EXPECT_NE(Import({input.string(), output.string(), "--alpha-mask", "missing.png"}), 0);
}

TEST(LtexRoundTrip, InlineCutoutPreservesCoverageAtAuthoredThreshold) {
    TempDirectory temp;
    const auto input = temp.path() / "inline.png";
    const auto output = temp.path() / "inline.ltex";
    std::array<uint8_t, 8 * 8 * 4> pixels{};
    for (size_t i = 0; i < 64; ++i) {
        pixels[i * 4] = 100;
        pixels[i * 4 + 3] = i % 8 < 4 ? 230 : 30;
    }
    ASSERT_NE(stbi_write_png(input.string().c_str(), 8, 8, 4, pixels.data(), 32), 0);
    for (const auto cutoff : {"0.3", "0.75", "1"}) {
        ASSERT_EQ(Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", cutoff}), 0);
        const auto image = ReadLtex(output);
        ASSERT_EQ(image.mips.size(), 4u);
        EXPECT_TRUE(std::equal(
            image.mips.front().pixels.begin(), image.mips.front().pixels.end(), pixels.begin()));
        for (const auto& mip : image.mips) {
            if (mip.width == 1)
                continue; // Binary coverage has only zero/one choices at 1x1.
            size_t covered = 0;
            for (size_t i = 3; i < mip.pixels.size(); i += 4)
                covered += mip.pixels[i] >= std::stof(cutoff) * 255.0f;
            EXPECT_EQ(covered, std::stof(cutoff) == 1 ? 0u : mip.width * mip.height / 2);
        }
    }
    ASSERT_EQ(Import({input.string(), output.string(), "--alpha-cutoff", "0"}), 0);
    const auto zero = ReadLtex(output);
    EXPECT_GT(zero.mips.back().pixels[3], 0); // A zero threshold must not erase authored alpha.
}

TEST(LtexRoundTrip, InvalidInlineCutoffRetainsExistingOutput) {
    TempDirectory temp;
    const auto output = temp.path() / "existing.ltex";
    std::ofstream(output, std::ios::binary) << "previous valid generation";
    const auto input = TestTexturePath("gradient_16.png");
    for (const auto value : {"nan", "inf", "-0.01", "1.1", "0.5junk"})
        EXPECT_NE(Import({input.string(), output.string(), "--alpha-cutoff", value}), 0);
    for (const auto mode : {"--normal-map", "--linear"})
        EXPECT_NE(Import({input.string(), output.string(), mode, "--alpha-cutoff", "0.5"}), 0);
    std::ifstream file(output, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(file), {}), "previous valid generation");
}

TEST(LtexRoundTrip, OddCutoutRetainsCompiledBytesAcrossCoefficientPacking) {
    const TempDirectory temp;
    const auto input = temp.path() / "odd-cutout.png";
    const auto output = temp.path() / "odd-cutout.ltex";
    std::array<uint8_t, 9 * 7 * 4> pixels{};
    for (size_t i = 0; i < 9 * 7; ++i) {
        pixels[i * 4] = static_cast<uint8_t>(i * 17 + 3);
        pixels[i * 4 + 1] = static_cast<uint8_t>(i * 29 + 11);
        pixels[i * 4 + 2] = static_cast<uint8_t>(i * 43 + 23);
        pixels[i * 4 + 3] = static_cast<uint8_t>(i * 61 + 37);
    }
    ASSERT_NE(stbi_write_png(input.string().c_str(), 9, 7, 4, pixels.data(), 36), 0);
    ASSERT_EQ(Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", "0.35"}), 0);
    const auto bytes = FileBytes(output);
    // Pin the complete output from the original coefficient packer, including
    // mip dimensions and alpha. Alignment-safe copies must preserve every bit.
    ASSERT_EQ(bytes.size(), 329u);
    uint64_t checksum = 14695981039346656037ull;
    for (const char ch : bytes) {
        const auto byte = static_cast<unsigned char>(ch);
        checksum = (checksum ^ byte) * 1099511628211ull;
    }
    EXPECT_EQ(checksum, 4632687360821141353ull);
    ASSERT_EQ(Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", "0.35"}), 0);
    EXPECT_EQ(FileBytes(output), bytes);
}

TEST(LtexRoundTrip, InlineCutoffsRepeatExactV1BytesAndLeaveLegacyConversionsUnchanged) {
    namespace Fixture = Luminumbra::TestSupport::InlineTexture;
    const TempDirectory temp;
    const auto input = temp.path() / "inline.png";
    const auto mask = temp.path() / "mask.png";
    const auto output = temp.path() / "inline.ltex";
    const auto repeated = temp.path() / "repeated.ltex";
    ASSERT_NE(stbi_write_png(input.string().c_str(), 2, 2, 4, Fixture::kPixels.data(), 8), 0);
    const std::array<std::uint8_t, 4> opacity = {0, 64, 128, 255};
    ASSERT_NE(stbi_write_png(mask.string().c_str(), 2, 2, 1, opacity.data(), 2), 0);
    const auto expect_bytes = [&](const std::filesystem::path& path, std::uint8_t alpha) {
        const auto expected = Fixture::LtexBytes(alpha);
        const auto actual = FileBytes(path);
        ASSERT_EQ(actual.size(), expected.size());
        EXPECT_EQ(std::memcmp(actual.data(), expected.data(), expected.size()), 0);
    };
    for (const auto& sample : Fixture::kCutoffs) {
        SCOPED_TRACE(sample.argument);
        ASSERT_EQ(
            Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", sample.argument}),
            0);
        expect_bytes(output, sample.mip_alpha);
        // Interleave native, color and opacity-mask imports to catch option state leaking.
        ASSERT_TRUE(process_texture(input.string(), repeated.string()));
        expect_bytes(repeated, 112);
        ASSERT_EQ(Import({input.string(), repeated.string()}), 0);
        expect_bytes(repeated, 112);
        ASSERT_EQ(Import({input.string(), repeated.string(), "--srgb"}), 0);
        expect_bytes(repeated, 112);
        ASSERT_EQ(Import({input.string(), repeated.string(), "--alpha-mask", mask.string()}), 0);
        expect_bytes(repeated, 128);
        // The cutoff alone selects material filtering, even without an explicit --srgb.
        ASSERT_EQ(Import({input.string(), repeated.string(), "--alpha-cutoff", sample.argument}),
                  0);
        expect_bytes(repeated, sample.mip_alpha);
        EXPECT_EQ(FileBytes(output), FileBytes(repeated));
        ASSERT_EQ(
            Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", sample.argument}),
            0);
        expect_bytes(output, sample.mip_alpha);
        ASSERT_EQ(Import({input.string(),
                          repeated.string(),
                          "--alpha-mask",
                          mask.string(),
                          "--alpha-cutoff",
                          sample.argument}),
                  0);
        expect_bytes(repeated, sample.mip_alpha);
    }
}

TEST(LtexRoundTrip, LegacyConversionsMatchCommittedCompleteTextureBytesAfterCutoffs) {
    const TempDirectory temp;
    const auto output = temp.path() / "legacy.ltex";
    for (const auto stem : {"checker_16", "gradient_16", "framed_32x8"}) {
        SCOPED_TRACE(stem);
        const auto input = TestTexturePath((std::string(stem) + ".png").c_str());
        const auto reference = TestTexturePath((std::string(stem) + ".ltex").c_str());
        const auto expected = FileBytes(reference);
        ASSERT_FALSE(expected.empty());
        ASSERT_TRUE(process_texture(input.string(), output.string()));
        EXPECT_EQ(FileBytes(output), expected);
        ASSERT_EQ(Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", "0.75"}), 0);
        ASSERT_EQ(Import({input.string(), output.string()}), 0);
        EXPECT_EQ(FileBytes(output), expected);
    }
}
