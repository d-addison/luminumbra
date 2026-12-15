#pragma once

#include "luminumbra/core/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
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
    bool publish(const std::filesystem::path& root,
                 const Systems::SHIELD_WorldSystem& world,
                 std::vector<std::string>& errors) const;

private:
    std::set<ChunkID> edits_;
};

// Read only the edited records of a single merged region. Unchanged regions
// must still match their committed fingerprint. No mutable world references.
bool ReadFarEditRegion(const std::filesystem::path& path,
                       const SnapshotIndex* committed,
                       const std::set<ChunkID>& edits,
                       std::vector<std::shared_ptr<const Chunk>>& chunks,
                       std::vector<std::string>& errors);
} // namespace Persistence
} // namespace Luminumbra
