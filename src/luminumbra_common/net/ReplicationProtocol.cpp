#include "ReplicationProtocol.h"

#include <limits>

#include "LockstepSession.h"

namespace Luminumbra::Net {

namespace {

// Little-endian fixed-width append helpers (the only on-wire encoders; identical
// discipline to LockstepSession's encoders).
void PutU8(std::vector<std::uint8_t>& out, std::uint8_t v) {
    out.push_back(v);
}
void PutU16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}
void PutU32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (std::size_t i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void PutU64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (std::size_t i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void PutI16(std::vector<std::uint8_t>& out, std::int16_t v) {
    PutU16(out, static_cast<std::uint16_t>(v));
}
void PutI32(std::vector<std::uint8_t>& out, std::int32_t v) {
    PutU32(out, static_cast<std::uint32_t>(v));
}

// Cursor reader (truncation-robust: every Get returns false past the end).
class Cursor {
public:
    explicit Cursor(const std::vector<std::uint8_t>& buf)
        : m_buf(buf) {}
    bool GetU8(std::uint8_t& v) {
        if (!Remaining(1))
            return false;
        v = m_buf[m_pos++];
        return true;
    }
    bool GetU16(std::uint16_t& v) {
        if (!Remaining(2))
            return false;
        v = static_cast<std::uint16_t>(static_cast<std::uint16_t>(m_buf[m_pos]) |
                                       (static_cast<std::uint16_t>(m_buf[m_pos + 1]) << 8));
        m_pos += 2;
        return true;
    }
    bool GetU32(std::uint32_t& v) {
        if (!Remaining(4))
            return false;
        v = 0;
        for (std::size_t i = 0; i < 4; ++i)
            v |= static_cast<std::uint32_t>(m_buf[m_pos + i]) << (8 * i);
        m_pos += 4;
        return true;
    }
    bool GetU64(std::uint64_t& v) {
        if (!Remaining(8))
            return false;
        v = 0;
        for (std::size_t i = 0; i < 8; ++i)
            v |= static_cast<std::uint64_t>(m_buf[m_pos + i]) << (8 * i);
        m_pos += 8;
        return true;
    }
    bool GetI16(std::int16_t& v) {
        std::uint16_t u;
        if (!GetU16(u))
            return false;
        v = static_cast<std::int16_t>(u);
        return true;
    }
    bool GetI32(std::int32_t& v) {
        std::uint32_t u;
        if (!GetU32(u))
            return false;
        v = static_cast<std::int32_t>(u);
        return true;
    }
    std::size_t RemainingBytes() const {
        return m_buf.size() - m_pos;
    }

private:
    bool Remaining(std::size_t n) const {
        return m_pos <= m_buf.size() && n <= m_buf.size() - m_pos;
    }

    const std::vector<std::uint8_t>& m_buf;
    std::size_t m_pos = 0;
};

// Validates the frame header + type and returns a cursor positioned at the payload.
bool OpenFrame(const std::vector<std::uint8_t>& frame, ReplMessageType expected, Cursor& cursor) {
    std::uint8_t type = 0;
    std::uint32_t len = 0;
    if (!cursor.GetU8(type) || !cursor.GetU32(len))
        return false;
    if (static_cast<ReplMessageType>(type) != expected)
        return false;
    return frame.size() - 5 == static_cast<std::size_t>(len);
}

} // namespace

std::vector<std::uint8_t> EncodeUsercmd(const UsercmdMsg& m) {
    std::vector<std::uint8_t> p;
    // Fixed wire size: five envelope bytes and nineteen payload bytes.
    p.reserve(5 + kUsercmdPayloadBytes);
    PutU8(p, static_cast<std::uint8_t>(ReplMessageType::Usercmd));
    PutU32(p, static_cast<std::uint32_t>(kUsercmdPayloadBytes));
    PutU64(p, m.tick);
    PutU32(p, m.player_id);
    PutI16(p, m.move_x);
    PutI16(p, m.move_z);
    PutI16(p, m.yaw_mrad);
    PutU8(p, m.action_bits);
    return p;
}

std::optional<std::size_t> SnapshotEncodedSize(std::size_t entity_count,
                                               std::size_t removed_count) {
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    std::size_t size = 37; // envelope, fixed header and both counts
    if (entity_count > (max - size) / 23u)
        return std::nullopt;
    size += 23u * entity_count;
    if (removed_count > (max - size) / 4u)
        return std::nullopt;
    return size + 4u * removed_count;
}

namespace {

template<typename EntityReader>
std::vector<std::uint8_t> EncodeSnapshotEntities(const SnapshotMsg& m,
                                                 std::size_t entity_count,
                                                 const EntityReader& read_entity) {
    const auto frame_size = SnapshotEncodedSize(entity_count, m.removed_ids.size());
    if (!frame_size || *frame_size > kMaxFramePayloadBytes)
        return {};
    // Reserve only after checking the complete size, before reading any entities.
    std::vector<std::uint8_t> p;
    p.reserve(*frame_size);
    PutU8(p, static_cast<std::uint8_t>(ReplMessageType::Snapshot));
    PutU32(p, static_cast<std::uint32_t>(*frame_size - 5u));
    PutU64(p, m.server_tick);
    PutU32(p, m.snapshot_seq);
    PutU32(p, m.delta_from_seq);
    PutU64(p, m.acked_usercmd_tick);
    PutU32(p, static_cast<std::uint32_t>(entity_count));
    for (std::size_t i = 0; i < entity_count; ++i) {
        const ReplEntityState& e = read_entity(i);
        PutU32(p, e.entity_id);
        PutI32(p, e.px_mm);
        PutI32(p, e.py_mm);
        PutI32(p, e.pz_mm);
        PutI16(p, e.yaw_mrad);
        PutU8(p, e.flags);
        PutU16(p, e.type_id);
        PutU8(p, e.anim_state);
        PutU8(p, e.anim_phase);
    }
    PutU32(p, static_cast<std::uint32_t>(m.removed_ids.size()));
    for (std::uint32_t id : m.removed_ids) {
        PutU32(p, id);
    }
    return p;
}

} // namespace

std::vector<std::uint8_t> EncodeSnapshot(const SnapshotMsg& m) {
    return EncodeSnapshot(m, m.entities);
}

std::vector<std::uint8_t> EncodeSnapshot(const SnapshotMsg& m,
                                         const std::vector<ReplEntityState>& entities) {
    return EncodeSnapshotEntities(
        m, entities.size(), [&](std::size_t index) -> const ReplEntityState& {
            return entities[index];
        });
}

std::vector<std::uint8_t>
EncodeSnapshot(const SnapshotMsg& m,
               std::size_t entity_count,
               const std::function<ReplEntityState(std::size_t)>& read_entity) {
    return EncodeSnapshotEntities(m, entity_count, read_entity);
}

std::vector<std::uint8_t> EncodeAck(const AckMsg& m) {
    std::vector<std::uint8_t> p;
    // Fixed wire size: five envelope bytes, one u32 and one u64.
    constexpr std::uint32_t payload_bytes = 12;
    p.reserve(5 + payload_bytes);
    PutU8(p, static_cast<std::uint8_t>(ReplMessageType::Ack));
    PutU32(p, payload_bytes);
    PutU32(p, m.snapshot_seq);
    PutU64(p, m.usercmd_tick);
    return p;
}

namespace {
bool IsContainerFrameType(ReplMessageType type) {
    return type == ReplMessageType::ContainerDelta || type == ReplMessageType::ContainerAck;
}
} // namespace

std::vector<std::uint8_t> EncodeContainerFrame(ReplMessageType type,
                                               const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> frame;
    if (!IsContainerFrameType(type) || payload.empty() ||
        payload.size() > kMaxContainerFramePayloadBytes)
        return frame;
    frame.reserve(5 + payload.size());
    PutU8(frame, static_cast<std::uint8_t>(type));
    PutU32(frame, static_cast<std::uint32_t>(payload.size()));
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

bool PeekReplMessageType(const std::vector<std::uint8_t>& frame, ReplMessageType& out_type) {
    if (frame.empty())
        return false;
    out_type = static_cast<ReplMessageType>(frame[0]);
    return true;
}

bool DecodeUsercmd(const std::vector<std::uint8_t>& frame, UsercmdMsg& out) {
    Cursor c(frame);
    if (frame.size() != 5 + kUsercmdPayloadBytes || !OpenFrame(frame, ReplMessageType::Usercmd, c))
        return false;
    return c.GetU64(out.tick) && c.GetU32(out.player_id) && c.GetI16(out.move_x) &&
           c.GetI16(out.move_z) && c.GetI16(out.yaw_mrad) && c.GetU8(out.action_bits);
}

bool DecodeSnapshot(const std::vector<std::uint8_t>& frame, SnapshotMsg& out) {
    Cursor c(frame);
    if (!OpenFrame(frame, ReplMessageType::Snapshot, c))
        return false;
    std::uint32_t count = 0;
    if (!c.GetU64(out.server_tick) || !c.GetU32(out.snapshot_seq) ||
        !c.GetU32(out.delta_from_seq) || !c.GetU64(out.acked_usercmd_tick) || !c.GetU32(count)) {
        return false;
    }
    // An entity is 4 u32s, 2 u16s and 3 u8s on the wire (23 bytes),
    // independent of struct padding. Check before reserve trusts the peer's count.
    constexpr std::size_t kEncodedEntityBytes = 23;
    if (count > c.RemainingBytes() / kEncodedEntityBytes)
        return false;
    out.entities.clear();
    out.entities.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ReplEntityState e;
        if (!c.GetU32(e.entity_id) || !c.GetI32(e.px_mm) || !c.GetI32(e.py_mm) ||
            !c.GetI32(e.pz_mm) || !c.GetI16(e.yaw_mrad) || !c.GetU8(e.flags) ||
            !c.GetU16(e.type_id) || !c.GetU8(e.anim_state) || !c.GetU8(e.anim_phase)) {
            return false;
        }
        out.entities.push_back(e);
    }
    std::uint32_t removed_count = 0;
    if (!c.GetU32(removed_count))
        return false;
    if (removed_count > c.RemainingBytes() / sizeof(std::uint32_t))
        return false;
    out.removed_ids.clear();
    out.removed_ids.reserve(removed_count);
    for (std::uint32_t i = 0; i < removed_count; ++i) {
        std::uint32_t id = 0;
        if (!c.GetU32(id))
            return false;
        out.removed_ids.push_back(id);
    }
    return true;
}

bool DecodeAck(const std::vector<std::uint8_t>& frame, AckMsg& out) {
    Cursor c(frame);
    if (!OpenFrame(frame, ReplMessageType::Ack, c))
        return false;
    return c.GetU32(out.snapshot_seq) && c.GetU64(out.usercmd_tick);
}

bool DecodeContainerFrame(const std::vector<std::uint8_t>& frame,
                          ReplMessageType expected,
                          std::vector<std::uint8_t>& payload) {
    Cursor c(frame);
    if (!IsContainerFrameType(expected) || !OpenFrame(frame, expected, c))
        return false;
    const std::size_t length = frame.size() - 5;
    if (length == 0 || length > kMaxContainerFramePayloadBytes)
        return false;
    payload.assign(frame.begin() + 5, frame.end());
    return true;
}

} // namespace Luminumbra::Net
