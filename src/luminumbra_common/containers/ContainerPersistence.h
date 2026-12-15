#pragma once

// Container state persistence and world-hash contribution.
//
// Canonical bytes (little-endian, no padding, no addresses; also the exact save member bytes):
//   "CTN1" | u16 version (1) | u32 container count | records ascending by identity id | u64 FNV-1a
//   record: u64 id | u16 definition length | definition id | u8 lid | u8 locked | u16 settle |
//           u64 lock code | u16 slot count | per slot: u16 item length | item id | u32 count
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
inline constexpr std::size_t kMaxPersistedBytes = 16u * 1024u * 1024u;
inline constexpr std::uint16_t kContainerFormatVersion = 1;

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
// Creates or updates entities by identity id. Existing entities keep their placement-derived
// access frame; created ones start at the origin until the placement system supplies it.
void ApplyContainerSnapshot(entt::registry& registry, const ContainerSnapshot& snapshot);

// Stand-alone member IO for tools, tests and the future session integration. `save_dir` is the
// world save directory; the member lives at kContainerStatePath beneath it. Write publishes by
// temp file + rename, and removes a stale member when the snapshot is empty (so a world that
// emptied its containers does not resurrect them). Read treats a missing file as an empty
// snapshot and refuses a non-regular or oversized one. Neither is wired into the world-save
// transaction yet; see docs/prop-containers.md for the exact integration points.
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
