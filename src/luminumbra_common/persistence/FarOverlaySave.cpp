#include "FarOverlaySave.h"

#include "CreatedWorldArtifacts.h"
#include "SaveTransaction.h"
#include "SavedInputFile.h"
#include "WorldSaveService.h"
#include "core/FilesystemPath.h"
#include "core/Log.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/Chunk.h"
#include "world/FarEditedBake.h"
#include "world/FarFrozenObservation.h"

#include <algorithm>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace Luminumbra::Persistence {
namespace {
using namespace World;

constexpr FarEditedBakeLimits BakeLimits() {
    FarEditedBakeLimits limits;
    limits.max_source_records = limits.max_edits = FarEditInventory::kLimit;
    limits.max_affected_bricks = 32'768;
    limits.max_tiles = 1024;
    limits.max_brick_visits_per_tier.fill(2'000'000);
    limits.max_source_samples = FarEditInventory::kLimit * 17u * 17u * 17u;
    limits.max_source_probes = 256'000'000;
    limits.max_density_samples = limits.max_affected_bricks * kFsv1SamplesPerBrick;
    limits.max_scratch_bytes = 16u * 1024u * 1024u;
    limits.max_output_bytes = 32u * 1024u * 1024u;
    return limits;
}

FarEditedFootprint Footprint(const IVec3& coords) {
    const FarVolumePosition lo{std::int64_t(coords.x) * CHUNK_SIZE_X,
                               std::int64_t(coords.y) * CHUNK_SIZE_Y,
                               std::int64_t(coords.z) * CHUNK_SIZE_Z};
    return {lo, {lo.x + CHUNK_SIZE_X, lo.y + CHUNK_SIZE_Y, lo.z + CHUNK_SIZE_Z}};
}

struct Image final : FarEditedSourceView {
    FarEditedImageIdentity identity{};
    std::vector<std::shared_ptr<const Chunk>> chunks;
    std::vector<FarEditedLattice> lattices;
    FarEditedImageIdentity Identity() const override {
        return identity;
    }
    std::span<const FarEditedLattice> Lattices() const override {
        return lattices;
    }
};

const SnapshotMember* FindMember(const SnapshotIndex& index, const std::string& path) {
    const auto it = std::ranges::lower_bound(index.members, path, {}, &SnapshotMember::path);
    return it != index.members.end() && it->path == path && it->present ? &*it : nullptr;
}

std::string RelativeTile(const FarTileKey& key) {
    return Filesystem::GenericUtf8PathString(FarOverlayPath({}, key));
}

// No cache writes have started. Committing the chunks leaves the obligation
// derivable from the old generation, even if no new edits arrive.
bool DeferBake(FarEditedBakeError error) {
    LUMINUMBRA_CORE_WARN("Far overlay bake deferred (error {})", static_cast<int>(error));
    return true;
}
} // namespace

