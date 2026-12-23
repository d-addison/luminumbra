#pragma once

// Persistence and replication codecs for DestructibleComponent. Contract and
// rationale: docs/destruction.md.
//
//   SAVE: a versioned JSON record per object. The component is the whole truth;
//   debris bodies are rebuilt after load. Settled and rubble state round-trips
//   exactly (quantised mm / int16 quaternion). In-flight fragments restore as awake
//   bodies at their saved pose and velocity: a sensible continuation, not a
//   bit-exact one. The terrain carve itself persists through the existing terrain
//   edit path; only the "already applied" mask is saved here, so a carve is never
//   applied twice.
//
//   REPLICATION: two small binary record kinds under a byte budget.
//     StageDelta  (~85 B)  stage, damage, ticks, hit, hit direction, cut-link bits,
//                          carve state: enough for a client to rebuild the collapse
//                          cosmetically and to start staged audio/VFX.
//     RubbleSnapshot (<= 3.2 KB worst case, 49 B per live fragment) authoritative
//                          fragment states and quantised poses; clients snap to it,
//                          which hides cross-machine float differences.
//   Deltas go first; snapshots fill the remaining budget; whatever does not fit is
//   deferred to the next call (never dropped).

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <entt/entity/fwd.hpp>
#include <nlohmann/json.hpp>

#include "../components/DestructionComponents.h"
#include "../destruction/FractureSet.h"

namespace Luminumbra::Persistence {

inline constexpr std::uint32_t kDestructionSaveVersion = 1;
inline constexpr std::int64_t kMaxCoordinateMm = 100'000'000;
inline constexpr std::size_t kStageDeltaBytes = 1 + 8 + 3 + 4 + 4 + 4 + 12 + 6 + 32;
inline constexpr std::size_t kDefaultReplicationBudgetBytes = 1200;

nlohmann::json encode_destructible(const Components::DestructibleComponent& component);

// Strict decode against the registered fracture set. Returns false and fills
// `error` (a stable rule id) without touching `out` on any refusal.
bool decode_destructible(const nlohmann::json& record,
                         const Destruction::FractureSet& set,
                         Components::DestructibleComponent& out,
                         std::string* error);

using DestructionRoster = std::map<std::uint64_t, Components::DestructibleComponent>;

std::vector<const Components::DestructibleComponent*>
sorted_destructibles(const entt::registry& registry);

bool write_destructibles(nlohmann::json& metadata,
                         const entt::registry& registry,
                         const Destruction::FractureLibrary& library);
bool read_destructibles(const nlohmann::json& metadata,
                        const Destruction::FractureLibrary& library,
                        DestructionRoster& out,
                        std::string& error);
void replace_destructibles(entt::registry& registry, DestructionRoster& saved);
// Resolve saved fracture identities from pinned installed kits without loading render assets.
bool load_installed_fractures(const std::filesystem::path& root,
                              Destruction::FractureLibrary& library,
                              std::string& error);

struct StageDelta {
    std::uint64_t stable_id = 0;
    std::uint8_t stage = 0;
    std::uint8_t carve_state = 0;
    std::uint8_t carve_applied_mask = 0;
    std::int32_t damage = 0;
    std::uint32_t stage_tick = 0;
    std::uint32_t break_tick = 0;
    std::int32_t hit_mm[3] = {0, 0, 0};
    std::int16_t hit_dir_milli[3] = {0, 0, 0};
    std::uint64_t link_cut[4] = {0, 0, 0, 0};
};

struct RubbleSnapshot {
    std::uint64_t stable_id = 0;
    std::uint8_t fragment_count = 0;
    std::vector<Components::FragmentRecord> fragments; // size == fragment_count
};

StageDelta make_stage_delta(const Components::DestructibleComponent& component);
void apply_stage_delta(Components::DestructibleComponent& component, const StageDelta& delta);
// Overwrites fragment records. The caller must then call
// DestructionSystem::invalidate_view so bodies are rebuilt from the new records.
void apply_snapshot(Components::DestructibleComponent& component, const RubbleSnapshot& snapshot);

// Sender-side bookkeeping: what each peer has already been sent.
struct ReplicationCursor {
    struct Sent {
        std::uint64_t stage_hash = 0;
        std::uint64_t fragment_hash = 0;
        bool sent_stage = false;
        bool sent_fragments = false;
    };
    std::map<std::uint64_t, Sent> sent;
};

struct ReplicationPacket {
    std::vector<std::uint8_t> bytes;
    std::uint32_t deferred_records = 0; // records left for the next call
    bool has_stages = false;
};

// `objects` must be sorted by stable_id. Emits only what changed since the cursor.
ReplicationPacket
encode_replication(const std::vector<const Components::DestructibleComponent*>& objects,
                   ReplicationCursor& cursor,
                   std::size_t budget_bytes = kDefaultReplicationBudgetBytes,
                   bool stages_only = false);

struct DecodedReplication {
    std::vector<StageDelta> deltas;
    std::vector<RubbleSnapshot> snapshots;
};
// False on any malformed byte (nothing partial is returned).
bool decode_replication(const std::vector<std::uint8_t>& bytes, DecodedReplication& out);

} // namespace Luminumbra::Persistence
