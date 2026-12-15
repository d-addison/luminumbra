#pragma once

#include "luminumbra/core/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace Luminumbra {
class Chunk;
namespace Systems {
class SHIELD_WorldSystem;
}

namespace Persistence {
struct SnapshotIndex;

// Collected from the same records that pass save validation and from complete
// replacement regions. Keep one overflow sentinel so a bake can never publish
// a truncated inventory. Water-only records do not consume terrain capacity.
class FarEditInventory {
public:
    static constexpr std::size_t kLimit = 1024;
    void observe(ChunkID id, bool terrain) {
        // A fresh observation supersedes any lattice kept from an earlier record.
        resident_.erase(id);
        if (edits_.size() > kLimit)
            return;
        if (terrain)
            edits_.insert(id);
        else
            edits_.erase(id);
    }
    bool empty() const {
        return edits_.empty();
    }
    // Keep the live chunk whose canonical state this save has just verified to
    // equal its stored record, so a bake reads its lattices without decoding the
    // record again. Only inventoried terrain is kept; the scope of one save owns it.
    void retain_resident(ChunkID id, std::shared_ptr<const Chunk> chunk) {
        if (edits_.contains(id))
            resident_[id] = std::move(chunk);
    }
    bool publish(const std::filesystem::path& root,
                 const Systems::SHIELD_WorldSystem& world,
                 std::vector<std::string>& errors) const;

private:
    std::set<ChunkID> edits_;
    std::map<ChunkID, std::shared_ptr<const Chunk>> resident_;
};

// Read only the listed edited records of a single merged region. Unchanged regions
// must still match their committed fingerprint. No mutable world references.
bool ReadFarEditRegion(const std::filesystem::path& path,
                       const SnapshotIndex* committed,
                       const std::set<ChunkID>& edits,
                       std::vector<std::shared_ptr<const Chunk>>& chunks,
                       std::vector<std::string>& errors);
} // namespace Persistence
} // namespace Luminumbra
