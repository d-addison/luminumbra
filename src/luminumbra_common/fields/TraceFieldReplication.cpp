#include "TraceFieldReplication.h"

#include <algorithm>
#include <array>

namespace Luminumbra::world {
namespace {

constexpr std::array<std::uint8_t, 4> kDeltaMagic = {'T', 'D', 'F', '1'};
constexpr std::array<std::uint8_t, 4> kAckMagic = {'T', 'D', 'A', '1'};
constexpr std::size_t kDeltaHeaderBytes = 4 + 8 + 2 + 2;
constexpr std::size_t kDeltaChangedRecordBytes = 4 + 4 + 4 + 1 + 1 + 2 + 2 + 8 + 8 + 4;
constexpr std::size_t kKeyBytes = 4 + 4;
constexpr std::size_t kAckHeaderBytes = 4 + 2 + 2;
constexpr std::size_t kAckChangedRecordBytes = 4 + 4 + 4;

void PutU(std::vector<std::uint8_t>& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        out.push_back(static_cast<std::uint8_t>((value >> (8u * i)) & 0xffu));
    }
}

class ReplReader {
public:
    explicit ReplReader(const std::vector<std::uint8_t>& bytes) noexcept
        : m_bytes(bytes) {}

    bool MatchMagic(const std::array<std::uint8_t, 4>& magic) noexcept {
        if (m_bytes.size() - m_pos < magic.size()) {
            return false;
        }
        for (std::size_t i = 0; i < magic.size(); ++i) {
            if (m_bytes[m_pos + i] != magic[i]) {
                return false;
            }
        }
        m_pos += magic.size();
        return true;
    }

    bool ReadU(std::uint64_t& value, unsigned width) noexcept {
        if (m_bytes.size() - m_pos < width) {
            return false;
        }
        value = 0;
        for (unsigned i = 0; i < width; ++i) {
            value |= static_cast<std::uint64_t>(m_bytes[m_pos + i]) << (8u * i);
        }
        m_pos += width;
        return true;
    }

    bool ReadI32(std::int32_t& out) noexcept {
        std::uint64_t raw = 0;
        if (!ReadU(raw, 4)) {
            return false;
        }
        out = static_cast<std::int32_t>(static_cast<std::uint32_t>(raw));
        return true;
    }

    bool ReadI16(std::int16_t& out) noexcept {
        std::uint64_t raw = 0;
        if (!ReadU(raw, 2)) {
            return false;
        }
        out = static_cast<std::int16_t>(static_cast<std::uint16_t>(raw));
        return true;
    }

    [[nodiscard]] bool done() const noexcept {
        return m_pos == m_bytes.size();
    }

private:
    const std::vector<std::uint8_t>& m_bytes;
    std::size_t m_pos = 0;
};

} // namespace

TraceDeltaMsg BuildTraceDelta(const SimulatedTraceField& field,
                              std::uint64_t server_tick,
                              const TraceAckedRevisions& acked,
                              const TraceReplBudgets& budgets,
                              const TraceInterestFilter& interest) {
    TraceDeltaMsg msg;
    msg.server_tick = server_tick;
    if (field.empty() && acked.empty()) {
        return msg;
    }
    const std::size_t max_records = std::min(budgets.max_records, kMaxTraceReplRecords);
    const std::size_t max_bytes = std::min(budgets.max_bytes, kMaxTraceReplBytes);
    if (max_records == 0) {
        return msg;
    }

    std::size_t bytes = kDeltaHeaderBytes;
    for (const auto& [key, cell] : field.cells()) {
        if (interest && !interest(key)) {
            continue;
        }
        const auto held = acked.find(key);
        if (held != acked.end() && held->second == cell.revision) {
            continue;
        }
        const std::size_t emitted = msg.changed.size() + msg.removed.size();
        if (emitted >= max_records ||
            (emitted != 0 && bytes + kDeltaChangedRecordBytes > max_bytes)) {
            break;
        }
        msg.changed.push_back(TraceReplCell{.key = key, .state = cell});
        bytes += kDeltaChangedRecordBytes;
    }

    for (const auto& [key, revision] : acked) {
        (void)revision;
        const bool still_visible = field.find_cell(key) != nullptr && (!interest || interest(key));
        if (still_visible) {
            continue;
        }
        const std::size_t emitted = msg.changed.size() + msg.removed.size();
        if (emitted >= max_records || (emitted != 0 && bytes + kKeyBytes > max_bytes)) {
            break;
        }
        msg.removed.push_back(key);
        bytes += kKeyBytes;
    }
    return msg;
}

