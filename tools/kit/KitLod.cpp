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
static_assert(sizeof(LodVertex) == 40);

// Projected diameter in pixels at each nominal switch. The first entry is
// the full-resolution reference. Triangle percentages are acceptance limits.
constexpr std::array<unsigned, Authoring::kStaticPropLodCount> kSwitchPixels{0, 200, 100, 50, 25};
constexpr std::array<unsigned, 4> kTrianglePercent{100, 60, 35, 20};
constexpr std::array<float, 5> kAttributeWeights{1, 1, 1, 10, 10};

std::size_t TriangleLimit(std::size_t total, std::size_t level) {
    if (level == 4)
        return Authoring::kLod4MaxTriangles;
    const auto limit = static_cast<std::uint64_t>(total) * kTrianglePercent[level] / 100;
    return std::max<std::size_t>(1, static_cast<std::size_t>(limit));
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

std::vector<unsigned char> BoundaryLocks(const Edges& boundary, std::size_t count) {
    std::vector<unsigned char> locks(count);
    for (const auto& edge : boundary) {
        locks[edge.first.first] = locks[edge.first.second] = 1;
    }
    return locks;
}

std::size_t SimplifyLocked(std::span<const LodVertex> vertices,
                           std::span<const std::uint32_t> indices,
                           std::span<const unsigned char> locks,
                           std::span<std::uint32_t> output,
                           std::size_t target,
                           float limit,
                           unsigned options,
                           float& error) {
    // Border locking alone cannot distinguish both sides of a split seam.
    options |= meshopt_SimplifyLockBorder | meshopt_SimplifySparse;
    return meshopt_simplifyWithAttributes(output.data(),
                                          indices.data(),
                                          indices.size(),
                                          vertices.front().pos,
                                          vertices.size(),
                                          sizeof(LodVertex),
                                          vertices.front().norm,
                                          sizeof(LodVertex),
                                          kAttributeWeights.data(),
                                          kAttributeWeights.size(),
                                          locks.data(),
                                          target,
                                          limit,
                                          options,
                                          &error);
}

struct Mesh {
    std::vector<LodVertex> vertices;
    std::vector<std::uint32_t> indices;
};

struct Step {
    std::vector<std::uint32_t> indices;
    double cumulativeM = 0;
};

struct Draw {
    std::vector<LodVertex> vertices;
    Step current;
    Edges boundary;
    std::vector<unsigned char> locks;
    int material = -1;
};

Draw Weld(std::span<const LodVertex> vertices,
          std::span<const std::uint32_t> indices,
          std::size_t vertexStart,
          int material) {
    Draw draw;
    draw.material = material;
    auto& local = draw.current.indices;
    local.assign(indices.begin(), indices.end());
    for (auto& index : local)
        index -= static_cast<std::uint32_t>(vertexStart);

    // Weld complete attribute tuples within this draw. UV islands, hard normals,
    // wind phases, growth orders and adjacent material draws must remain independent.
    std::vector<unsigned int> remap(vertices.size());
    const auto count = meshopt_generateVertexRemap(remap.data(),
                                                   local.data(),
                                                   local.size(),
                                                   vertices.data(),
                                                   vertices.size(),
                                                   sizeof(LodVertex));
    draw.vertices.resize(count);
    meshopt_remapVertexBuffer(
        draw.vertices.data(), vertices.data(), vertices.size(), sizeof(LodVertex), remap.data());
    meshopt_remapIndexBuffer(local.data(), local.data(), local.size(), remap.data());
    draw.boundary = Boundary(local);
    draw.locks = BoundaryLocks(draw.boundary, count);
    return draw;
}

bool Simplify(const Draw& draw, double limit, Step& step) {
    const auto& source = draw.current;
    const auto& vertices = draw.vertices;
    const double remaining = limit - source.cumulativeM;
    if (remaining < 0)
        return false;
    step.indices.resize(source.indices.size());
    // Let error stop simplification, keeping at least one triangle per draw.
    // If a weighted quadric underestimates surface drift, tighten the request
    // against the same input. Never accumulate a rejected attempt.
    double target = remaining;
    for (int attempt = 0; attempt < 8; ++attempt) {
        float cost = 0;
        const auto count = SimplifyLocked(vertices,
                                          source.indices,
                                          draw.locks,
                                          step.indices,
                                          3,
                                          static_cast<float>(target),
                                          meshopt_SimplifyErrorAbsolute,
                                          cost);
        if (!std::isfinite(cost) || cost < 0) {
            std::cerr << "kit.lod.budget: invalid collapse cost\n";
            return false;
        }
        if (count == source.indices.size())
            break;
        if (count > 0) {
            const auto result = std::span(step.indices).first(count);
            if (Boundary(result) != draw.boundary) {
                std::cerr << "kit.lod.boundary: changed border or seam\n";
                return false;
            }
            const double delta = MeasureDeviation(vertices, source.indices, result);
            if (!std::isfinite(delta))
                return false;
            step.cumulativeM = source.cumulativeM + delta;
            if (step.cumulativeM <= limit) {
                step.indices.resize(count);
                return true;
            }
        }
        target *= 0.5;
    }
    step = source;
    return true;
}

void Append(const Draw& draw, Mesh& mesh, LodMeasurement& measurement) {
    const auto& vertices = draw.vertices;
    auto result = draw.current.indices;
    const auto count = result.size();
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
    measurement.draws.push_back({mesh.vertices.size(), mesh.indices.size(), draw.material});
    measurement.maxDeviationM = std::max(measurement.maxDeviationM, draw.current.cumulativeM);
}

bool GenerateLevel(
    std::vector<Draw>& draws, std::size_t level, double diameter, LodBuild& build, Mesh& mesh) {
    auto& measurement = build.levels[level];
    const double onePixel = diameter / kSwitchPixels[level];
    const auto cap = TriangleLimit(build.levels[0].triangles, level);
    std::vector<Step> steps(draws.size());
    // Only ordinary world props may spend a second pixel to meet the cap.
    // Retry all draws from the last accepted level with a shared error limit,
    // so a small locked draw can use the slack of any more reducible draw.
    for (unsigned pixels = 1; pixels <= build.pixelLimit; ++pixels) {
        const double limit = onePixel * pixels;
        if (build.authoredDeviationM > limit)
            continue;
        measurement.triangles = 0;
        for (std::size_t i = 0; i < draws.size(); ++i) {
            if (!Simplify(draws[i], limit, steps[i]))
                return false;
            measurement.triangles += steps[i].indices.size() / 3;
        }
        if (measurement.triangles > cap)
            continue;

        // Authored overrides have independent materials and UVs. The generated
        // suffix starts on LOD0's atlas, with the last declared error as a floor.
        measurement.maxDeviationM = build.authoredDeviationM;
        for (std::size_t i = 0; i < draws.size(); ++i) {
            draws[i].current = std::move(steps[i]);
            Append(draws[i], mesh, measurement);
        }
        measurement.errorPpm =
            static_cast<std::uint32_t>(std::ceil(measurement.maxDeviationM * 1'000'000 / diameter));
        return true;
    }
    std::cerr << "kit.lod.budget: LOD" << level << " cannot meet " << cap << " triangles at "
              << onePixel * build.pixelLimit << " m with locked boundaries\n";
    return false;
}
} // namespace