bool FarEditInventory::publish(const std::filesystem::path& root,
                               const Systems::SHIELD_WorldSystem& world,
                               std::vector<std::string>& errors) const try {
    if (empty())
        return true;
    constexpr auto limits = BakeLimits();
    if (edits_.size() > limits.max_source_records)
        return DeferBake(FarEditedBakeError::WorkLimit);
    auto* transaction = SaveTransaction::active_for(root);
    SnapshotIndex previous;
    if (!transaction || !read_snapshot_index(root, previous, &errors))
        return false;

    Image image;
    image.identity = {transaction->new_generation(), FarEditedImageState::Prepared};
    struct Edit {
        ChunkID id;
        std::string path;
        std::uint64_t generation;
        std::vector<FarTileKey> tiles;
    };
    std::vector<Edit> inventory;
    inventory.reserve(edits_.size());
    std::map<FarTileKey, std::optional<std::uint64_t>> generations;
    std::vector<FarEditedFootprint> changed;
    std::set<FarTileKey> targets;
    for (const auto id : edits_) {
        const auto coords = Chunk::decode_id(id);
        int rx = 0, rz = 0;
        WorldSaveService::region_coords_for_chunk(coords, rx, rz);
        auto path =
            Filesystem::GenericUtf8PathString(WorldSaveService::region_file_path({}, rx, rz));
        const auto* member = FindMember(previous, path);
        const auto generation = !member || transaction->member_is_protected(path)
                                    ? image.identity.generation
                                    : member->generation;
        const auto footprint = Footprint(coords);
        FarEditedAffectedSet affected;
        const auto status = ComputeFarEditedAffectedSet({&footprint, 1}, limits, affected);
        if (status != FarEditedBakeError::None)
            return DeferBake(status);
        bool due = false;
        for (const auto& key : affected.tiles) {
            auto [it, inserted] = generations.try_emplace(key);
            if (inserted) {
                const auto relative = RelativeTile(key);
                if (const auto* overlay = FindMember(previous, relative);
                    overlay && !SavedInputFile(root / relative).missing())
                    it->second = overlay->generation;
            }
            due = due || FarBakeDue(it->second, generation);
        }
        if (due) {
            changed.push_back(footprint);
            targets.insert(affected.tiles.begin(), affected.tiles.end());
        }
        inventory.push_back({id, std::move(path), generation, std::move(affected.tiles)});
    }
    if (changed.empty())
        return true;

    // A tile's bricks depend only on the lattices whose affected tiles include it,
    // so the work follows the tiles being rebuilt and not the saved edit history.
    // The exact merged members are read back under transaction ownership. This
    // includes parked and disk-only contributors in otherwise untouched regions.
    const auto add_lattices = [&image](std::size_t first, std::uint64_t generation) {
        for (auto i = first; i < image.chunks.size(); ++i) {
            const auto& chunk = *image.chunks[i];
            image.lattices.push_back({Footprint(chunk.get_coords()).min,
                                      1,
                                      {CHUNK_SIZE_X + 1, CHUNK_SIZE_Y + 1, CHUNK_SIZE_Z + 1},
                                      chunk.sdf_data,
                                      chunk.material_data,
                                      generation});
        }
    };
    std::size_t needed = 0;
    std::map<std::string, std::pair<std::uint64_t, std::set<ChunkID>>> unread;
    for (const auto& edit : inventory) {
        if (!std::ranges::any_of(edit.tiles,
                                 [&](const FarTileKey& key) { return targets.contains(key); }))
            continue;
        ++needed;
        const auto resident = resident_.find(edit.id);
        if (resident == resident_.end()) {
            auto& region = unread[edit.path];
            region.first = edit.generation;
            region.second.insert(edit.id);
            continue;
        }
        // The save verified this chunk against its stored record. Copy only the
        // lattices the bake reads, so later edits cannot change the view.
        const auto first = image.chunks.size();
        auto copy = std::make_shared<Chunk>(resident->second->get_coords());
        copy->sdf_data = resident->second->sdf_data;
        copy->material_data = resident->second->material_data;
        image.chunks.push_back(std::move(copy));
        add_lattices(first, edit.generation);
    }
    for (const auto& [path, region] : unread) {
        const auto first = image.chunks.size();
        if (!ReadFarEditRegion(root / path,
                               transaction->member_is_protected(path) ? nullptr : &previous,
                               region.second,
                               image.chunks,
                               errors))
            return false;
        add_lattices(first, region.first);
    }
    // Residency decides where a lattice came from, never its position in the image.
    std::ranges::sort(image.lattices, [](const FarEditedLattice& a, const FarEditedLattice& b) {
        return std::tie(a.origin.z, a.origin.y, a.origin.x) <
               std::tie(b.origin.z, b.origin.y, b.origin.x);
    });
    if (image.lattices.size() != needed) {
        errors.emplace_back("Incomplete saved far terrain inventory");
        return false;
    }

    FarEditedBakeResult result;
    {
        // One synchronous worldgen read scope seals the same terrain/cave
        // sampler as frozen session capture for the entire bake and its halos.
        const auto scope = world.acquire_worldgen_sample_scope();
        FarFrozenCaptureSource source;
        FarFrozenWorldSource adapter;
        adapter.Start(world, source);
        adapter.Bind(source);
        const auto sample = [&](std::uint8_t tier,
                                const FarVolumePosition& p) -> std::optional<FarVolumeSample> {
            const auto height = source.pristine.height(p.x, p.z);
            if (!height)
                return std::nullopt;
            return source.pristine.density(p,
                                           *height,
                                           kFarTierTable[tier - 1].sample_spacing_meters,
                                           FarCaveMode::BandLimited);
        };
        const auto status = BakeFarEditedTiles(image, changed, sample, limits, result);
        if (status != FarEditedBakeError::None)
            return DeferBake(status);
    }
    std::vector<std::string> paths;
    for (const auto& tile : result.tiles) {
        if (FarBakeDue(generations.at(tile.overlay.key), tile.max_member_generation))
            paths.push_back(RelativeTile(tile.overlay.key));
    }
    // Journal the whole group before replacing any file. A publication failure
    // rolls back with its source members, including in a joined server save.
    if (!transaction->protect(paths, &errors))
        return false;
    // The journal owns the files. Retain the identity of a directory we
    // create until rollback removes those files or commit releases ownership.
    if (!paths.empty() && !PublicationFilesystem::exists(root / "far")) {
        auto directory = std::shared_ptr<CreatedWorldArtifacts>(
            new CreatedWorldArtifacts, [](CreatedWorldArtifacts* owned) {
                const auto error = owned->rollback();
                if (!error.empty())
                    LUMINUMBRA_CORE_ERROR("{}", error);
                delete owned;
            });
        directory->bind_existing_root(root);
        directory->create_directory(root / "far");
        transaction->defer_until_commit([directory] { directory->release(); });
    }
    // The group is already journaled and the tiles do not depend on each other, so
    // one barrier after the last replacement flushes each directory once.
    detail::DirectoryFlushBatch directories;
    for (const auto& tile : result.tiles) {
        if (FarBakeDue(generations.at(tile.overlay.key), tile.max_member_generation) &&
            !WorldSaveService::write_member_bytes(
                root, RelativeTile(tile.overlay.key), tile.bytes, &errors))
            return false;
    }
    return directories.flush(&errors);
} catch (const std::exception& error) {
    errors.emplace_back(std::string("Failed to publish far overlays: ") + error.what());
    return false;
}
} // namespace Luminumbra::Persistence
