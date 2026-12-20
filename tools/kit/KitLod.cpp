#include "KitLod.h"

#include "luminumbra_client/rendering/TreeLod.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <utility>

namespace Luminumbra::Kit {
namespace {
static_assert(MESHOPTIMIZER_VERSION == 220, "Review the kit LOD version and byte vector");
static_assert(sizeof(LodVertex) == 36);

struct Budget {
    std::size_t percent;
    std::uint32_t errorPpm;
};

constexpr auto kBudgets =
    std::to_array<Budget>({{100, 0}, {60, 5000}, {35, 10000}, {20, 20000}, {20, 20000}});
static_assert(kBudgets.size() == Authoring::kStaticPropLodCount);

std::size_t Target(std::size_t triangles, std::size_t total, std::size_t level) {
    // Split the part-wide cap proportionally in integer arithmetic. Rounding each
    // draw down preserves the existing LOD3 bytes when the cap does not bind.
    const auto count = static_cast<std::uint64_t>(triangles);
    auto target = count * kBudgets[level].percent / 100;
    if (level == 4)
        target = std::min(target, count * Authoring::kLod4MaxTriangles / total);
    return std::max<std::size_t>(1, static_cast<std::size_t>(target));
}

// Cancel opposite directed edge uses in index space. Two positions on opposite UV
// islands may coincide, so a geometric border lock alone would be insufficient.
using Edges = std::map<std::pair<std::uint32_t, std::uint32_t>, int>;
Edges Boundary(std::span<const std::uint32_t> indices) {
    Edges edges;
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        for (std::size_t j = 0; j < 3; ++j) {
            auto a = indices[i + j];
            auto b = indices[i + (j + 1) % 3];
            const auto key = std::minmax(a, b);
            auto [it, inserted] = edges.try_emplace(key, 0);
            it->second += a < b ? 1 : -1;
            if (!inserted && it->second == 0)
                edges.erase(it);
        }
    }
    return edges;
}

struct Mesh {
    std::vector<LodVertex> vertices;
    std::vector<std::uint32_t> indices;
};

bool Append(std::span<const LodVertex> vertices,
            std::span<const std::uint32_t> indices,
            const Edges& boundary,
            const std::vector<unsigned char>& locks,
            int material,
            std::size_t level,
            std::size_t target,
            Mesh& mesh,
            LodMeasurement& measurement) {
    const auto budget = kBudgets[level];
    std::vector<std::uint32_t> result(indices.size());
    float error = 0;
    // No attribute penalty: the reported error is geometric. Retained vertices
    // keep all original attribute bytes. Each level starts at the same source.
    const auto count =
        meshopt_simplifyWithAttributes(result.data(),
                                       indices.data(),
                                       indices.size(),
                                       vertices.front().pos,
                                       vertices.size(),
                                       sizeof(LodVertex),
                                       nullptr,
                                       0,
                                       nullptr,
                                       0,
                                       locks.data(),
                                       target * 3,
                                       static_cast<float>(budget.errorPpm) / 1'000'000.0f,
                                       meshopt_SimplifyLockBorder | meshopt_SimplifySparse,
                                       &error);
    result.resize(count);
    if (count == 0 || !std::isfinite(error) || error < 0 ||
        static_cast<double>(error) * 1'000'000 > budget.errorPpm) {
        std::cerr << "kit.lod.budget: invalid geometry or excessive error at LOD" << level << '\n';
        return false;
    }
    if (Boundary(result) != boundary) {
        std::cerr << "kit.lod.boundary: changed border or seam at LOD" << level << '\n';
        return false;
    }

    const auto ppm = static_cast<std::uint32_t>(std::ceil(static_cast<double>(error) * 1'000'000));
    measurement.errorPpm = std::max(measurement.errorPpm, ppm);
    meshopt_optimizeVertexCache(result.data(), result.data(), count, vertices.size());
    const auto base = mesh.vertices.size();
    mesh.vertices.resize(base + vertices.size());
    const auto kept = meshopt_optimizeVertexFetch(mesh.vertices.data() + base,
                                                  result.data(),
                                                  count,
                                                  vertices.data(),
                                                  vertices.size(),
                                                  sizeof(LodVertex));
    mesh.vertices.resize(base + kept);
    for (auto index : result)
        mesh.indices.push_back(static_cast<std::uint32_t>(base + index));
    measurement.draws.push_back({mesh.vertices.size(), mesh.indices.size(), material});
    return true;
}

using Variants = std::array<Mesh, kBudgets.size()>;

bool Simplify(std::span<const LodVertex> vertices,
              std::span<const std::uint32_t> indices,
              std::span<const LodPrimitive> primitives,
              LodBuild& build,
              Variants& meshes,
              std::span<const LodPrimitive> previous = {}) {
    const auto first = previous.empty() ? build.firstGenerated : meshes.size() - 1;
    std::size_t vertexStart = 0;
    std::size_t indexStart = 0;
    for (std::size_t i = 0; i < primitives.size(); ++i) {
        const auto& primitive = primitives[i];
        const auto localVertices = vertices.subspan(vertexStart, primitive.vertexEnd - vertexStart);
        const auto source = indices.subspan(indexStart, primitive.indexEnd - indexStart);
        std::vector<std::uint32_t> localIndices(source.begin(), source.end());
        for (auto& index : localIndices)
            index -= static_cast<std::uint32_t>(vertexStart);
        const auto boundary = Boundary(localIndices);
        std::vector<unsigned char> locks(localVertices.size());
        for (const auto& edge : boundary)
            locks[edge.first.first] = locks[edge.first.second] = 1;
        for (auto level = first; level < meshes.size(); ++level) {
            auto target = Target(source.size() / 3, build.levels[0].triangles, level);
            if (!previous.empty()) {
                // On retry, reserve what the remaining draws actually needed.
                // Spend any deficit on earlier reducible draws in source order.
                const auto remaining = (previous.back().indexEnd - previous[i].indexEnd) / 3;
                const auto reserved = remaining + meshes[level].indices.size() / 3;
                const auto cap = Authoring::kLod4MaxTriangles;
                target = std::min(target, cap - std::min(reserved, cap - 1));
            }
            if (!Append(localVertices,
                        localIndices,
                        boundary,
                        locks,
                        primitive.material,
                        level,
                        target,
                        meshes[level],
                        build.levels[level]))
                return false;
        }
        vertexStart = primitive.vertexEnd;
        indexStart = primitive.indexEnd;
    }

    return true;
}
} // namespace

