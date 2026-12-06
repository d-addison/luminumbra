#include "FarVolumeRenderMesh.h"

#include "luminumbra_common/world/FarVolumeRuntime.h"

#include <cmath>
#include <glm/common.hpp>
#include <limits>
#include <memory_resource>
#include <meshoptimizer.h>
#include <new>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
bool SourceMetadata(const World::FarVolumeMesh& source) {
    World::FarTileKey key;
    if (!World::ToFarTileKey(source.request.key, key))
        return false;
    const auto tier = World::FarTierAt(key.tier);
    if (!tier)
        return false;
    const auto edge = static_cast<std::int64_t>(tier->tile_edge_meters);
    const auto brick = static_cast<std::int64_t>(tier->brick_edge_meters);
    const auto& span = source.request.span;
    if (span.min_y <= -World::kFarVolumeExactCoordinateLimitMeters ||
        span.max_y >= World::kFarVolumeExactCoordinateLimitMeters || span.min_y >= span.max_y ||
        span.min_y % brick != 0 || span.max_y % brick != 0)
        return false;
    if (!FarTileOriginOnLattice(source.origin_meters, double(edge)) ||
        double(span.max_y - span.min_y) > 65535.0 * (double(edge) / kFarTileVerticalDivisor))
        return false;
    return source.origin_meters ==
               World::FarVolumePosition{key.tx * edge, span.min_y, key.tz * edge} &&
           source.sampled_max_meters ==
               World::FarVolumePosition{key.tx * edge + edge, span.max_y, key.tz * edge + edge} &&
           (source.content == World::FarVolumeContent::Air ||
            source.content == World::FarVolumeContent::Solid ||
            source.content == World::FarVolumeContent::Mixed);
}
} // namespace

std::uint64_t FarVolumeRenderRetainedBytes(const FarVolumeRenderMesh& mesh) {
    return static_cast<std::uint64_t>(mesh.vertices.capacity()) * sizeof(FarTileVertex) +
           static_cast<std::uint64_t>(mesh.indices.capacity()) * sizeof(std::uint32_t);
}