std::vector<std::uint8_t> EncodeTraceDelta(const TraceDeltaMsg& msg) {
    std::vector<std::uint8_t> out;
    if (msg.empty()) {
        return out;
    }
    const std::size_t total_records = msg.changed.size() + msg.removed.size();
    const std::size_t total_bytes = kDeltaHeaderBytes +
                                    msg.changed.size() * kDeltaChangedRecordBytes +
                                    msg.removed.size() * kKeyBytes;
    if (total_records > kMaxTraceReplRecords || total_bytes > kMaxTraceReplBytes) {
        return out;
    }
    out.reserve(total_bytes);
    out.insert(out.end(), kDeltaMagic.begin(), kDeltaMagic.end());
    PutU(out, msg.server_tick, 8);
    PutU(out, msg.changed.size(), 2);
    PutU(out, msg.removed.size(), 2);
    for (const auto& entry : msg.changed) {
        PutU(out, static_cast<std::uint32_t>(entry.key.x), 4);
        PutU(out, static_cast<std::uint32_t>(entry.key.z), 4);
        PutU(out, static_cast<std::uint32_t>(entry.state.height_mm), 4);
        PutU(out, entry.state.flags, 1);
        PutU(out, static_cast<std::uint8_t>(entry.state.actor), 1);
        PutU(out, static_cast<std::uint16_t>(entry.state.dir_x_milli), 2);
        PutU(out, static_cast<std::uint16_t>(entry.state.dir_z_milli), 2);
        PutU(out, entry.state.last_stamp_tick, 8);
        PutU(out, entry.state.burn_expiry_tick, 8);
        PutU(out, entry.state.revision, 4);
    }
    for (const auto& key : msg.removed) {
        PutU(out, static_cast<std::uint32_t>(key.x), 4);
        PutU(out, static_cast<std::uint32_t>(key.z), 4);
    }
    return out;
}

bool DecodeTraceDelta(const std::vector<std::uint8_t>& frame, TraceDeltaMsg& out) {
    if (frame.empty()) {
        out = {};
        return true;
    }
    if (frame.size() > kMaxTraceReplBytes || frame.size() < kDeltaHeaderBytes) {
        return false;
    }
    ReplReader reader(frame);
    TraceDeltaMsg msg;
    std::uint64_t changed = 0;
    std::uint64_t removed = 0;
    if (!reader.MatchMagic(kDeltaMagic) || !reader.ReadU(msg.server_tick, 8) ||
        !reader.ReadU(changed, 2) || !reader.ReadU(removed, 2) || changed + removed == 0 ||
        changed + removed > kMaxTraceReplRecords) {
        return false;
    }
    const std::size_t expected_bytes =
        kDeltaHeaderBytes + static_cast<std::size_t>(changed) * kDeltaChangedRecordBytes +
        static_cast<std::size_t>(removed) * kKeyBytes;
    if (frame.size() != expected_bytes) {
        return false;
    }

    msg.changed.reserve(static_cast<std::size_t>(changed));
    for (std::uint64_t i = 0; i < changed; ++i) {
        TraceReplCell entry{};
        std::uint64_t flags = 0;
        std::uint64_t actor = 0;
        std::uint64_t revision = 0;
        if (!reader.ReadI32(entry.key.x) || !reader.ReadI32(entry.key.z) ||
            !reader.ReadI32(entry.state.height_mm) || !reader.ReadU(flags, 1) ||
            !reader.ReadU(actor, 1) || !reader.ReadI16(entry.state.dir_x_milli) ||
            !reader.ReadI16(entry.state.dir_z_milli) ||
            !reader.ReadU(entry.state.last_stamp_tick, 8) ||
            !reader.ReadU(entry.state.burn_expiry_tick, 8) || !reader.ReadU(revision, 4)) {
            return false;
        }
        entry.state.flags = static_cast<std::uint8_t>(flags);
        entry.state.actor = static_cast<TraceActorKind>(actor);
        entry.state.revision = static_cast<std::uint32_t>(revision);
        if (entry.state.revision == 0 || !SimulatedTraceField::valid_key(entry.key) ||
            !SimulatedTraceField::valid_cell_state(entry.state)) {
            return false;
        }
        if (i != 0 && !(msg.changed.back().key < entry.key)) {
            return false;
        }
        msg.changed.push_back(entry);
    }

    msg.removed.reserve(static_cast<std::size_t>(removed));
    for (std::uint64_t i = 0; i < removed; ++i) {
        TraceCellKey key{};
        if (!reader.ReadI32(key.x) || !reader.ReadI32(key.z) ||
            !SimulatedTraceField::valid_key(key)) {
            return false;
        }
        if (i != 0 && !(msg.removed.back() < key)) {
            return false;
        }
        msg.removed.push_back(key);
    }
    if (!reader.done()) {
        return false;
    }
    out = std::move(msg);
    return true;
}

