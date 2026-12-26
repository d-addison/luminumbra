#include "synthetic_mesh_fixture.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

#include <array>
#include <cstdint>
#include <fstream>

namespace luminumbra::test {

void WriteHeldCard(const std::filesystem::path& directory) {
    using namespace Luminumbra::Authoring;
    using Luminumbra::Rendering::Vertex;
    const LMeshHeader header{kLMeshWindMagic, 4, 6, {0, 0, 0, 1.5f}};
    const auto vertices = std::to_array<Vertex>({{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                                                 {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                                                 {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                                                 {{-1, 1, 0}, {0, 0, 1}, {0, 1}}});
    const auto indices = std::to_array<std::uint32_t>({0, 1, 2, 0, 2, 3});
    std::array<WindWeights, 4> wind{};
    wind.fill({255, 0, 0, 0});
    std::ofstream file((directory / "held.lmesh").string(), std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    const auto write = [&](const auto& data) {
        file.write(reinterpret_cast<const char*>(&data), sizeof(data));
    };
    write(header);
    write(vertices);
    write(indices);
    write(wind);
    file.close();
    std::ofstream manifest((directory / "kit.lods.json").string());
    manifest.exceptions(std::ios::failbit | std::ios::badbit);
    manifest << R"({"schema":"luminumbra.kit_lods.v1","parts":{"held":[)"
                R"({"level":0,"mesh":"held.lmesh","detail_role":"held"}]}})";
    manifest.close();
}

void WriteTwoBoneMesh(const std::filesystem::path& path, bool withLods, bool withMorph) {
    using namespace luminumbra::animation;
    const auto version = withLods ? kLms2LodVersion : kLms2Version;
    const Lms2Header header{.version = withMorph ? kLms2MorphVersion : version,
                            .vertexCount = 4,
                            .indexCount = 6,
                            .jointCount = 2,
                            .boundingSphere = {4, 0, 0, 1.5f}};
    // Different blends on the two edges make both palette entries observable.
    constexpr std::array<SkinnedVertexData, 4> vertices{{
        {{3, -1, 0}, {0, 0, 1}, {0, 0}, {0, 1, 0, 0}, {223, 32, 0, 0}},
        {{5, -1, 0}, {0, 0, 1}, {1, 0}, {1, 0, 0, 0}, {191, 64, 0, 0}},
        {{5, 1, 0}, {0, 0, 1}, {1, 1}, {1, 0, 0, 0}, {191, 64, 0, 0}},
        {{3, 1, 0}, {0, 0, 1}, {0, 1}, {0, 1, 0, 0}, {223, 32, 0, 0}},
    }};
    constexpr std::array indices{0u, 1u, 2u, 0u, 2u, 3u};
    constexpr std::array joints{Lms2Joint{.nameHash = HashJointName("root")},
                                Lms2Joint{.nameHash = HashJointName("wing"), .parentIndex = 0}};
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    const auto write = [&](const auto& data) {
        file.write(reinterpret_cast<const char*>(&data), sizeof(data));
    };
    write(header);
    write(vertices);
    write(indices);
    write(joints);
    if (withLods) {
        write(std::to_array<uint32_t>({0, 4}));
        const auto triangle = std::to_array<uint32_t>({0, 1, 2});
        for (int level = 1; level <= 3; ++level) {
            write(std::to_array<uint32_t>({1, 3, 3, 0}));
            for (const auto index : triangle) {
                auto vertex = vertices[index];
                vertex.joints[0] = vertex.joints[1] = 0;
                vertex.weights[0] = 255;
                vertex.weights[1] = 0;
                write(vertex);
            }
            write(triangle);
        }
    }
    if (withMorph) {
        if (!withLods) {
            write(std::to_array<uint32_t>({UINT32_MAX, 1}));
        }
        write(uint32_t{1});
        SkinMorphTarget target{};
        target.name.front() = 'x';
        write(target);
        // Each coarser triangle has its own deltas, distinct from the full quad.
        for (int level = 0; level < (withLods ? 4 : 1); ++level) {
            MorphDelta delta{};
            delta.position.front() = level == 0 ? .5f : -.5f;
            for (int vertex = 0; vertex < (level == 0 ? 4 : 3); ++vertex) {
                write(delta);
            }
        }
    }
    file.close();
}

} // namespace luminumbra::test
