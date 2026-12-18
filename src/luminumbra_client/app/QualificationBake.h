#pragma once

#include "RenderConfiguration.h"
#include "RenderMeasurement.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/FarFrozenObservation.h"

#include <map>
#include <tuple>

namespace Luminumbra::Client::Measurement {

// A fresh scripted world owns no other terrain edits. Read every Y layer in
// the script's bounding rectangle, including the reader's one-chunk halo.
// The read result owns the lattice spans until the synchronous bake finishes.
struct QualificationImage final : World::FarEditedSourceView {
    World::FarEditedImageIdentity identity;
    std::vector<World::FarEditedLattice> records;
    World::FarEditedImageIdentity Identity() const override {
        return identity;
    }
    std::span<const World::FarEditedLattice> Lattices() const override {
        return records;
    }
};

// Session is the game session (world::GameSession in the client). It stays a template
// parameter so this engine header takes no include edge on the game layer.
template<class Session>
nlohmann::json qualification_checkpoint(Session& session,
                                        const Traversal& script,
                                        std::uint64_t edit_frame,
                                        std::uint64_t frame,
                                        World::FarCaveMode caves) {
    using Save = Persistence::WorldSaveService;
    const auto& edit = script.actions.back();
    const auto directory = session.GetWorldSaveDir();
    Persistence::SnapshotIndex before;
    if (!Persistence::read_snapshot_index(directory, before, nullptr) || !session.SaveWorld())
        throw std::runtime_error("qualification snapshot commit failed");

    // Admission bounds for this small, isolated fixture. No derived members
    // are installed into the indexed save or used as rendering authority.
    constexpr std::uint64_t mib = 1024 * 1024;
    constexpr Save::AuthorityReadLimits read_limits{
        512, 65536, 131072, 262144, 128 * mib, 512 * mib, 256 * mib, 1024 * mib, 16 * mib};
    Save::AuthorityWindowReader reader;
    std::string error;
    if (!reader.admit(directory, read_limits, error))
        throw std::runtime_error("qualification snapshot admission failed: " + error);
    constexpr int edge = CHUNK_SIZE_X;
    static_assert(edge == CHUNK_SIZE_Y && edge == CHUNK_SIZE_Z);
    const auto column = [](double value) {
        return static_cast<int>(std::floor(value / edge));
    };
    Save::AuthorityWindow window{32000, -32000, 32000, -32000};
    for (const auto& action : script.actions) {
        window.min_chunk_x =
            std::min(window.min_chunk_x, column(action.position[0] - action.radius));
        window.max_chunk_x =
            std::max(window.max_chunk_x, column(action.position[0] + action.radius));
        window.min_chunk_z =
            std::min(window.min_chunk_z, column(action.position[2] - action.radius));
        window.max_chunk_z =
            std::max(window.max_chunk_z, column(action.position[2] + action.radius));
    }
    const auto committed = reader.read(window, read_limits);
    if (committed.membership != Save::AuthorityMembership::Present ||
        committed.generation <= before.generation)
        throw std::runtime_error("qualification needs a new committed generation: " +
                                 committed.error);
    QualificationImage image;
    image.identity = {committed.generation, World::FarEditedImageState::Committed};
    std::vector<World::FarEditedFootprint> footprints;
    bool found_edit = false;
    for (const auto& chunk : committed.chunks) {
        if (!chunk->has_terrain_authority())
            continue;
        const auto coords = chunk->get_coords();
        int rx = 0, rz = 0;
        Save::region_coords_for_chunk(coords, rx, rz);
        const auto member =
            std::find_if(committed.members.begin(), committed.members.end(), [&](const auto& m) {
                return m.region_x == rx && m.region_z == rz;
            });
        if (member == committed.members.end() ||
            member->membership != Save::AuthorityMembership::Present)
            throw std::runtime_error("missing edited region membership");
        const auto origin = coords * edge;
        constexpr std::uint32_t side = edge + 1;
        image.records.push_back({{origin.x, origin.y, origin.z},
                                 1,
                                 {side, side, side},
                                 chunk->sdf_data,
                                 chunk->material_data,
                                 member->generation});
        footprints.push_back(
            {image.records.back().origin, {origin.x + edge, origin.y + edge, origin.z + edge}});
        if (coords == IVec3(column(edit.position[0]),
                            column(edit.position[1]),
                            column(edit.position[2])) &&
            member->generation == committed.generation) {
            const auto node = [](double x, int start) {
                return static_cast<std::size_t>(std::lround(x) - start);
            };
            const auto index =
                node(edit.position[0], origin.x) +
                side * (node(edit.position[1], origin.y) + side * node(edit.position[2], origin.z));
            const float density = chunk->sdf_data.at(index);
            found_edit = edit.name == "dig" ? density > 0 : density < 0;
        }
    }
    if (!found_edit)
        throw std::runtime_error("identified edit absent from committed terrain");

    constexpr World::FarEditedBakeLimits limits{512,
                                                512,
                                                8192,
                                                128,
                                                {500000, 500000, 500000, 500000, 500000},
                                                3'000'000,
                                                2'000'000'000,
                                                1'024'000,
                                                32 * mib,
                                                32 * mib};
    World::FarEditedAffectedSet affected;
    if (World::ComputeFarEditedAffectedSet(footprints, limits, affected) !=
        World::FarEditedBakeError::None)
        throw std::runtime_error("qualification footprint refused");
    // Seal the finite pristine support under one worldgen epoch. The pure bake
    // below never reads a live chunk, a save path or a mutable generator.
    using Key = std::tuple<std::uint8_t, std::int64_t, std::int64_t, std::int64_t>;
    std::map<Key, World::FarVolumeSample> samples;
    {
        const auto& terrain = *session.GetWorldSystem();
        const auto scope = terrain.acquire_worldgen_sample_scope();
        World::FarFrozenCaptureSource source;
        World::FarFrozenWorldSource cursor;
        cursor.Start(terrain, source);
        if (!cursor.Pump(1).complete)
            throw std::runtime_error("qualification pristine source unavailable");
        cursor.Bind(source);
        for (const auto& brick : affected.bricks) {
            const auto tier = brick.tile.tier;
            const auto& dimensions = World::kFarTierTable.at(tier - 1u);
            const std::int64_t size = dimensions.brick_edge_meters;
            const auto spacing = dimensions.sample_spacing_meters;
            for (std::int64_t z = 0; z <= size; z += spacing)
                for (std::int64_t x = 0; x <= size; x += spacing) {
                    const auto px = brick.bx * size + x, pz = brick.bz * size + z;
                    const float height = source.pristine.height(px, pz).value();
                    for (std::int64_t y = 0; y <= size; y += spacing) {
                        const auto py = brick.by * size + y;
                        const auto [it, fresh] = samples.try_emplace(Key{tier, px, py, pz});
                        if (fresh)
                            it->second =
                                source.pristine.density({px, py, pz}, height, spacing, caves)
                                    .value();
                    }
                }
        }
    }
    World::FarEditedBakeResult result;
    const auto pristine = [&](std::uint8_t tier, const World::FarVolumePosition& p) {
        return samples.at({tier, p.x, p.y, p.z});
    };
    const auto status = World::BakeFarEditedTiles(image, footprints, pristine, limits, result);
    if (status != World::FarEditedBakeError::None)
        throw std::runtime_error("qualification bake refused: " +
                                 std::to_string(static_cast<int>(status)));

    auto tiers = nlohmann::json::array();
    for (std::size_t tier = 1; tier <= World::kFarTierCount; ++tier) {
        std::uint64_t hash = Core::kFnv1a64StandardBasis;
        std::size_t count = 0, bricks = 0;
        for (const auto& tile : result.tiles) {
            if (tile.overlay.key.tier != tier)
                continue;
            if (tile.overlay.generation != committed.generation || tile.bytes.empty())
                throw std::runtime_error("stale qualification bake");
            ++count;
            bricks += tile.overlay.bricks.size();
            hash = Core::Fnv1a64(tile.bytes.data(), tile.bytes.size(), hash);
        }
        if (!count || !bricks)
            throw std::runtime_error("missing qualification tier");
        tiers.push_back({{"tier", tier},
                         {"generation", committed.generation},
                         {"tiles", count},
                         {"bricks", bricks},
                         {"digest", content_digest_hex(hash)}});
    }
    return {{"edit",
             {{"name", edit.name},
              {"tick", edit.tick},
              {"position", edit.position},
              {"radius", edit.radius}}},
            {"edit_tick", edit.tick},
            {"edit_frame", edit_frame},
            {"tick", *script.commit_and_bake},
            {"frame", frame},
            {"committed", true},
            {"previous_generation", before.generation},
            {"generation", committed.generation},
            {"snapshot_digest", saved_world_digest(directory)},
            {"tiers", tiers}};
}
} // namespace Luminumbra::Client::Measurement