TraceAckMsg MakeTraceAck(const TraceDeltaMsg& applied) {
    TraceAckMsg ack;
    ack.changed.reserve(applied.changed.size());
    for (const auto& entry : applied.changed) {
        ack.changed.emplace_back(entry.key, entry.state.revision);
    }
    ack.removed = applied.removed;
    return ack;
}

std::vector<std::uint8_t> EncodeTraceAck(const TraceAckMsg& msg) {
    std::vector<std::uint8_t> out;
    if (msg.empty()) {
        return out;
    }
    const std::size_t total_records = msg.changed.size() + msg.removed.size();
    const std::size_t total_bytes = kAckHeaderBytes + msg.changed.size() * kAckChangedRecordBytes +
                                    msg.removed.size() * kKeyBytes;
    if (total_records > kMaxTraceReplRecords || total_bytes > kMaxTraceReplBytes) {
        return out;
    }
    out.reserve(total_bytes);
    out.insert(out.end(), kAckMagic.begin(), kAckMagic.end());
    PutU(out, msg.changed.size(), 2);
    PutU(out, msg.removed.size(), 2);
    for (const auto& [key, revision] : msg.changed) {
        PutU(out, static_cast<std::uint32_t>(key.x), 4);
        PutU(out, static_cast<std::uint32_t>(key.z), 4);
        PutU(out, revision, 4);
    }
    for (const auto& key : msg.removed) {
        PutU(out, static_cast<std::uint32_t>(key.x), 4);
        PutU(out, static_cast<std::uint32_t>(key.z), 4);
    }
    return out;
}

bool DecodeTraceAck(const std::vector<std::uint8_t>& frame, TraceAckMsg& out) {
    if (frame.empty()) {
        out = {};
        return true;
    }
    if (frame.size() > kMaxTraceReplBytes || frame.size() < kAckHeaderBytes) {
        return false;
    }
    ReplReader reader(frame);
    std::uint64_t changed = 0;
    std::uint64_t removed = 0;
    if (!reader.MatchMagic(kAckMagic) || !reader.ReadU(changed, 2) || !reader.ReadU(removed, 2) ||
        changed + removed == 0 || changed + removed > kMaxTraceReplRecords) {
        return false;
    }
    const std::size_t expected_bytes = kAckHeaderBytes +
                                       static_cast<std::size_t>(changed) * kAckChangedRecordBytes +
                                       static_cast<std::size_t>(removed) * kKeyBytes;
    if (frame.size() != expected_bytes) {
        return false;
    }

    TraceAckMsg msg;
    msg.changed.reserve(static_cast<std::size_t>(changed));
    for (std::uint64_t i = 0; i < changed; ++i) {
        TraceCellKey key{};
        std::uint64_t revision = 0;
        if (!reader.ReadI32(key.x) || !reader.ReadI32(key.z) || !reader.ReadU(revision, 4) ||
            revision == 0 || !SimulatedTraceField::valid_key(key)) {
            return false;
        }
        msg.changed.emplace_back(key, static_cast<std::uint32_t>(revision));
    }
    msg.removed.reserve(static_cast<std::size_t>(removed));
    for (std::uint64_t i = 0; i < removed; ++i) {
        TraceCellKey key{};
        if (!reader.ReadI32(key.x) || !reader.ReadI32(key.z) ||
            !SimulatedTraceField::valid_key(key)) {
            return false;
        }
        msg.removed.push_back(key);
    }
    if (!reader.done()) {
        return false;
    }
    out = std::move(msg);
    return true;
}

void ApplyTraceDelta(SimulatedTraceField& mirror, const TraceDeltaMsg& msg) {
    for (const auto& key : msg.removed) {
        (void)mirror.erase_cell(key);
    }
    for (const auto& entry : msg.changed) {
        (void)mirror.upsert_cell(entry.key, entry.state);
    }
}

void AckTraceDelta(TraceAckedRevisions& acked, const TraceDeltaMsg& msg) {
    for (const auto& entry : msg.changed) {
        acked[entry.key] = entry.state.revision;
    }
    for (const auto& key : msg.removed) {
        acked.erase(key);
    }
}

void ApplyTraceAck(TraceAckedRevisions& acked, const TraceAckMsg& msg) {
    for (const auto& [key, revision] : msg.changed) {
        if (acked.size() >= kMaxAckedTraceCells && !acked.contains(key)) {
            continue;
        }
        acked[key] = revision;
    }
    for (const auto& key : msg.removed) {
        acked.erase(key);
    }
}

} // namespace Luminumbra::world
