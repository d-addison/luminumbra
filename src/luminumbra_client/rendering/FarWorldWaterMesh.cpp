#include "FarWorldWaterMesh.h"

#include <algorithm>
#include <cmath>
#include <glm/common.hpp>
#include <limits>
#include <optional>

namespace Luminumbra::Rendering {
bool ValidFarWorldWaterBound(const FarWorldWaterBound& bound) noexcept {
    return std::isfinite(bound.min_y) && std::isfinite(bound.max_y) && bound.min_y <= bound.max_y;
}
bool BuildFarWorldWaterMesh(const FarVolumeRenderMesh& terrain,
                            const FarWorldWaterObservation& water,
                            const FarWorldWaterBound& bound,
                            const FarWorldWaterLimits& limits,
                            const World::FarVolumeMemory& memory,
                            FarVolumeRenderMesh& output,
                            FarWorldWaterError* error) {
    const auto fail = [error](FarWorldWaterError why) {
        if (error)
            *error = why;
        return false;
    };
    World::FarVolumeMemoryScope scope(memory, true);
    if (!memory.pool || !scope.valid())
        return fail(FarWorldWaterError::InvalidMemory);
    if (water.WaterCapability() == FarWorldWaterCapability::Unavailable)
        return fail(FarWorldWaterError::Unavailable);
    if (water.WaterCapability() != FarWorldWaterCapability::ExplicitlyDry &&
        water.WaterCapability() != FarWorldWaterCapability::Wet)
        return fail(FarWorldWaterError::InvalidObservation);
    const auto tier = World::FarTierAt(terrain.request.key.tier);
    if (!tier || water.content_identity() != terrain.request.field_identity ||
        !ValidFarWorldWaterBound(bound) || terrain.water_complete ||
        terrain.indices.size() != terrain.terrain_indices)
        return fail(FarWorldWaterError::InvalidObservation);
    if (!FarTileOriginOnLattice(terrain.origin_meters, tier->tile_edge_meters) ||
        (!bound.known_dry &&
         (bound.min_y - double(terrain.origin_meters.y) < 0 ||
          bound.max_y - double(terrain.origin_meters.y) >
              65535.0 * (double(tier->tile_edge_meters) / kFarTileVerticalDivisor))))
        return fail(FarWorldWaterError::SpanRefused);
    if (limits.samples < kFarWorldWaterSamples || limits.cells < kFarWorldWaterCells)
        return fail(FarWorldWaterError::WorkLimit);
    if (!bound.known_dry && (bound.min_y < double(terrain.request.span.min_y) ||
                             bound.max_y > double(terrain.request.span.max_y)))
        return fail(FarWorldWaterError::SpanRefused);
    try {
        // A sample belongs to up to four wet cells. Keep one vertex per used
        // grid point, including dry corners of shoreline cells.
        struct Corner {
            float height;
            std::uint16_t index;
            bool wet, used;
            std::optional<std::uint16_t> ground;
            // Lowest level among the wet corners of every wet cell that uses
            // this corner. Only dry corners read it.
            float wet_level;
        };
        static_assert(kFarWorldWaterSamples <= std::numeric_limits<std::uint16_t>::max());
        std::pmr::vector<Corner> samples(scope.resource());
        samples.resize(kFarWorldWaterSamples);
        const auto spacing = tier->sample_spacing_meters;
        for (std::size_t z = 0; z < 129; ++z) {
            for (std::size_t x = 0; x < 129; ++x) {
                const auto sample =
                    water.WaterSample(terrain.origin_meters.x + std::int64_t(x) * spacing,
                                      terrain.origin_meters.z + std::int64_t(z) * spacing);
                if (!sample)
                    return fail(FarWorldWaterError::Unavailable);
                if (!std::isfinite(sample->surface_height) ||
                    sample->surface_height < bound.min_y || sample->surface_height > bound.max_y ||
                    (sample->wet &&
                     (bound.known_dry ||
                      water.WaterCapability() == FarWorldWaterCapability::ExplicitlyDry)))
                    return fail(FarWorldWaterError::InvalidObservation);
                samples[z * 129 + x] = {sample->surface_height,
                                        0,
                                        sample->wet,
                                        false,
                                        {},
                                        std::numeric_limits<float>::infinity()};
            }
        }
        const auto wet_cell = [&samples](std::size_t x, std::size_t z) {
            const auto base = z * 129 + x;
            return samples[base].wet || samples[base + 1].wet || samples[base + 129].wet ||
                   samples[base + 130].wet;
        };
        std::size_t cells = 0, added_vertices = 0;
        bool has_dry_corner = false;
        for (std::size_t z = 0; z < 128; ++z) {
            for (std::size_t x = 0; x < 128; ++x) {
                if (!wet_cell(x, z))
                    continue;
                ++cells;
                float level = std::numeric_limits<float>::infinity();
                for (const auto offset : {0u, 1u, 129u, 130u}) {
                    const auto& corner = samples[z * 129 + x + offset];
                    if (corner.wet)
                        level = std::min(level, corner.height);
                }
                for (const auto offset : {0u, 1u, 129u, 130u}) {
                    auto& corner = samples[z * 129 + x + offset];
                    corner.wet_level = std::min(corner.wet_level, level);
                    if (!corner.used) {
                        corner.used = true;
                        has_dry_corner = has_dry_corner || !corner.wet;
                        ++added_vertices;
                    }
                }
            }
        }
        const auto added_indices = cells * 6;
        if (added_vertices > limits.vertices ||
            terrain.vertices.size() > limits.vertices - added_vertices ||
            added_indices > limits.indices ||
            terrain.indices.size() > limits.indices - added_indices)
            return fail(FarWorldWaterError::WorkLimit);
        const auto vertex_count = terrain.vertices.size() + added_vertices;
        const auto index_count = terrain.indices.size() + added_indices;
        if (vertex_count > std::numeric_limits<std::uint32_t>::max() ||
            index_count > std::size_t(std::numeric_limits<std::int32_t>::max()) ||
            vertex_count > limits.bytes / sizeof(FarTileVertex))
            return fail(FarWorldWaterError::ByteLimit);
        const auto vertex_bytes = std::uint64_t(vertex_count) * sizeof(FarTileVertex);
        if (index_count > (limits.bytes - vertex_bytes) / sizeof(std::uint32_t))
            return fail(FarWorldWaterError::ByteLimit);
        // A dry observation is the bed at the simulation cell centre. Its height
        // can exceed the ground drawn at the grid node. Marching cubes stays inside
        // each grid cell, so a surface at that node must have a vertex there.
        // Only indexed crossings count, and the top one hides any caves below it.
        if (has_dry_corner) {
            constexpr auto pitch = static_cast<unsigned>(kFarTileHorizontalDivisor) / 128u;
            for (const auto index : terrain.indices) {
                if (index >= terrain.vertices.size()) {
                    return fail(FarWorldWaterError::InvalidObservation);
                }
                const auto& p = terrain.vertices[index].position;
                if (p[0] % pitch != 0 || p[2] % pitch != 0 || p[0] / pitch > 128u ||
                    p[2] / pitch > 128u) {
                    continue;
                }
                auto& corner = samples[(p[2] / pitch) * 129u + p[0] / pitch];
                if (corner.used && !corner.wet && (!corner.ground || p[1] > *corner.ground)) {
                    corner.ground = p[1];
                }
            }
        }
        FarVolumeRenderMesh candidate;
        candidate.request = terrain.request;
        candidate.origin_meters = terrain.origin_meters;
        candidate.sampled_max_meters = terrain.sampled_max_meters;
        candidate.terrain_content = terrain.terrain_content;
        candidate.content = index_count ? World::FarVolumeContent::Mixed : terrain.terrain_content;
        candidate.terrain_indices = terrain.terrain_indices;
        candidate.water_indices = added_indices;
        candidate.water_complete = true;
        candidate.water_known_dry = cells == 0;
        candidate.bounds = terrain.bounds;
        if (!World::FarVolumeReserveCharged(
                candidate.vertices, vertex_count, vertex_count, scope.output()) ||
            !World::FarVolumeReserveCharged(
                candidate.indices, index_count, index_count, scope.output()))
            return fail(FarWorldWaterError::AllocationFailure);
        if (FarVolumeRenderRetainedBytes(candidate) > limits.bytes)
            return fail(FarWorldWaterError::ByteLimit);
        candidate.vertices.insert(
            candidate.vertices.end(), terrain.vertices.begin(), terrain.vertices.end());
        candidate.indices.insert(
            candidate.indices.end(), terrain.indices.begin(), terrain.indices.end());
        for (std::size_t z = 0; z < 129; ++z) {
            for (std::size_t x = 0; x < 129; ++x) {
                auto& corner = samples[z * 129 + x];
                if (!corner.used)
                    continue;
                corner.index =
                    static_cast<std::uint16_t>(candidate.vertices.size() - terrain.vertices.size());
                // A dry sample carries the bed at its simulation cell centre. Joining
                // it to the wet level would lay a sloped sheet across the whole
                // cell and put the shore on the grid. Hold the wet level instead,
                // so the drawn ground cuts the water along its true contour.
                const auto height =
                    corner.wet ? corner.height : std::min(corner.height, corner.wet_level);
                const World::FarVolumeVector local{double(x * spacing),
                                                   double(height) - double(terrain.origin_meters.y),
                                                   double(z * spacing)};
                FarTileVertex encoded;
                if (!EncodeFarTileVertex(
                        local, {0, 1, 0}, kFarWorldWaterMaterial, tier->tile_edge_meters, encoded))
                    return fail(FarWorldWaterError::SpanRefused);
                // Keep full triangles under normal banks. End only a protruding
                // dry vertex at the exact encoded ground, once for all incident cells.
                if (corner.ground && encoded.position[1] > *corner.ground) {
                    encoded.position[1] = *corner.ground;
                }
                candidate.vertices.push_back(encoded);
                const auto position = DecodeFarTilePosition(encoded, tier->tile_edge_meters);
                if (auto& bounds = candidate.bounds; bounds.has_value()) {
                    bounds->min = glm::min(bounds->min, position);
                    bounds->max = glm::max(bounds->max, position);
                } else
                    candidate.bounds = FarVolumeRenderBounds{position, position};
            }
        }
        for (std::size_t z = 0; z < 128; ++z) {
            for (std::size_t x = 0; x < 128; ++x) {
                if (!wet_cell(x, z))
                    continue;
                // Keep the original diagonal and +Y winding (cross(+Z,+X)).
                for (const auto offset : {0u, 129u, 1u, 1u, 129u, 130u})
                    candidate.indices.push_back(samples[z * 129 + x + offset].index);
            }
        }
        // Keep terrain intact and bound cache scratch by water geometry alone.
        auto water_indices = std::span(candidate.indices).last(added_indices);
        if (!OptimizeFarTileVertexCache(water_indices, added_vertices, *memory.pool))
            return fail(FarWorldWaterError::AllocationFailure);
        for (auto& index : water_indices)
            index += static_cast<std::uint32_t>(terrain.vertices.size());
        output = std::move(candidate);
        scope.Commit();
        if (error)
            *error = FarWorldWaterError::None;
        return true;
    } catch (const std::bad_alloc&) {
        return fail(FarWorldWaterError::AllocationFailure);
    }
}
} // namespace Luminumbra::Rendering
