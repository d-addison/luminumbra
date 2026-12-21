#include "TerrainEditRoster.h"
#include "ServerWorldRunner.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <vector>

namespace Luminumbra::Server {
namespace {
using WorldSystem = Systems::SHIELD_WorldSystem;
constexpr float kDigRadius = 3.0f;
constexpr float kFillRadius = 1.5f;

IVec3 BrushCenter(world::GameSession& session) {
    const auto column = WorldSystem::world_to_chunk_coords(session.GetMetadata().spawnPoint);
    const int x = column.x * CHUNK_SIZE_X;
    const int z = column.z * CHUNK_SIZE_Z + CHUNK_SIZE_Z / 2;
    const auto height = [&](int dx) {
        return session.GetWorldSystem()->GetTerrainHeightAt(static_cast<float>(x + dx),
                                                            static_cast<float>(z));
    };
    const float surface = std::min({height(-2), height(-1), height(0), height(1), height(2)});
    if (!std::isfinite(surface) || std::abs(surface) > 31996.0f) {
        throw std::runtime_error("Invalid terrain edit height");
    }
    int y = static_cast<int>(std::floor(surface)) - 2;
    // Paint exactly two lattices, even if the brush also cuts a vertical seam.
    if (y % CHUNK_SIZE_Y == 0) {
        --y;
    }
    return {x, y, z};
}

struct Face {
    std::shared_ptr<Chunk> chunk;
    std::size_t first = 0;
};

std::array<Face, 2> Faces(const WorldSystem& system, const IVec3& center) {
    const auto right = WorldSystem::world_to_chunk_coords(Vec3(center));
    const auto face = [&](const IVec3& coords, int local_x) {
        const auto chunk = system.find_streamed_chunk(coords);
        constexpr auto count = world::SimulationTerrain::kLatticeSamples;
        if (!chunk || chunk->sdf_data.size() != count ||
            (!chunk->material_data.empty() && chunk->material_data.size() != count)) {
            throw std::runtime_error("Incomplete terrain edit lattice");
        }
        const int y = center.y - coords.y * CHUNK_SIZE_Y;
        const int z = center.z - coords.z * CHUNK_SIZE_Z;
        const int index = local_x + (CHUNK_SIZE_X + 1) * (y + (CHUNK_SIZE_Y + 1) * z);
        return Face{chunk, static_cast<std::size_t>(index)};
    };
    return {face(right - IVec3(1, 0, 0), CHUNK_SIZE_X - 2), face(right, 0)};
}

void PaintCore(WorldSystem& system, const IVec3& center, u8 material) {
    const auto faces = Faces(system, center);
    std::array<std::vector<u8>, 2> channels;
    std::array<WorldSystem::TerrainVoxelReplacement, 2> edits{};
    for (std::size_t side = 0; side < faces.size(); ++side) {
        const auto& [chunk, first] = faces.at(side);
        auto& channel = channels.at(side);
        channel = chunk->material_data;
        channel.resize(chunk->sdf_data.size());
        const auto start = first + (side == 0 ? 1u : 0u);
        channel.at(start) = material;
        channel.at(start + 1) = material;
        edits.at(side) = {chunk, chunk->sdf_data, channel};
    }
    // Both chunks already received the fill's edit notifications. Publish the
    // material channels together without changing any signed distances.
    if (system.PublishTerrainVoxelEdits(edits) != world::SimulationTerrain::Admission::Accepted) {
        throw std::runtime_error("Terrain material publication refused");
    }
}
} // namespace

TerrainEditSamples TerrainEditRoster::Observe(world::GameSession& session,
                                              bool require_edit) const {
    TerrainEditSamples result;
    std::size_t output = 0;
    for (const auto& [chunk, first] : Faces(*session.GetWorldSystem(), center)) {
        if (require_edit && !chunk->has_terrain_authority()) {
            throw std::runtime_error("Missing edited terrain authority");
        }
        for (std::size_t i = first; i < first + 3; ++i) {
            result.sdf.at(output) = chunk->sdf_data.at(i);
            if (!chunk->material_data.empty()) {
                result.materials.at(output) = chunk->material_data.at(i);
            }
            ++output;
        }
    }
    return result;
}

TerrainEditRoster ServerWorldRunner::ApplyTerrainEdits(MaterialType material) {
    if (!m_booted || !m_session || !m_session->GetWorldSystem() || !m_config.world_id.empty() ||
        !m_session->IsSimulationTickBoundary() || TickCount() != 0 ||
        (material != MaterialType::Stone && material != MaterialType::Soil)) {
        throw std::runtime_error("Invalid terrain edit request");
    }
    TerrainEditRoster roster;
    auto& system = *m_session->GetWorldSystem();
    roster.center = BrushCenter(*m_session);
    const Vec3 point(roster.center);
    if (!system.PrepareTerrainVoxelEdit(point, kDigRadius)) {
        throw std::runtime_error("Terrain edit preparation refused");
    }
    const auto capture = [&](TerrainEditCheckpoint& stage, bool require_edit = true) {
        system.wait_for_streaming_jobs();
        system.sync_water_authority();
        stage.samples = roster.Observe(*m_session, require_edit);
        Persistence::WorldStreamingStateSubHashes sub;
        ComputeWorldHashAndSubHashes(stage.world_hash, sub);
        stage.terrain = sub.terrain;
        if (stage.world_hash.empty() || stage.terrain.empty()) {
            throw std::runtime_error("Missing terrain edit hash");
        }
    };
    capture(roster.initial, /*require_edit=*/false);
    if (!std::ranges::all_of(roster.initial.samples.sdf, [](float sdf) { return sdf < 0; })) {
        throw std::runtime_error("Terrain dig requires solid samples on both sides");
    }
    auto* physics = m_session->GetPhysicsSystem();
    if (system.EditTerrainVoxel(point, kDigRadius, false, physics) < 2) {
        throw std::runtime_error("Cross-border dig failed");
    }
    capture(roster.dig);
    if (system.EditTerrainVoxel(point, kFillRadius, true, physics) < 2) {
        throw std::runtime_error("Cross-border fill failed");
    }
    capture(roster.fill);
    const auto id = static_cast<u8>(material);
    PaintCore(system, roster.center, id);
    // Publication invalidates the LOD. Rebuild the painted band before the
    // first counted tick, using the same horizon as the two voxel brushes.
    if (!system.EnsureSurfaceReadyNear(point, physics, 2, 2)) {
        throw std::runtime_error("Painted terrain refresh failed");
    }
    capture(roster.material);

    // The smaller fill leaves a carved shell. The two middle entries are
    // independent reads of the same shared node.
    constexpr std::array<float, 6> dug{1, 2, 3, 3, 2, 1};
    constexpr std::array<float, 6> filled{1, -0.5f, -1.5f, -1.5f, -0.5f, 1};
    const std::array<u8, 6> painted{0, id, id, id, id, 0};
    if (roster.dig.samples.sdf != dug || roster.fill.samples.sdf != filled ||
        roster.fill.samples.materials != std::array<u8, 6>{} ||
        roster.material.samples != TerrainEditSamples{filled, painted} ||
        roster.initial.terrain == roster.dig.terrain || roster.dig.terrain == roster.fill.terrain ||
        roster.fill.terrain == roster.material.terrain) {
        throw std::runtime_error("Terrain edits did not change both sides of the seam");
    }
    return roster;
}
} // namespace Luminumbra::Server
