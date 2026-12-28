#pragma once

// Container state persistence and world-hash contribution.
//
// Canonical bytes (little-endian, no padding, no addresses; also the exact save member bytes):
//   "CTN1" | u16 version (2 or 3) | u32 container count | records ascending by identity id |
//   u64 FNV-1a
//   record: u64 id | u16 definition length | definition id | u8 lid | u8 locked | u16 settle |
//           u64 lock code | [version 3: u64 charge anchor tick] | u16 slot count | per slot:
//          u16 item length | item id | u32 count | u8 condition | u64 made tick |
//          [version 3: u64 tool serial | u64 cell serial | u16 charge | u16 progress |
//           u8 damaged | u64 last turn plus one]
// Version 3 is written only when some container holds a serialized item (a cell or a tool with a
// cell socket) or counts charge from an anchor tick; every other world keeps the version 2 bytes
// and hash. Version 2 reads back with no cells and a zero anchor; a build that predates cells
// refuses version 3 whole.
// With zero containers the encoding is EMPTY (zero bytes): no save member is written and the
// authority contributor adds nothing to any hash, so worlds without containers stay
// byte-identical to the pre-container format. Decoding is strict, bounded and transactional,
// and refuses state that violates its definition's limits or the item table.

#include "../persistence/AuthorityContributor.h"
#include "ContainerOps.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Containers {

// Save member path; allow-listed in SaveTransaction's member_path_allowed.
inline constexpr const char* kContainerStatePath = "chunks/region/container-state.ctn";
inline constexpr std::size_t kMaxPersistedContainers = 65'536;
// The largest one record can be (version 3, a definition with the most slots, every id at its
// longest), and the size a save may reach: the world places at most WorldContainers::kMaxContainers
// containers, each at worst that large (asserted in WorldContainers.cpp).
inline constexpr std::size_t kMaxPersistedRecordBytes =
    8 + 2 + kMaxIdBytes + 1 + 1 + 2 + 8 + 8 + 2 +
    kMaxSlots * (2 + kMaxIdBytes + 4 + ItemState::kBytes);
inline constexpr std::size_t kMaxPersistedBytes = 32u * 1024u * 1024u;
inline constexpr std::uint16_t kContainerFormatVersion = 2;
// The layout that also carries cell state and the charge anchor.
inline constexpr std::uint16_t kContainerFormatVersionCells = 3;

struct ContainerRecord {
    std::uint64_t id = 0; // SimulationIdentityComponent id
    ContainerComponent state;
};
struct ContainerSnapshot {
    std::vector<ContainerRecord> containers; // ascending id, unique
};

// Collects every container carrying a SimulationIdentityComponent, sorted by id. Containers
// without an identity are runtime-only and not persisted. Throws std::invalid_argument for a
// duplicate id (an identity-allocator bug that must not reach a save).
[[nodiscard]] ContainerSnapshot BuildContainerSnapshot(const entt::registry& registry);
// Empty string for an empty snapshot.
[[nodiscard]] std::string SerializeContainerSnapshot(const ContainerSnapshot& snapshot);
[[nodiscard]] std::string CanonicalContainerState(const entt::registry& registry);

// Strict decode + validation against definitions and item traits; `out` changes only on
// success. Empty bytes decode to an empty snapshot.
[[nodiscard]] bool LoadContainerSnapshot(std::string_view bytes,
                                         const ContainerDefinitionTable& definitions,
                                         const ItemTraitsTable& items,
                                         ContainerSnapshot& out,
                                         std::string& error);
// Framing-only check of a present save member (no definition or item tables): magic, bounds,
// checksum, ordering, field ranges and no trailing bytes. An empty member is refused because a
// world without containers writes none. Used by the snapshot-index digest before the session
// validates the records against its tables. `decoded`, when set, receives the table-free records
// on success so callers can admit their identities without the tables.
[[nodiscard]] bool ValidateContainerMemberFraming(std::string_view bytes,
                                                  std::string& error,
                                                  ContainerSnapshot* decoded = nullptr);

// The definition and item tables a session validates container state against. Immutable once
// shared; the game (or a test fixture) fills them before the session opens a world.
struct ContainerTables {
    ContainerDefinitionTable definitions;
    ItemTraitsTable items;
};

// Creates or updates entities by identity id. Existing entities keep their placement-derived
// access frame; created ones start at the origin until the placement system supplies it.
void ApplyContainerSnapshot(entt::registry& registry, const ContainerSnapshot& snapshot);
// World replacement: destroys identity-bearing containers absent from `snapshot`, then applies
// it. With an empty snapshot every persisted container is removed. Containers without an
// identity are runtime-only and untouched.
void ReplaceContainerSnapshot(entt::registry& registry, const ContainerSnapshot& snapshot);

// Stand-alone member IO for tools, tests and the future session integration. `save_dir` is the
// world save directory; the member lives at kContainerStatePath beneath it. Write publishes by
// temp file + rename, and removes a stale member when the snapshot is empty (so a world that
// emptied its containers does not resurrect them). Read treats a missing file as an empty
// snapshot and refuses a non-regular or oversized one. World saves go through the save
// transaction instead (GameSession); these are the stand-alone tool and test form.
[[nodiscard]] bool WriteContainerStateMember(const std::filesystem::path& save_dir,
                                             const std::string& bytes,
                                             std::string& error);
[[nodiscard]] bool ReadContainerStateMember(const std::filesystem::path& save_dir,
                                            std::string& bytes,
                                            std::string& error);

// Hash/checkpoint contribution. Refresh(registry) re-reads canonical state; empty with zero
// containers, so registering it never changes an existing hash.
class ContainerAuthorityContributor final
    : public Luminumbra::Persistence::IAuthorityStateContributor {
public:
    static constexpr std::string_view kId = "containers";
    [[nodiscard]] std::string_view contributor_id() const noexcept override {
        return kId;
    }
    [[nodiscard]] std::string_view canonical_state() const noexcept override {
        return m_state;
    }
    void Refresh(const entt::registry& registry) {
        m_state = CanonicalContainerState(registry);
    }

private:
    std::string m_state;
};

} // namespace Luminumbra::Containers
