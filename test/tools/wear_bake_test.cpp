// Detectors for the per-vertex wear bake: analytic expectations on cubes and
// creases, determinism and order invariance, hostile input, and the
// asset_processor --bake-wear output contract (LMS3 is LMSH plus wear bytes).
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/authoring/WearBake.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

int asset_processor_main(int argc, char* argv[]);

namespace {

using luminumbra::authoring::BakeWear;
using luminumbra::authoring::kWearBytesPerVertex;
using luminumbra::authoring::kWearMaxTriangles;
using luminumbra::authoring::kWearMeshMagic;
using luminumbra::authoring::WearTexel;

using Vec = std::array<float, 3>;

struct MeshData {
    std::vector<Vec> positions;
    std::vector<Vec> normals;
    std::vector<std::uint32_t> indices;
};

// A cube with flat shaded faces: 24 vertices, four per face.
MeshData Cube() {
    MeshData mesh;
    struct Face {
        Vec normal;
        Vec u;
        Vec v;
    };
    const auto faces = std::to_array<Face>({
        {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
        {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
        {{0, 1, 0}, {0, 0, 1}, {1, 0, 0}},
        {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
        {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},
        {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}},
    });
    for (const Face& f : faces) {
        const auto base = static_cast<std::uint32_t>(mesh.positions.size());
        for (const auto& [su, sv] : {std::pair{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}) {
            Vec p{};
            for (int k = 0; k < 3; ++k)
                p[k] =
                    f.normal[k] + static_cast<float>(su) * f.u[k] + static_cast<float>(sv) * f.v[k];
            mesh.positions.push_back(p);
            mesh.normals.push_back(f.normal);
        }
        for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
            mesh.indices.push_back(base + i);
    }
    return mesh;
}

void AppendGrid(MeshData& mesh, Vec origin, Vec du, Vec dv, Vec normal, int segments) {
    const auto base = static_cast<std::uint32_t>(mesh.positions.size());
    for (int j = 0; j <= segments; ++j)
        for (int i = 0; i <= segments; ++i) {
            Vec p{};
            for (int k = 0; k < 3; ++k)
                p[k] = origin[k] + static_cast<float>(i) * du[k] + static_cast<float>(j) * dv[k];
            mesh.positions.push_back(p);
            mesh.normals.push_back(normal);
        }
    const auto stride = static_cast<std::uint32_t>(segments + 1);
    for (std::uint32_t j = 0; j < static_cast<std::uint32_t>(segments); ++j)
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(segments); ++i) {
            const std::uint32_t a = base + j * stride + i;
            for (const std::uint32_t o : {0u, 1u, stride + 1u, 0u, stride + 1u, stride})
                mesh.indices.push_back(a + o);
        }
}

// Floor (z = 0, y in [0,4]) meeting a wall (y = 0, z in [0,4]) along the x axis;
// both normals face the room, so the crease is concave.
MeshData Crease() {
    MeshData mesh;
    AppendGrid(mesh, {-2, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, 4);
    AppendGrid(mesh, {-2, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 1, 0}, 4);
    return mesh;
}

std::vector<WearTexel> Bake(const MeshData& mesh) {
    return BakeWear(mesh.positions, mesh.normals, mesh.indices);
}

std::size_t Find(const MeshData& mesh, Vec p, std::size_t from = 0) {
    for (std::size_t i = from; i < mesh.positions.size(); ++i)
        if (mesh.positions[i] == p)
            return i;
    return mesh.positions.size();
}

TEST(WearBake, CubeCornersAreFullyConvexAndOpen) {
    const MeshData cube = Cube();
    const auto texels = Bake(cube);
    ASSERT_EQ(texels.size(), cube.positions.size());
    for (const WearTexel& t : texels) {
        EXPECT_EQ(t[0], 255);
        EXPECT_EQ(t[1], 0);
        EXPECT_EQ(t[2], 255);
    }
}

TEST(WearBake, VerticesAtOnePositionShareOneTexel) {
    const MeshData cube = Cube();
    const auto texels = Bake(cube);
    const std::size_t first = Find(cube, {1, 1, 1});
    ASSERT_LT(first, cube.positions.size());
    for (std::size_t i = first + 1; i < cube.positions.size(); ++i) {
        if (cube.positions[i] == cube.positions[first]) {
            EXPECT_EQ(texels[i], texels[first]);
        }
    }
}

TEST(WearBake, CreaseIsConcaveClosedAndCoplanarInteriorIsNeutral) {
    const MeshData crease = Crease();
    const auto texels = Bake(crease);
    const std::size_t seam = Find(crease, {0, 0, 0});
    const std::size_t floorInterior = Find(crease, {0, 2, 0});
    const std::size_t wallInterior = Find(crease, {0, 0, 3});
    ASSERT_LT(seam, crease.positions.size());
    ASSERT_LT(floorInterior, crease.positions.size());
    ASSERT_LT(wallInterior, crease.positions.size());

    EXPECT_EQ(texels[seam][0], 0);
    EXPECT_EQ(texels[seam][1], 255);
    EXPECT_LT(texels[seam][2], 230);

    EXPECT_EQ(texels[floorInterior][0], 0);
    EXPECT_EQ(texels[floorInterior][1], 0);
    EXPECT_EQ(texels[floorInterior][2], 255);
    EXPECT_EQ(texels[floorInterior][3], 128);
    EXPECT_EQ(texels[wallInterior][1], 0);
    EXPECT_EQ(texels[wallInterior][3], 128);
}

TEST(WearBake, FlippedWindingBakesTheSameValues) {
    MeshData crease = Crease();
    const auto reference = Bake(crease);
    for (std::size_t i = 0; i + 2 < crease.indices.size(); i += 3)
        std::swap(crease.indices[i + 1], crease.indices[i + 2]);
    EXPECT_EQ(Bake(crease), reference);
}

TEST(WearBake, RepeatedBakesAreByteIdentical) {
    const MeshData crease = Crease();
    const auto first = Bake(crease);
    const auto second = Bake(crease);
    ASSERT_EQ(first.size(), second.size());
    EXPECT_EQ(std::memcmp(first.data(), second.data(), first.size() * kWearBytesPerVertex), 0);
}

TEST(WearBake, ResultFollowsPositionNotVertexOrder) {
    const MeshData crease = Crease();
    const auto reference = Bake(crease);
    MeshData reversed;
    const auto count = static_cast<std::uint32_t>(crease.positions.size());
    for (std::uint32_t i = 0; i < count; ++i) {
        reversed.positions.push_back(crease.positions[count - 1 - i]);
        reversed.normals.push_back(crease.normals[count - 1 - i]);
    }
    for (const std::uint32_t index : crease.indices)
        reversed.indices.push_back(count - 1 - index);
    const auto shuffled = Bake(reversed);
    for (std::uint32_t i = 0; i < count; ++i)
        EXPECT_EQ(shuffled[count - 1 - i], reference[i]) << "vertex " << i;
}

TEST(WearBake, IsolatedAndDegenerateGeometryStaysNeutral) {
    MeshData mesh;
    mesh.positions = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {5, 5, 5}};
    mesh.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    mesh.indices = {0, 1, 2};
    const auto texels = Bake(mesh);
    ASSERT_EQ(texels.size(), 4u);
    EXPECT_EQ(texels[3], (WearTexel{0, 0, 255, 128}));
    EXPECT_EQ(texels[1][0], 0);
    EXPECT_EQ(texels[1][1], 0);
}

TEST(WearBake, RefusesMalformedAndOversizedInput) {
    MeshData mesh = Cube();
    auto badIndex = mesh;
    badIndex.indices.back() = 1000;
    EXPECT_THROW(Bake(badIndex), std::runtime_error);
    auto fewNormals = mesh;
    fewNormals.normals.pop_back();
    EXPECT_THROW(Bake(fewNormals), std::runtime_error);
    auto partial = mesh;
    partial.indices.pop_back();
    EXPECT_THROW(Bake(partial), std::runtime_error);
    MeshData huge;
    huge.positions = {{0, 0, 0}};
    huge.normals = {{0, 0, 1}};
    huge.indices.assign((kWearMaxTriangles + 1) * 3, 0);
    EXPECT_THROW(Bake(huge), std::runtime_error);
}

std::string Base64(const std::vector<unsigned char>& bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t b0 = bytes[i];
        const std::uint32_t b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        out.push_back(i + 1 < bytes.size() ? kAlphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < bytes.size() ? kAlphabet[triple & 0x3F] : '=');
    }
    return out;
}

void WriteGltf(const std::filesystem::path& path, const MeshData& mesh) {
    std::vector<unsigned char> buffer;
    const auto append = [&](const void* data, std::size_t length) {
        const std::size_t offset = buffer.size();
        buffer.resize(offset + length);
        std::memcpy(buffer.data() + offset, data, length);
        return offset;
    };
    std::vector<float> uvs(mesh.positions.size() * 2, 0.0f);
    std::vector<std::uint16_t> indices(mesh.indices.begin(), mesh.indices.end());
    const std::size_t positionOffset = append(mesh.positions.data(), mesh.positions.size() * 12);
    const std::size_t normalOffset = append(mesh.normals.data(), mesh.normals.size() * 12);
    const std::size_t uvOffset = append(uvs.data(), uvs.size() * 4);
    std::size_t indexOffset = append(indices.data(), indices.size() * 2);
    while (buffer.size() % 4 != 0)
        buffer.push_back(0);
    const std::size_t count = mesh.positions.size();
    std::ostringstream gltf;
    gltf << R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":)" << buffer.size()
         << R"(,"uri":"data:application/octet-stream;base64,)" << Base64(buffer) << R"("}],)"
         << R"("bufferViews":[{"buffer":0,"byteOffset":)" << positionOffset << R"(,"byteLength":)"
         << count * 12 << R"(},{"buffer":0,"byteOffset":)" << normalOffset << R"(,"byteLength":)"
         << count * 12 << R"(},{"buffer":0,"byteOffset":)" << uvOffset << R"(,"byteLength":)"
         << count * 8 << R"(},{"buffer":0,"byteOffset":)" << indexOffset << R"(,"byteLength":)"
         << indices.size() * 2 << R"(}],)"
         << R"("accessors":[{"bufferView":0,"componentType":5126,"count":)" << count
         << R"(,"type":"VEC3","min":[-2,-2,-2],"max":[2,2,2]},)"
         << R"({"bufferView":1,"componentType":5126,"count":)" << count << R"(,"type":"VEC3"},)"
         << R"({"bufferView":2,"componentType":5126,"count":)" << count << R"(,"type":"VEC2"},)"
         << R"({"bufferView":3,"componentType":5123,"count":)" << indices.size()
         << R"(,"type":"SCALAR"}],)"
         << R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},)"
         << R"("indices":3}]}],"nodes":[{"mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})";
    std::ofstream out(path);
    out << gltf.str();
}