bool GenerateLods(const std::string& basePath,
                  std::span<const LodVertex> vertices,
                  std::span<const std::uint32_t> indices,
                  std::span<const LodPrimitive> primitives,
                  LodBuild& build) {
    if (indices.empty() || indices.size() % 3 != 0 || primitives.empty())
        return false;
    build.levels[0].triangles = indices.size() / 3;
    if (build.firstGenerated >= kBudgets.size())
        return true;

    Variants meshes;
    if (!Simplify(vertices, indices, primitives, build, meshes))
        return false;
    // A small locked island may exceed its proportional share even when another
    // primitive can absorb the difference. Retry only the tail, once, from LOD0.
    if (meshes.back().indices.size() / 3 > Authoring::kLod4MaxTriangles && primitives.size() > 1) {
        const auto previous = std::move(build.levels.back().draws);
        build.levels.back() = {};
        meshes.back() = {};
        if (!Simplify(vertices, indices, primitives, build, meshes, previous))
            return false;
    }

    // The simplifier may stop early at a lock or error bound. Check the actual
    // combined draw count before writing any variant, including small islands.
    for (auto level = build.firstGenerated; level < meshes.size(); ++level) {
        auto& measurement = build.levels[level];
        measurement.triangles = meshes[level].indices.size() / 3;
        const auto total = build.levels[0].triangles;
        const auto limit = level == 4 ? Authoring::kLod4MaxTriangles : Target(total, total, level);
        if (!measurement.triangles || measurement.triangles > limit) {
            std::cerr << "kit.lod.budget: LOD" << level << " needs " << measurement.triangles
                      << " triangles, limit " << limit << " at " << kBudgets[level].errorPpm
                      << " ppm with locked boundaries\n";
            return false;
        }
    }
    for (auto level = build.firstGenerated; level < meshes.size(); ++level) {
        const auto path = Rendering::LodMeshPath(basePath, static_cast<int>(level));
        if (!WriteStaticMesh(path, meshes[level].vertices, meshes[level].indices, build.windStream))
            return false;
        std::cout << "LOD" << level << ": " << build.levels[level].triangles << " triangles, error "
                  << build.levels[level].errorPpm << " ppm\n";
    }
    return true;
}
} // namespace Luminumbra::Kit
