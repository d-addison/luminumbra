#include "ReplicationProtocol.h"

#include "ComponentReplication.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <span>
#include <utility>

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

bool IsLowerHex64(const std::string& text) {
    return text.size() == kBodyDigestBytes * 2 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

void PutDigest(std::vector<std::uint8_t>& out, const std::string& hex) {
    const auto nibble = [](char c) -> std::uint8_t {
        return static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    for (std::size_t i = 0; i < hex.size(); i += 2)
        PutU8(out, static_cast<std::uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
}

bool GetDigest(Cursor& c, std::string& hex) {
    static constexpr char kDigits[] = "0123456789abcdef";
    hex.clear();
    hex.reserve(kBodyDigestBytes * 2);
    for (std::size_t i = 0; i < kBodyDigestBytes; ++i) {
        std::uint8_t byte = 0;
        if (!c.GetU8(byte))
            return false;
        hex.push_back(kDigits[byte >> 4]);
        hex.push_back(kDigits[byte & 0x0F]);
    }
    return true;
}

// Magic plus the fixed identity block. The caller has validated the identity.
void PutBodyIdentity(std::vector<std::uint8_t>& out, const BodyWireIdentity& id) {
    for (const char ch : kBodyMagic)
        PutU8(out, static_cast<std::uint8_t>(ch));
    PutU16(out, id.body_wire_version);
    PutU32(out, id.rules_revision);
    PutU8(out, id.residency);
    PutU16(out, id.tick_rate_hz);
    PutU32(out, id.pos_scale);
    PutU32(out, id.angle_scale);
    PutDigest(out, id.body_digest);
    PutDigest(out, id.rig_digest);
    PutDigest(out, id.item_digest);
    PutDigest(out, id.module_digest);
    PutU16(out, id.plugin_features);
    PutU16(out, id.state_bytes);
    PutU16(out, id.id_length);
    PutU16(out, id.events);
    PutU64(out, id.core_handling_mask);
    PutU8(out, id.modules ? 1 : 0);
    PutU32(out, id.policy_epoch);
    PutU8(out, id.max_command_lead_ticks);
}

bool GetBodyIdentity(Cursor& c, BodyWireIdentity& id) {
    for (const char ch : kBodyMagic) {
        std::uint8_t byte = 0;
        if (!c.GetU8(byte) || byte != static_cast<std::uint8_t>(ch))
            return false;
    }
    std::uint8_t modules = 0;
    if (!c.GetU16(id.body_wire_version) || !c.GetU32(id.rules_revision) || !c.GetU8(id.residency) ||
        !c.GetU16(id.tick_rate_hz) || !c.GetU32(id.pos_scale) || !c.GetU32(id.angle_scale) ||
        !GetDigest(c, id.body_digest) || !GetDigest(c, id.rig_digest) ||
        !GetDigest(c, id.item_digest) || !GetDigest(c, id.module_digest) ||
        !c.GetU16(id.plugin_features) || !c.GetU16(id.state_bytes) || !c.GetU16(id.id_length) ||
        !c.GetU16(id.events) || !c.GetU64(id.core_handling_mask) || !c.GetU8(modules) ||
        !c.GetU32(id.policy_epoch) || !c.GetU8(id.max_command_lead_ticks)) {
        return false;
    }
    if (modules > 1)
        return false;
    id.modules = modules == 1;
    return true;
}

} // namespace

std::string BodyIdentityProblem(const BodyWireIdentity& id) {
    if (id.body_wire_version != kBodyWireVersion)
        return "body wire version";
    if (id.residency > 1)
        return "residency";
    if (id.tick_rate_hz == 0)
        return "tick rate";
    if (id.pos_scale == 0 || id.angle_scale == 0)
        return "precision";
    if (!IsLowerHex64(id.body_digest))
        return "body digest";
    if (!IsLowerHex64(id.rig_digest))
        return "rig digest";
    if (!IsLowerHex64(id.item_digest))
        return "item digest";
    if (!IsLowerHex64(id.module_digest))
        return "module digest";
    if (id.plugin_features == 0 || id.state_bytes == 0 || id.id_length == 0 || id.events == 0)
        return "feature caps";
    if (id.max_command_lead_ticks > kMaxBodyCommandLeadTicks)
        return "command lead";
    return {};
}

BodyRejectReason BodyIdentityMismatch(const BodyWireIdentity& a, const BodyWireIdentity& b) {
    if (a.body_wire_version != b.body_wire_version)
        return BodyRejectReason::Version;
    if (a.rules_revision != b.rules_revision)
        return BodyRejectReason::RulesRevision;
    if (a.residency != b.residency)
        return BodyRejectReason::Residency;
    if (a.tick_rate_hz != b.tick_rate_hz)
        return BodyRejectReason::TickRate;
    if (a.pos_scale != b.pos_scale || a.angle_scale != b.angle_scale)
        return BodyRejectReason::Precision;
    if (a.body_digest != b.body_digest)
        return BodyRejectReason::BodyDigest;
    if (a.rig_digest != b.rig_digest)
        return BodyRejectReason::RigDigest;
    if (a.item_digest != b.item_digest)
        return BodyRejectReason::ItemDigest;
    if (a.module_digest != b.module_digest)
        return BodyRejectReason::ModuleDigest;
    if (a.plugin_features != b.plugin_features || a.state_bytes != b.state_bytes ||
        a.id_length != b.id_length || a.events != b.events)
        return BodyRejectReason::FeatureCaps;
    if (a.core_handling_mask != b.core_handling_mask || a.modules != b.modules)
        return BodyRejectReason::Features;
    if (a.policy_epoch != b.policy_epoch)
        return BodyRejectReason::PolicyEpoch;
    return BodyRejectReason::None;
}

const char* BodyRejectText(BodyRejectReason reason) {
    switch (reason) {
        case BodyRejectReason::None:
            return "none";
        case BodyRejectReason::Version:
            return "body wire version mismatch";
        case BodyRejectReason::RulesRevision:
            return "body rules revision mismatch";
        case BodyRejectReason::Residency:
            return "body residency mismatch";
        case BodyRejectReason::TickRate:
            return "body tick rate mismatch";
        case BodyRejectReason::Precision:
            return "body precision mismatch";
        case BodyRejectReason::BodyDigest:
            return "body digest mismatch";
        case BodyRejectReason::RigDigest:
            return "rig digest mismatch";
        case BodyRejectReason::ItemDigest:
            return "item digest mismatch";
        case BodyRejectReason::ModuleDigest:
            return "trusted module digest mismatch";
        case BodyRejectReason::FeatureCaps:
            return "body feature caps mismatch";
        case BodyRejectReason::Features:
            return "body allowed features mismatch";
        case BodyRejectReason::PolicyEpoch:
            return "body policy epoch mismatch";
        case BodyRejectReason::Lead:
            return "body command lead out of range";
        case BodyRejectReason::Malformed:
            return "malformed body handshake";
    }
    return "unknown body rejection";
}

std::uint8_t NegotiatedBodyLead(const BodyWireIdentity& local, const BodyWireIdentity& peer) {
    return (std::min)(local.max_command_lead_ticks, peer.max_command_lead_ticks);
}

std::vector<std::uint8_t> EncodeBodyHello(const BodyWireIdentity& identity) {
    if (!BodyIdentityProblem(identity).empty())
        return {};
    std::vector<std::uint8_t> p;
    p.reserve(5 + kBodyIdentityPayloadBytes);
    PutU8(p, static_cast<std::uint8_t>(ReplMessageType::BodyHello));
    PutU32(p, static_cast<std::uint32_t>(kBodyIdentityPayloadBytes));
    PutBodyIdentity(p, identity);
    return p;
}

std::vector<std::uint8_t> EncodeBodyHelloReply(const BodyHelloReplyMsg& reply) {
    if (!BodyIdentityProblem(reply.host).empty() ||
        (reply.accepted != (reply.reason == BodyRejectReason::None)) ||
        static_cast<std::uint8_t>(reply.reason) >= kBodyRejectReasonCount ||
        reply.command_lead_ticks > kMaxBodyCommandLeadTicks ||
        (!reply.accepted && reply.command_lead_ticks != 0)) {
        return {};
    }
    std::vector<std::uint8_t> p;
    p.reserve(5 + kBodyHelloReplyPayloadBytes);
    PutU8(p, static_cast<std::uint8_t>(ReplMessageType::BodyHelloReply));
    PutU32(p, static_cast<std::uint32_t>(kBodyHelloReplyPayloadBytes));
    PutU8(p, reply.accepted ? 1 : 0);
    PutU8(p, static_cast<std::uint8_t>(reply.reason));
    PutU8(p, reply.command_lead_ticks);
    PutBodyIdentity(p, reply.host);
    return p;
}

bool DecodeBodyHello(const std::vector<std::uint8_t>& frame, BodyWireIdentity& out) {
    Cursor c(frame);
    if (frame.size() != 5 + kBodyIdentityPayloadBytes ||
        !OpenFrame(frame, ReplMessageType::BodyHello, c))
        return false;
    BodyWireIdentity id;
    if (!GetBodyIdentity(c, id) || c.RemainingBytes() != 0 || EncodeBodyHello(id) != frame)
        return false;
    out = std::move(id);
    return true;
}

bool DecodeBodyHelloReply(const std::vector<std::uint8_t>& frame, BodyHelloReplyMsg& out) {
    Cursor c(frame);
    if (frame.size() != 5 + kBodyHelloReplyPayloadBytes ||
        !OpenFrame(frame, ReplMessageType::BodyHelloReply, c))
        return false;
    std::uint8_t accepted = 0;
    std::uint8_t reason = 0;
    BodyHelloReplyMsg reply;
    if (!c.GetU8(accepted) || !c.GetU8(reason) || !c.GetU8(reply.command_lead_ticks) ||
        accepted > 1 || reason >= kBodyRejectReasonCount || !GetBodyIdentity(c, reply.host) ||
        c.RemainingBytes() != 0) {
        return false;
    }
    reply.accepted = accepted == 1;
    reply.reason = static_cast<BodyRejectReason>(reason);
    if (EncodeBodyHelloReply(reply) != frame)
        return false;
    out = std::move(reply);
    return true;
}

bool PeekBodyWireVersion(const std::vector<std::uint8_t>& frame, std::uint16_t& version) {
    // BodyHello: envelope(5) magic(5) version(2). Reply: envelope(5) status(3) magic(5) version.
    std::size_t offset = 0;
    if (frame.empty())
        return false;
    if (frame[0] == static_cast<std::uint8_t>(ReplMessageType::BodyHello))
        offset = 5;
    else if (frame[0] == static_cast<std::uint8_t>(ReplMessageType::BodyHelloReply))
        offset = 5 + 3;
    else
        return false;
    if (frame.size() < offset + 5 + 2 ||
        !std::equal(std::begin(kBodyMagic), std::end(kBodyMagic), frame.begin() + offset)) {
        return false;
    }
    offset += 5;
    version = static_cast<std::uint16_t>(static_cast<std::uint16_t>(frame[offset]) |
                                         (static_cast<std::uint16_t>(frame[offset + 1]) << 8));
    return true;
}

// ---------------------------------------------------------------------------
// Body state, remote snapshot and control messages
// ---------------------------------------------------------------------------

std::uint64_t BodyHash64(const std::vector<std::uint8_t>& bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto b : bytes) {
        hash ^= b;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

namespace {

void PutHeader(std::vector<std::uint8_t>& out, ReplMessageType type) {
    PutU8(out, static_cast<std::uint8_t>(type));
    PutU32(out, 0);
}
std::vector<std::uint8_t> SealFrame(std::vector<std::uint8_t> out) {
    const auto payload = static_cast<std::uint32_t>(out.size() - 5);
    for (std::size_t i = 0; i < 4; ++i)
        out[1 + i] = static_cast<std::uint8_t>((payload >> (8 * i)) & 0xFF);
    return out;
}

void PutRecord(std::vector<std::uint8_t>& out, const BodyRecord& r) {
    PutU32(out, r.net_id);
    PutU32(out, r.generation);
    PutU32(out, r.parent_net_id);
    PutI32(out, r.px_mm);
    PutI32(out, r.py_mm);
    PutI32(out, r.pz_mm);
    PutU16(out, static_cast<std::uint16_t>(r.payload.size()));
    out.insert(out.end(), r.payload.begin(), r.payload.end());
}

bool GetRecord(Cursor& c, BodyRecord& r) {
    std::uint16_t len = 0;
    if (!c.GetU32(r.net_id) || !c.GetU32(r.generation) || !c.GetU32(r.parent_net_id) ||
        !c.GetI32(r.px_mm) || !c.GetI32(r.py_mm) || !c.GetI32(r.pz_mm) || !c.GetU16(len))
        return false;
    if (len > kMaxBodyRecordPayloadBytes || c.RemainingBytes() < len)
        return false;
    r.payload.resize(len);
    for (std::uint16_t i = 0; i < len; ++i) {
        std::uint8_t b = 0;
        if (!c.GetU8(b))
            return false;
        r.payload[i] = b;
    }
    return true;
}

bool StrictlyAscendingNonZero(const std::vector<std::uint32_t>& ids) {
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (ids[i] == 0 || (i != 0 && ids[i] <= ids[i - 1]))
            return false;
    }
    return true;
}

} // namespace

std::vector<std::uint8_t> EncodeBodyState(const BodyStateMsg& m) {
    const bool full = m.delta_from_seq == 0;
    if (m.bytes.empty() || m.bytes.size() > kMaxBodyOwnerStateBytes || m.state_seq == 0)
        return {};
    if (full && (m.baseline_hash != 0 || BodyHash64(m.bytes) != m.target_hash))
        return {};
    std::vector<std::uint8_t> out;
    PutHeader(out, ReplMessageType::BodyState);
    PutU8(out, kBodyStateVersion);
    PutU32(out, m.state_seq);
    PutU32(out, m.delta_from_seq);
    PutU64(out, m.server_tick);
    PutU64(out, m.consumed_tick);
    PutU32(out, m.control_epoch);
    PutU32(out, m.net_id);
    PutU32(out, m.generation);
    PutU64(out, m.target_hash);
    PutU64(out, m.baseline_hash);
    PutU16(out, static_cast<std::uint16_t>(m.bytes.size()));
    out.insert(out.end(), m.bytes.begin(), m.bytes.end());
    return SealFrame(std::move(out));
}

bool DecodeBodyState(const std::vector<std::uint8_t>& frame, BodyStateMsg& out) {
    Cursor c(frame);
    if (!OpenFrame(frame, ReplMessageType::BodyState, c))
        return false;
    std::uint8_t version = 0;
    std::uint16_t len = 0;
    BodyStateMsg m;
    if (!c.GetU8(version) || version != kBodyStateVersion || !c.GetU32(m.state_seq) ||
        !c.GetU32(m.delta_from_seq) || !c.GetU64(m.server_tick) || !c.GetU64(m.consumed_tick) ||
        !c.GetU32(m.control_epoch) || !c.GetU32(m.net_id) || !c.GetU32(m.generation) ||
        !c.GetU64(m.target_hash) || !c.GetU64(m.baseline_hash) || !c.GetU16(len))
        return false;
    if (len == 0 || len > kMaxBodyOwnerStateBytes || c.RemainingBytes() != len)
        return false;
    m.bytes.resize(len);
    for (std::uint16_t i = 0; i < len; ++i) {
        std::uint8_t b = 0;
        if (!c.GetU8(b))
            return false;
        m.bytes[i] = b;
    }
    if (EncodeBodyState(m) != frame)
        return false;
    out = std::move(m);
    return true;
}

std::size_t EncodedBodyRecordSize(const BodyRecord& record) {
    return kBodyRecordHeaderBytes + record.payload.size();
}

bool BodyRecordSetValid(const std::vector<BodyRecord>& records) {
    if (records.size() > kMaxBodyPageRecords)
        return false;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        if (r.net_id == 0 || (i != 0 && r.net_id <= records[i - 1].net_id))
            return false;
        if (r.payload.size() > kMaxBodyRecordPayloadBytes || r.parent_net_id == r.net_id)
            return false;
    }
    // Every parent is present, and following parents always reaches a root.
    for (const auto& r : records) {
        auto at = &r;
        for (std::size_t hops = 0; at->parent_net_id != 0; ++hops) {
            if (hops > records.size())
                return false; // a cycle
            const auto parent = std::lower_bound(
                records.begin(),
                records.end(),
                at->parent_net_id,
                [](const BodyRecord& rec, std::uint32_t id) { return rec.net_id < id; });
            if (parent == records.end() || parent->net_id != at->parent_net_id)
                return false; // a missing parent
            at = &*parent;
        }
    }
    return true;
}

std::uint64_t BodyRecordSetHash(const std::vector<BodyRecord>& records) {
    auto sorted = records;
    std::sort(sorted.begin(), sorted.end(), [](const BodyRecord& a, const BodyRecord& b) {
        return a.net_id < b.net_id;
    });
    std::vector<std::uint8_t> bytes;
    for (const auto& r : sorted)
        PutRecord(bytes, r);
    return BodyHash64(bytes);
}

std::vector<std::uint8_t> EncodeBodySnapshot(const BodySnapshotMsg& m) {
    if (m.snapshot_seq == 0 || m.records.size() > kMaxBodyPageRecords ||
        m.removed.size() > kMaxBodyPageRecords || !StrictlyAscendingNonZero(m.removed))
        return {};
    const bool full = m.delta_from_seq == 0;
    if (full) {
        if (!m.removed.empty() || !BodyRecordSetValid(m.records) ||
            BodyRecordSetHash(m.records) != m.target_hash)
            return {};
    } else {
        std::vector<std::uint32_t> ids;
        for (const auto& r : m.records) {
            if (r.payload.size() > kMaxBodyRecordPayloadBytes || r.net_id == 0)
                return {};
            ids.push_back(r.net_id);
        }
        if (!StrictlyAscendingNonZero(ids))
            return {};
        for (const auto id : m.removed) {
            if (std::binary_search(ids.begin(), ids.end(), id))
                return {};
        }
    }
    std::vector<std::uint8_t> out;
    PutHeader(out, ReplMessageType::BodySnapshot);
    PutU8(out, kBodySnapshotVersion);
    PutU32(out, m.snapshot_seq);
    PutU32(out, m.delta_from_seq);
    PutU64(out, m.server_tick);
    PutU32(out, m.interest_epoch);
    PutU64(out, m.target_hash);
    PutU8(out, static_cast<std::uint8_t>(m.records.size()));
    for (const auto& r : m.records)
        PutRecord(out, r);
    PutU8(out, static_cast<std::uint8_t>(m.removed.size()));
    for (const auto id : m.removed)
        PutU32(out, id);
    return SealFrame(std::move(out));
}

bool DecodeBodySnapshot(const std::vector<std::uint8_t>& frame, BodySnapshotMsg& out) {
    Cursor c(frame);
    if (!OpenFrame(frame, ReplMessageType::BodySnapshot, c))
        return false;
    std::uint8_t version = 0;
    std::uint8_t count = 0;
    BodySnapshotMsg m;
    if (!c.GetU8(version) || version != kBodySnapshotVersion || !c.GetU32(m.snapshot_seq) ||
        !c.GetU32(m.delta_from_seq) || !c.GetU64(m.server_tick) || !c.GetU32(m.interest_epoch) ||
        !c.GetU64(m.target_hash) || !c.GetU8(count) || count > kMaxBodyPageRecords)
        return false;
    for (std::uint8_t i = 0; i < count; ++i) {
        BodyRecord r;
        if (!GetRecord(c, r))
            return false;
        m.records.push_back(std::move(r));
    }
    std::uint8_t removed = 0;
    if (!c.GetU8(removed) || removed > kMaxBodyPageRecords)
        return false;
    for (std::uint8_t i = 0; i < removed; ++i) {
        std::uint32_t id = 0;
        if (!c.GetU32(id))
            return false;
        m.removed.push_back(id);
    }
    if (c.RemainingBytes() != 0 || EncodeBodySnapshot(m) != frame)
        return false;
    out = std::move(m);
    return true;
}

std::vector<std::uint8_t> EncodeBodyControl(const BodyControlMsg& m) {
    const auto kind = static_cast<std::uint8_t>(m.kind);
    if (kind < static_cast<std::uint8_t>(BodyControlKind::Setup) ||
        kind > static_cast<std::uint8_t>(BodyControlKind::Effect) ||
        m.payload.size() > kMaxBodyControlPayloadBytes || m.message_sequence == 0)
        return {};
    std::vector<std::uint8_t> out;
    PutHeader(out, ReplMessageType::BodyControl);
    PutU8(out, kBodyControlVersion);
    PutU32(out, m.message_sequence);
    PutU32(out, m.control_epoch);
    PutU8(out, kind);
    PutU32(out, m.net_id);
    PutU32(out, m.generation);
    PutU16(out, static_cast<std::uint16_t>(m.payload.size()));
    out.insert(out.end(), m.payload.begin(), m.payload.end());
    return SealFrame(std::move(out));
}

bool DecodeBodyControl(const std::vector<std::uint8_t>& frame, BodyControlMsg& out) {
    Cursor c(frame);
    if (!OpenFrame(frame, ReplMessageType::BodyControl, c))
        return false;
    std::uint8_t version = 0;
    std::uint8_t kind = 0;
    std::uint16_t len = 0;
    BodyControlMsg m;
    if (!c.GetU8(version) || version != kBodyControlVersion || !c.GetU32(m.message_sequence) ||
        !c.GetU32(m.control_epoch) || !c.GetU8(kind) || !c.GetU32(m.net_id) ||
        !c.GetU32(m.generation) || !c.GetU16(len))
        return false;
    if (len > kMaxBodyControlPayloadBytes || c.RemainingBytes() != len)
        return false;
    m.kind = static_cast<BodyControlKind>(kind);
    m.payload.resize(len);
    for (std::uint16_t i = 0; i < len; ++i) {
        std::uint8_t b = 0;
        if (!c.GetU8(b))
            return false;
        m.payload[i] = b;
    }
    if (EncodeBodyControl(m) != frame)
        return false;
    out = std::move(m);
    return true;
}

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

// Writes little-endian fields into a buffer sized up front. The snapshot
// encoder knows its exact frame size, so it writes in place instead of
// appending; GCC 15 reported -Wfree-nonheap-object on the inlined append path.
class FixedWriter {
public:
    explicit FixedWriter(std::span<std::uint8_t> out)
        : m_out(out) {}
    void U8(std::uint8_t v) {
        if (m_pos < m_out.size())
            m_out[m_pos] = v;
        ++m_pos;
    }
    void U16(std::uint16_t v) {
        U8(static_cast<std::uint8_t>(v & 0xFF));
        U8(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    }
    void U32(std::uint32_t v) {
        for (std::size_t i = 0; i < 4; ++i)
            U8(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
    void U64(std::uint64_t v) {
        for (std::size_t i = 0; i < 8; ++i)
            U8(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
    void I16(std::int16_t v) {
        U16(static_cast<std::uint16_t>(v));
    }
    void I32(std::int32_t v) {
        U32(static_cast<std::uint32_t>(v));
    }
    // True when exactly the whole buffer was written.
    [[nodiscard]] bool Complete() const {
        return m_pos == m_out.size();
    }

private:
    std::span<std::uint8_t> m_out;
    std::size_t m_pos = 0;
};

template<typename EntityReader>
std::vector<std::uint8_t> EncodeSnapshotEntities(const SnapshotMsg& m,
                                                 std::size_t entity_count,
                                                 const EntityReader& read_entity) {
    const auto frame_size = SnapshotEncodedSize(entity_count, m.removed_ids.size());
    if (!frame_size || *frame_size > kMaxFramePayloadBytes)
        return {};
    // Size only after checking the complete size, before reading any entities.
    std::vector<std::uint8_t> p(*frame_size);
    FixedWriter w(p);
    w.U8(static_cast<std::uint8_t>(ReplMessageType::Snapshot));
    w.U32(static_cast<std::uint32_t>(*frame_size - 5u));
    w.U64(m.server_tick);
    w.U32(m.snapshot_seq);
    w.U32(m.delta_from_seq);
    w.U64(m.acked_usercmd_tick);
    w.U32(static_cast<std::uint32_t>(entity_count));
    for (std::size_t i = 0; i < entity_count; ++i) {
        const ReplEntityState& e = read_entity(i);
        w.U32(e.entity_id);
        w.I32(e.px_mm);
        w.I32(e.py_mm);
        w.I32(e.pz_mm);
        w.I16(e.yaw_mrad);
        w.U8(e.flags);
        w.U16(e.type_id);
        w.U8(e.anim_state);
        w.U8(e.anim_phase);
    }
    w.U32(static_cast<std::uint32_t>(m.removed_ids.size()));
    for (std::uint32_t id : m.removed_ids) {
        w.U32(id);
    }
    // The size formula and the field list must agree; refuse a mismatched frame.
    if (!w.Complete())
        return {};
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
bool IsTraceFrameType(ReplMessageType type) {
    return type == ReplMessageType::TraceDelta || type == ReplMessageType::TraceAck;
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

std::vector<std::uint8_t> EncodeTraceFrame(ReplMessageType type,
                                           const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> frame;
    if (!IsTraceFrameType(type) || payload.empty() || payload.size() > kMaxTraceFramePayloadBytes)
        return frame;
    frame.reserve(5 + payload.size());
    PutU8(frame, static_cast<std::uint8_t>(type));
    PutU32(frame, static_cast<std::uint32_t>(payload.size()));
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

namespace {
std::vector<std::uint8_t> EncodeSlice(ReplMessageType type,
                                      std::size_t max_packet,
                                      const std::vector<std::uint8_t>& packet,
                                      std::size_t offset,
                                      std::size_t limit) {
    if (offset >= packet.size() || limit <= kSliceHeaderBytes || packet.size() > max_packet)
        return {};
    const auto count = std::min(limit - kSliceHeaderBytes, packet.size() - offset);
    std::vector<std::uint8_t> frame;
    frame.reserve(kSliceHeaderBytes + count);
    PutHeader(frame, type);
    PutU8(frame,
          static_cast<std::uint8_t>((offset == 0 ? 1 : 0) |
                                    (offset + count == packet.size() ? 2 : 0)));
    frame.insert(frame.end(), packet.data() + offset, packet.data() + offset + count);
    return SealFrame(std::move(frame));
}

bool DecodeSlice(ReplMessageType type,
                 std::size_t max_packet,
                 const std::vector<std::uint8_t>& frame,
                 std::vector<std::uint8_t>& partial,
                 std::vector<std::uint8_t>& packet) {
    Cursor cursor(frame);
    std::uint8_t flags = 0;
    if (!OpenFrame(frame, type, cursor) || !cursor.GetU8(flags) || flags > 3 ||
        !cursor.RemainingBytes() || cursor.RemainingBytes() > max_packet)
        return false;
    const auto begin = frame.begin() + kSliceHeaderBytes;
    if (flags == 3) {
        packet.assign(begin, frame.end());
        return true;
    }
    if (flags == 1)
        partial.clear();
    else if (partial.empty())
        return false;
    if (partial.size() + cursor.RemainingBytes() > max_packet) {
        partial.clear();
        return false;
    }
    partial.insert(partial.end(), begin, frame.end());
    if (flags != 2)
        return false;
    packet.swap(partial);
    partial.clear();
    return true;
}

} // namespace

std::vector<std::uint8_t> EncodeDestructionFrame(const std::vector<std::uint8_t>& packet,
                                                 std::size_t offset,
                                                 std::size_t limit) {
    return EncodeSlice(
        ReplMessageType::Destruction, kMaxDestructionPacketBytes, packet, offset, limit);
}

bool DecodeDestructionFrame(const std::vector<std::uint8_t>& frame,
                            std::vector<std::uint8_t>& partial,
                            std::vector<std::uint8_t>& packet) {
    return DecodeSlice(
        ReplMessageType::Destruction, kMaxDestructionPacketBytes, frame, partial, packet);
}

std::vector<std::uint8_t> EncodeComponentFrame(const std::vector<std::uint8_t>& packet,
                                               std::size_t offset,
                                               std::size_t limit) {
    return EncodeSlice(
        ReplMessageType::Components, kMaxComponentPacketBytes, packet, offset, limit);
}

bool DecodeComponentFrame(const std::vector<std::uint8_t>& frame,
                          std::vector<std::uint8_t>& partial,
                          std::vector<std::uint8_t>& packet) {
    return DecodeSlice(
        ReplMessageType::Components, kMaxComponentPacketBytes, frame, partial, packet);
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

bool DecodeTraceFrame(const std::vector<std::uint8_t>& frame,
                      ReplMessageType expected,
                      std::vector<std::uint8_t>& payload) {
    Cursor c(frame);
    if (!IsTraceFrameType(expected) || !OpenFrame(frame, expected, c))
        return false;
    const std::size_t length = frame.size() - 5;
    if (length == 0 || length > kMaxTraceFramePayloadBytes)
        return false;
    payload.assign(frame.begin() + 5, frame.end());
    return true;
}

} // namespace Luminumbra::Net