std::vector<unsigned char> ReadAll(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::uint32_t U32(const std::vector<unsigned char>& bytes, std::size_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, 4);
    return value;
}

int RunTool(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "asset_processor");
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return asset_processor_main(static_cast<int>(argv.size()), argv.data());
}

class WearBakeTool : public testing::Test {
protected:
    void SetUp() override {
        m_dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_wear_bake_");
        m_input = m_dir / "cube.gltf";
        WriteGltf(m_input, Cube());
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(m_dir, error);
    }
    std::filesystem::path m_dir;
    std::filesystem::path m_input;
};

TEST_F(WearBakeTool, DefaultOutputStaysPlainLmsh) {
    const auto output = m_dir / "plain.lmesh";
    ASSERT_EQ(RunTool({m_input.string(), output.string()}), 0);
    const auto bytes = ReadAll(output);
    ASSERT_GE(bytes.size(), 28u);
    EXPECT_EQ(U32(bytes, 0), 0x48534d4cu);
    EXPECT_EQ(bytes.size(), 28u + 32u * U32(bytes, 4) + 4u * U32(bytes, 8));
}

TEST_F(WearBakeTool, BakeFlagAppendsWearBytesToTheLmshPayload) {
    const auto plain = m_dir / "plain.lmesh";
    const auto baked = m_dir / "baked.lmesh";
    ASSERT_EQ(RunTool({m_input.string(), plain.string()}), 0);
    ASSERT_EQ(RunTool({m_input.string(), baked.string(), "--bake-wear"}), 0);
    const auto a = ReadAll(plain);
    const auto b = ReadAll(baked);
    const std::uint32_t vertices = U32(a, 4);
    const std::uint32_t indexCount = U32(a, 8);
    ASSERT_EQ(U32(b, 0), kWearMeshMagic);
    ASSERT_EQ(b.size(), a.size() + 4u * vertices);
    // Everything after the magic matches the plain mesh, so LMSH readers can
    // reuse the geometry and old meshes never change.
    EXPECT_TRUE(std::equal(a.begin() + 4, a.end(), b.begin() + 4));
    const std::size_t wearOffset = 28u + 32u * vertices + 4u * indexCount;
    for (std::uint32_t v = 0; v < vertices; ++v) {
        EXPECT_EQ(b[wearOffset + 4 * v + 0], 255) << "convex " << v;
        EXPECT_EQ(b[wearOffset + 4 * v + 1], 0) << "concave " << v;
        EXPECT_EQ(b[wearOffset + 4 * v + 2], 255) << "cavity " << v;
    }
}

TEST_F(WearBakeTool, BakedOutputIsReproducible) {
    const auto first = m_dir / "first.lmesh";
    const auto second = m_dir / "second.lmesh";
    ASSERT_EQ(RunTool({m_input.string(), first.string(), "--bake-wear"}), 0);
    ASSERT_EQ(RunTool({m_input.string(), second.string(), "--bake-wear"}), 0);
    EXPECT_EQ(ReadAll(first), ReadAll(second));
}

TEST_F(WearBakeTool, EveryEmittedLodCarriesItsOwnBake) {
    const auto output = m_dir / "lods.lmesh";
    ASSERT_EQ(RunTool({m_input.string(), output.string(), "--bake-wear", "--emit-lods"}), 0);
    for (const char* name : {"lods.lmesh", "lods.lod1.lmesh", "lods.lod2.lmesh"}) {
        const auto bytes = ReadAll(m_dir / name);
        ASSERT_GE(bytes.size(), 28u) << name;
        EXPECT_EQ(U32(bytes, 0), kWearMeshMagic) << name;
        EXPECT_EQ(bytes.size(), 28u + 36u * U32(bytes, 4) + 4u * U32(bytes, 8)) << name;
    }
}

} // namespace
