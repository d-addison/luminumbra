#pragma once

// Container state replication (server -> client), delta against an acked baseline.
//
// Standalone wire codec: it does NOT change ReplicationProtocol's Snapshot message, its version
// or the existing entity-state encoding. ReplicationEndpoint carries these payloads in their own
// frame kinds (ContainerDelta server -> client, ContainerAck client -> server); see
// docs/prop-containers.md.
//
// Rules:
//   * Only containers whose revision differs from the client's acked revision are sent, each as
//     its full small state (at most 64 slots, each with its whole item state: condition, made
//     tick, tool serial and cell charge) and its charge anchor, sorted by id. Deltas are against
//     ACKED revisions, so a dropped message never strands the client: unacked changes are simply
//     sent again.
//   * Count and byte budgets bound every message. Containers beyond the budget are deferred and
//     go out after earlier ones are acked; the cap is on records and bytes, never on time.
//   * The lock code is a secret and is never sent; clients see only the locked flag.
//   * With no containers and nothing acked, BuildContainerDelta returns an empty message and
//     EncodeContainerDelta returns zero bytes (nothing is sent).
//   * Interest management is a caller predicate over container ids; containers outside it are
//     withheld, and ones the client holds that fall outside it are reported removed.

#include "ContainerTypes.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Containers {

struct ContainerReplState {
    std::uint64_t id = 0;
    std::string definition_id;
    LidState lid = LidState::Closed;
    bool locked = false;
    std::uint16_t settle_remaining = 0;
    std::uint32_t revision = 0;
    // See ContainerComponent::charge_since_tick; a change always rides a revision bump.
    std::uint64_t charge_since_tick = 0;
    std::vector<ItemStack> slots;
    bool operator==(const ContainerReplState&) const = default;
};

struct ContainerDeltaMsg {
    std::uint64_t server_tick = 0;
    std::vector<ContainerReplState> changed;
    std::vector<std::uint64_t> removed;
    [[nodiscard]] bool empty() const {
        return changed.empty() && removed.empty();
    }
};

struct ContainerReplBudgets {
    std::size_t max_records = 64;   // changed + removed per message
    std::size_t max_bytes = 16'384; // encoded size; at least one record is always allowed
};
inline constexpr std::size_t kMaxReplRecords = 1024;
inline constexpr std::size_t kMaxReplBytes = 1u << 20;

// id -> revision the client has acknowledged.
using AckedRevisions = std::map<std::uint64_t, std::uint32_t>;
using InterestFilter = std::function<bool(std::uint64_t)>;

[[nodiscard]] ContainerDeltaMsg BuildContainerDelta(const entt::registry& registry,
                                                    std::uint64_t server_tick,
                                                    const AckedRevisions& acked,
                                                    const ContainerReplBudgets& budgets = {},
                                                    const InterestFilter& interest = {});

[[nodiscard]] std::vector<std::uint8_t> EncodeContainerDelta(const ContainerDeltaMsg& msg);
// Strict and bounded; `out` changes only on success. Empty input is an empty message.
[[nodiscard]] bool DecodeContainerDelta(const std::vector<std::uint8_t>& frame,
                                        ContainerDeltaMsg& out,
                                        const ItemTraitsTable* items = nullptr);

// What a client reports back after applying a delta: the revisions it now holds and the ids it
// dropped. The server folds it into that client's AckedRevisions. Acks travel unreliably, so a
// lost one only causes a harmless resend.
struct ContainerAckMsg {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> changed;
    std::vector<std::uint64_t> removed;
    [[nodiscard]] bool empty() const {
        return changed.empty() && removed.empty();
    }
};
// The most acked revisions the server keeps per client; acks beyond it are ignored.
inline constexpr std::size_t kMaxAckedContainers = 65'536;

[[nodiscard]] ContainerAckMsg MakeContainerAck(const ContainerDeltaMsg& applied);
[[nodiscard]] std::vector<std::uint8_t> EncodeContainerAck(const ContainerAckMsg& msg);
// Strict and bounded; `out` changes only on success. Empty input is an empty ack.
[[nodiscard]] bool DecodeContainerAck(const std::vector<std::uint8_t>& frame, ContainerAckMsg& out);
void ApplyContainerAck(AckedRevisions& acked, const ContainerAckMsg& msg);

// Client mirror update, and the ack a client returns after applying a message.
void ApplyContainerDelta(std::map<std::uint64_t, ContainerReplState>& mirror,
                         const ContainerDeltaMsg& msg);
void AckContainerDelta(AckedRevisions& acked, const ContainerDeltaMsg& msg);

} // namespace Luminumbra::Containers