bool SimplifyGrowth(std::span<const LodVertex> vertices,
                    std::span<const std::uint32_t> indices,
                    std::size_t target,
                    std::vector<std::uint32_t>& result,
                    float& error) {
    // The budget path has already welded complete tuples. Retain the indexed
    // boundaries on both sides of each split, just as for generated levels.
    const auto boundary = Boundary(indices);
    const auto locks = BoundaryLocks(boundary, vertices.size());
    result.resize(indices.size());
    const auto count = SimplifyLocked(vertices, indices, locks, result, target, 0.10f, 0, error);
    result.resize(count);
    return count > 0 && std::isfinite(error) && error >= 0 && Boundary(result) == boundary;
}

std::array<float, 4> StaticMeshSphere(std::span<const LodVertex> vertices,
                                      std::span<const std::uint32_t> indices) {
    // Match the compiled header exactly, ignoring unused GLB vertices.
    const auto& first = vertices[indices.empty() ? 0 : indices.front()];
    std::array<float, 3> low{first.pos[0], first.pos[1], first.pos[2]};
    auto high = low;
    const auto count = indices.empty() ? vertices.size() : indices.size();
    for (std::size_t i = 0; i < count; ++i) {
        const auto& vertex = vertices[indices.empty() ? i : indices[i]];
        for (std::size_t axis = 0; axis < 3; ++axis) {
            low[axis] = std::min(low[axis], vertex.pos[axis]);
            high[axis] = std::max(high[axis], vertex.pos[axis]);
        }
    }
    std::array<float, 4> sphere{};
    for (std::size_t axis = 0; axis < 3; ++axis)
        sphere[axis] = (low[axis] + high[axis]) / 2.0f;
    const float dx = high[0] - sphere[0];
    const float dy = high[1] - sphere[1];
    const float dz = high[2] - sphere[2];
    sphere[3] = std::sqrt(dx * dx + dy * dy + dz * dz);
    return sphere;
}

bool GenerateLods(const std::string& basePath,
                  std::span<const LodVertex> vertices,
                  std::span<const std::uint32_t> indices,
                  std::span<const LodPrimitive> primitives,
                  LodBuild& build) {
    if (build.firstGenerated == 0 || vertices.empty() || indices.empty() ||
        indices.size() % 3 != 0 || primitives.empty())
        return false;
    build.levels[0].triangles = indices.size() / 3;
    if (build.firstGenerated >= build.levels.size())
        return true;
    const double diameter = 2.0 * StaticMeshSphere(vertices, indices)[3];
    if (!std::isfinite(diameter) || diameter <= 0) {
        std::cerr << "kit.lod.budget: invalid bounding sphere\n";
        return false;
    }

    std::vector<Draw> draws;
    draws.reserve(primitives.size());
    std::size_t vertexStart = 0;
    std::size_t indexStart = 0;
    for (const auto& primitive : primitives) {
        draws.push_back(Weld(vertices.subspan(vertexStart, primitive.vertexEnd - vertexStart),
                             indices.subspan(indexStart, primitive.indexEnd - indexStart),
                             vertexStart,
                             primitive.material));
        vertexStart = primitive.vertexEnd;
        indexStart = primitive.indexEnd;
    }

    std::array<Mesh, Authoring::kStaticPropLodCount> meshes;
    for (auto level = build.firstGenerated; level < meshes.size(); ++level)
        if (!GenerateLevel(draws, level, diameter, build, meshes[level]))
            return false;

    for (auto level = build.firstGenerated; level < meshes.size(); ++level) {
        const auto path = Rendering::LodMeshPath(basePath, static_cast<int>(level));
        auto surface = build.surface;
        if (surface.maps.roles)
            surface.maps.generated_level = static_cast<std::uint32_t>(level);
        if (!WriteStaticMesh(
                path, meshes[level].vertices, meshes[level].indices, build.streams, surface))
            return false;
        std::cout << "LOD" << level << ": " << build.levels[level].triangles << " triangles, error "
                  << build.levels[level].maxDeviationM << " m\n";
    }
    return true;
}
} // namespace Luminumbra::Kit
