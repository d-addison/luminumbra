#pragma once

// Compact delta replication codec for SimulatedTraceField (server -> client).
//
// Standalone wire codec carried in dedicated ReplMessageType::TraceDelta / TraceAck
// envelopes, leaving SnapshotMsg, AckMsg and Body* wire encodings untouched.
//
// Rules:
//   * Only active cells whose revision differs from the client's acknowledged revision are
//     emitted, in canonical ascending (z, x) order. Cells that expired, cleared or left
//     the client's interest filter are emitted as compact 8-byte key removals.
//   * Late joiners start with an empty ack map and converge across one or more budgeted
//     frames to the server's exact simulated trace field state.
//   * Deltas are always built against ACKED revisions, so dropped or reordered unreliable
//     frames never strand a client.
//   * With an empty trace field and empty ack map, BuildTraceDelta returns an empty message
//     and EncodeTraceDelta returns zero bytes.

#include "SimulatedTraceField.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>
#include <vector>

namespace Luminumbra::world {

struct TraceReplCell {
    TraceCellKey key{};
    SimulatedTraceCell state{};

    [[nodiscard]] bool operator==(const TraceReplCell&) const = default;
};

struct TraceDeltaMsg {
    std::uint64_t server_tick = 0;
    std::vector<TraceReplCell> changed;
    std::vector<TraceCellKey> removed;

    [[nodiscard]] bool empty() const noexcept {
        return changed.empty() && removed.empty();
    }
};

struct TraceReplBudgets {
    std::size_t max_records = 128;  // changed + removed per message
    std::size_t max_bytes = 16'384; // encoded size; at least one record is always admitted
};

inline constexpr std::size_t kMaxTraceReplRecords = 1024;
inline constexpr std::size_t kMaxTraceReplBytes = 1u << 20;
inline constexpr std::size_t kMaxAckedTraceCells = SimulatedTraceField::kMaxCells;

using TraceAckedRevisions = std::map<TraceCellKey, std::uint32_t>;
using TraceInterestFilter = std::function<bool(TraceCellKey)>;

[[nodiscard]] TraceDeltaMsg BuildTraceDelta(const SimulatedTraceField& field,
                                            std::uint64_t server_tick,
                                            const TraceAckedRevisions& acked,
                                            const TraceReplBudgets& budgets = {},
                                            const TraceInterestFilter& interest = {});

[[nodiscard]] std::vector<std::uint8_t> EncodeTraceDelta(const TraceDeltaMsg& msg);
// Strict and bounded; `out` changes only on success. Empty input decodes to an empty message.
[[nodiscard]] bool DecodeTraceDelta(const std::vector<std::uint8_t>& frame, TraceDeltaMsg& out);

struct TraceAckMsg {
    std::vector<std::pair<TraceCellKey, std::uint32_t>> changed;
    std::vector<TraceCellKey> removed;

    [[nodiscard]] bool empty() const noexcept {
        return changed.empty() && removed.empty();
    }
};

[[nodiscard]] TraceAckMsg MakeTraceAck(const TraceDeltaMsg& applied);
[[nodiscard]] std::vector<std::uint8_t> EncodeTraceAck(const TraceAckMsg& msg);
// Strict and bounded; `out` changes only on success. Empty input decodes to an empty ack.
[[nodiscard]] bool DecodeTraceAck(const std::vector<std::uint8_t>& frame, TraceAckMsg& out);

void ApplyTraceDelta(SimulatedTraceField& mirror, const TraceDeltaMsg& msg);
void AckTraceDelta(TraceAckedRevisions& acked, const TraceDeltaMsg& msg);
void ApplyTraceAck(TraceAckedRevisions& acked, const TraceAckMsg& msg);

} // namespace Luminumbra::world
