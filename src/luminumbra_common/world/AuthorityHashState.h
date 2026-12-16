#pragma once

#include "../persistence/WorldSaveService.h"
#include "ActiveRegionLedger.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace luminumbra::fields {
class EnergyFieldState;
}

namespace Luminumbra::world {
class GameSession;

// Value projections at a settled simulation boundary. Empty additions leave
// the legacy slots unchanged. Nothing here publishes work or drains a queue.
struct AuthorityHashState {
    std::string ecology;
    std::string pending_events;
    std::string pending_deposits;

    [[nodiscard]] static AuthorityHashState Capture(const GameSession& session);
    [[nodiscard]] std::string FoldEcology(std::string_view base) const;
    [[nodiscard]] static std::string EnergyHash(const luminumbra::fields::EnergyFieldState& energy,
                                                std::string_view deposits);
};

// Projection 2 is shared by the live scheduler and cold adoption. Chunk
// precedence and durable admission belong to RegionDigestOperation.
struct FrozenAuthority {
    const ActiveRegionLedger& ledger;
    const GroundObjectStore& ground;
    const FieldPageState& fields;
    const luminumbra::fields::EnergyFieldState* energy;

    [[nodiscard]] static std::optional<std::uint64_t> Stamp(const ActiveRegionLedger& ledger,
                                                            RegionKey key);
    void Project(RegionKey key,
                 Persistence::RegionDigestInputs& inputs,
                 std::string_view creature_bytes) const;

    static void Adopt(ActiveRegionLedger& ledger,
                      const GroundObjectStore& ground,
                      const FieldPageState& fields,
                      const luminumbra::fields::EnergyFieldState* energy,
                      const luminumbra::ai::CreatureSnapshot& creatures,
                      const std::filesystem::path& directory,
                      bool indexed,
                      const WorldStreamingState& chunks,
                      std::span<const IVec3> durable,
                      const std::stop_token& stop);
};
} // namespace Luminumbra::world