bool AdaptFarVolumeRenderMesh(const World::FarVolumeMesh& source,
                              std::uint64_t max_buffer_bytes,
                              const World::FarVolumeMemory& memory,
                              FarVolumeRenderMesh& output,
                              FarVolumeRenderError* error) {
    const auto fail = [error](FarVolumeRenderError value) {
        if (error)
            *error = value;
        return false;
    };
    World::FarVolumeMemoryScope scope(memory, true);
    if (!memory.pool || !scope.valid())
        return fail(FarVolumeRenderError::InvalidMemory);
    if (!SourceMetadata(source) || source.indices.size() % 3 != 0 ||
        source.indices.size() > std::numeric_limits<std::uint32_t>::max() ||
        source.vertices.size() > std::numeric_limits<std::uint32_t>::max() ||
        (source.vertices.empty() != source.indices.empty()) ||
        (source.content != World::FarVolumeContent::Mixed && !source.vertices.empty()))
        return fail(FarVolumeRenderError::InvalidSource);
    if (source.vertices.size() > max_buffer_bytes / sizeof(FarTileVertex))
        return fail(FarVolumeRenderError::ByteLimit);
    const auto vertex_bytes =
        static_cast<std::uint64_t>(source.vertices.size()) * sizeof(FarTileVertex);
    if (source.indices.size() > (max_buffer_bytes - vertex_bytes) / sizeof(std::uint32_t))
        return fail(FarVolumeRenderError::ByteLimit);
    const auto dimensions = World::FarTierAt(source.request.key.tier);
    if (!dimensions)
        return fail(FarVolumeRenderError::InvalidSource);
    const double edge = dimensions->tile_edge_meters;
    for (const auto& vertex : source.vertices) {
        FarTileVertex encoded;
        if (!EncodeFarTileVertex(vertex.position, vertex.normal, vertex.material, edge, encoded) ||
            vertex.position[1] > double(source.request.span.max_y - source.request.span.min_y) ||
            vertex.position[0] > edge || vertex.position[2] > edge)
            return fail(FarVolumeRenderError::InvalidSource);
    }
    for (const auto index : source.indices)
        if (index >= source.vertices.size())
            return fail(FarVolumeRenderError::InvalidSource);
    try {
        FarVolumeRenderMesh candidate;
        candidate.request = source.request;
        candidate.origin_meters = source.origin_meters;
        candidate.sampled_max_meters = source.sampled_max_meters;
        candidate.content = source.content;
        candidate.terrain_content = source.content;
        candidate.terrain_indices = source.indices.size();
        if (!World::FarVolumeReserveCharged(candidate.vertices,
                                            source.vertices.size(),
                                            source.vertices.size(),
                                            scope.output()) ||
            !World::FarVolumeReserveCharged(
                candidate.indices, source.indices.size(), source.indices.size(), scope.output()))
            return fail(FarVolumeRenderError::AllocationFailure);
        if (FarVolumeRenderRetainedBytes(candidate) > max_buffer_bytes)
            return fail(FarVolumeRenderError::ByteLimit);
        FarVolumeRenderBounds bounds{Vec3{0.0f}, Vec3{0.0f}};
        bool has_bounds = false;
        for (const auto& vertex : source.vertices) {
            FarTileVertex encoded;
            if (!EncodeFarTileVertex(
                    vertex.position, vertex.normal, vertex.material, edge, encoded))
                return fail(FarVolumeRenderError::InvalidSource);
            candidate.vertices.push_back(encoded);
            const auto position = DecodeFarTilePosition(encoded, edge);
            if (has_bounds) {
                bounds.min = glm::min(bounds.min, position);
                bounds.max = glm::max(bounds.max, position);
            } else {
                bounds = FarVolumeRenderBounds{position, position};
                has_bounds = true;
            }
        }
        if (has_bounds)
            candidate.bounds = bounds;
        candidate.indices.insert(
            candidate.indices.end(), source.indices.begin(), source.indices.end());
        if (!candidate.indices.empty()) {
            // v0.22 cache scratch: 12*V + 8*I + 5*(I/3) bytes, including the
            // in-place index copy. Admit before its internal allocations; no global
            // allocator override, so concurrent builders keep independent charges.
            const auto count = std::uint64_t(candidate.indices.size());
            const auto vertices = std::uint64_t(candidate.vertices.size());
            constexpr auto maximum =
                std::min(std::numeric_limits<std::uint64_t>::max(),
                         std::uint64_t(std::numeric_limits<std::size_t>::max()));
            if (vertices > maximum / 12 || count > (maximum - vertices * 12) / 10)
                return fail(FarVolumeRenderError::AllocationFailure);
            {
                World::FarVolumeMemoryLease scratch(*memory.pool);
                if (!scratch.TryCharge(vertices * 12 + count * 8 + (count / 3) * 5))
                    return fail(FarVolumeRenderError::AllocationFailure);
                meshopt_optimizeVertexCache(candidate.indices.data(),
                                            candidate.indices.data(),
                                            candidate.indices.size(),
                                            candidate.vertices.size());
            }
            // No overdraw optimization: the ladder has no view-independent clustering.
            std::pmr::vector<unsigned int> remap(scope.resource());
            remap.resize(candidate.vertices.size());
            auto next = meshopt_optimizeVertexFetchRemap(remap.data(),
                                                         candidate.indices.data(),
                                                         candidate.indices.size(),
                                                         candidate.vertices.size());
            // Preserve unused source vertices as a stable suffix, without deduplication.
            for (auto& index : remap) {
                if (index == std::numeric_limits<unsigned int>::max())
                    index = static_cast<unsigned int>(next++);
            }
            std::pmr::vector<FarTileVertex> reordered(scope.resource());
            reordered.resize(candidate.vertices.size());
            meshopt_remapVertexBuffer(reordered.data(),
                                      candidate.vertices.data(),
                                      candidate.vertices.size(),
                                      sizeof(FarTileVertex),
                                      remap.data());
            meshopt_remapIndexBuffer(candidate.indices.data(),
                                     candidate.indices.data(),
                                     candidate.indices.size(),
                                     remap.data());
            std::copy(reordered.begin(), reordered.end(), candidate.vertices.begin());
        }
        output = std::move(candidate);
        scope.Commit();
        if (error)
            *error = FarVolumeRenderError::None;
        return true;
    } catch (const std::bad_alloc&) {
        return fail(FarVolumeRenderError::AllocationFailure);
    }
}

} // namespace Luminumbra::Rendering
