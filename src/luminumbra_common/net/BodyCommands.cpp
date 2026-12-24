#include "BodyCommands.h"

#include <algorithm>
#include <tuple>
#include <utility>

#include "body/BodyCodec.h"

namespace Luminumbra::Net {

namespace {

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

// Truncation-robust little-endian reader over a frame payload.
class Reader {
public:
    Reader(const std::vector<std::uint8_t>& buf, std::size_t pos)
        : m_buf(buf)
        , m_pos(pos) {}
    bool U8(std::uint8_t& v) {
        if (!Has(1))
            return false;
        v = m_buf[m_pos++];
        return true;
    }
    bool U16(std::uint16_t& v) {
        if (!Has(2))
            return false;
        v = static_cast<std::uint16_t>(m_buf[m_pos] | (m_buf[m_pos + 1] << 8));
        m_pos += 2;
        return true;
    }
    bool U32(std::uint32_t& v) {
        if (!Has(4))
            return false;
        v = 0;
        for (std::size_t i = 0; i < 4; ++i)
            v |= static_cast<std::uint32_t>(m_buf[m_pos + i]) << (8 * i);
        m_pos += 4;
        return true;
    }
    bool U64(std::uint64_t& v) {
        if (!Has(8))
            return false;
        v = 0;
        for (std::size_t i = 0; i < 8; ++i)
            v |= static_cast<std::uint64_t>(m_buf[m_pos + i]) << (8 * i);
        m_pos += 8;
        return true;
    }
    bool Bytes(std::size_t n, std::vector<std::uint8_t>& out) {
        if (!Has(n))
            return false;
        out.assign(m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos),
                   m_buf.begin() + static_cast<std::ptrdiff_t>(m_pos + n));
        m_pos += n;
        return true;
    }
    [[nodiscard]] std::size_t Remaining() const {
        return m_buf.size() - m_pos;
    }

private:
    [[nodiscard]] bool Has(std::size_t n) const {
        return m_pos <= m_buf.size() && n <= m_buf.size() - m_pos;
    }
    const std::vector<std::uint8_t>& m_buf;
    std::size_t m_pos;
};

std::vector<std::uint8_t> Begin(ReplMessageType type) {
    std::vector<std::uint8_t> frame;
    PutU8(frame, static_cast<std::uint8_t>(type));
    PutU32(frame, 0);
    return frame;
}

std::vector<std::uint8_t> Finish(std::vector<std::uint8_t> frame) {
    const auto payload = static_cast<std::uint32_t>(frame.size() - 5);
    for (std::size_t i = 0; i < 4; ++i)
        frame[1 + i] = static_cast<std::uint8_t>((payload >> (8 * i)) & 0xFF);
    return frame;
}

// Header check: the expected tag and an exact payload length.
bool Open(const std::vector<std::uint8_t>& frame, ReplMessageType expected) {
    Reader head(frame, 0);
    std::uint8_t type = 0;
    std::uint32_t len = 0;
    if (!head.U8(type) || !head.U32(len))
        return false;
    return static_cast<ReplMessageType>(type) == expected && frame.size() - 5 == len;
}

bool EnvelopeShapeOk(const BodyCommandEnvelope& e) {
    if (e.commands.empty() || e.commands.size() > kBodyEnvelopeCommands)
        return false;
    if (e.intended_tick != e.commands.back().tick)
        return false;
    for (std::size_t i = 1; i < e.commands.size(); ++i) {
        if (e.commands[i].tick <= e.commands[i - 1].tick)
            return false;
    }
    if (e.outstanding_edges.size() > kMaxBodyEnvelopeEdges)
        return false;
    for (std::size_t i = 0; i < e.outstanding_edges.size(); ++i) {
        if (e.outstanding_edges[i] == 0 ||
            (i != 0 && e.outstanding_edges[i] <= e.outstanding_edges[i - 1]))
            return false;
    }
    return true;
}

bool IsTerminalReceipt(const body::EdgeReceipt& receipt) {
    return body::IsTerminal(receipt.status);
}

} // namespace

// ---- Codecs ------------------------------------------------------------------

std::vector<std::uint8_t> EncodeBodyCommand(const BodyCommandEnvelope& envelope) {
    if (!EnvelopeShapeOk(envelope))
        return {};
    auto frame = Begin(ReplMessageType::BodyCommand);
    PutU8(frame, kBodyEnvelopeVersion);
    PutU32(frame, envelope.packet_sequence);
    PutU64(frame, envelope.intended_tick);
    PutU32(frame, envelope.last_applied_state_seq);
    PutU8(frame, static_cast<std::uint8_t>(envelope.commands.size()));
    for (const auto& command : envelope.commands) {
        std::vector<std::uint8_t> bytes;
        if (!body::EncodeIntent(command, bytes).ok() || bytes.size() > body::kMaxCommandBytes)
            return {};
        PutU16(frame, static_cast<std::uint16_t>(bytes.size()));
        frame.insert(frame.end(), bytes.begin(), bytes.end());
    }
    PutU8(frame, static_cast<std::uint8_t>(envelope.outstanding_edges.size()));
    for (const auto edge : envelope.outstanding_edges)
        PutU32(frame, edge);
    return Finish(std::move(frame));
}

bool DecodeBodyCommand(const std::vector<std::uint8_t>& frame, BodyCommandEnvelope& out) {
    if (frame.size() > 5 + kMaxBodyEnvelopePayloadBytes)
        return false;
    if (!Open(frame, ReplMessageType::BodyCommand))
        return false;
    Reader r(frame, 5);
    std::uint8_t version = 0;
    std::uint8_t count = 0;
    BodyCommandEnvelope e;
    if (!r.U8(version) || version != kBodyEnvelopeVersion || !r.U32(e.packet_sequence) ||
        !r.U64(e.intended_tick) || !r.U32(e.last_applied_state_seq) || !r.U8(count))
        return false;
    if (count == 0 || count > kBodyEnvelopeCommands)
        return false;
    for (std::uint8_t i = 0; i < count; ++i) {
        std::uint16_t len = 0;
        std::vector<std::uint8_t> bytes;
        body::BodyIntentV1 command;
        if (!r.U16(len) || len > body::kMaxCommandBytes || !r.Bytes(len, bytes) ||
            !body::DecodeIntent(bytes, command).ok())
            return false;
        e.commands.push_back(std::move(command));
    }
    std::uint8_t edges = 0;
    if (!r.U8(edges) || edges > kMaxBodyEnvelopeEdges)
        return false;
    for (std::uint8_t i = 0; i < edges; ++i) {
        std::uint32_t edge = 0;
        if (!r.U32(edge))
            return false;
        e.outstanding_edges.push_back(edge);
    }
    if (r.Remaining() != 0 || !EnvelopeShapeOk(e))
        return false;
    // Canonical form only: what we would send for these fields is exactly this frame.
    if (EncodeBodyCommand(e) != frame)
        return false;
    out = std::move(e);
    return true;
}

std::vector<std::uint8_t> EncodeBodyAck(const BodyAckMsg& ack) {
    const auto kind = static_cast<std::uint8_t>(ack.kind);
    if (kind < static_cast<std::uint8_t>(BodyAckKind::Consumed) ||
        kind > static_cast<std::uint8_t>(BodyAckKind::Snapshot))
        return {};
    auto frame = Begin(ReplMessageType::BodyAck);
    PutU8(frame, kind);
    PutU32(frame, ack.control_epoch);
    PutU64(frame, ack.tick);
    PutU32(frame, ack.seq);
    return Finish(std::move(frame));
}

bool DecodeBodyAck(const std::vector<std::uint8_t>& frame, BodyAckMsg& out) {
    if (!Open(frame, ReplMessageType::BodyAck))
        return false;
    Reader r(frame, 5);
    std::uint8_t kind = 0;
    BodyAckMsg m;
    if (!r.U8(kind) || !r.U32(m.control_epoch) || !r.U64(m.tick) || !r.U32(m.seq) ||
        r.Remaining() != 0)
        return false;
    if (kind < static_cast<std::uint8_t>(BodyAckKind::Consumed) ||
        kind > static_cast<std::uint8_t>(BodyAckKind::Snapshot))
        return false;
    m.kind = static_cast<BodyAckKind>(kind);
    out = m;
    return true;
}

std::vector<std::uint8_t> EncodeBodyResult(const BodyResultMsg& result) {
    if (result.receipts.empty() || result.receipts.size() > kMaxBodyResultReceipts)
        return {};
    if (!std::all_of(result.receipts.begin(), result.receipts.end(), IsTerminalReceipt))
        return {};
    std::vector<std::uint8_t> blob;
    if (!body::EncodeReceipts(result.receipts, blob).ok())
        return {};
    auto frame = Begin(ReplMessageType::BodyResult);
    PutU32(frame, result.message_sequence);
    PutU32(frame, result.control_epoch);
    frame.insert(frame.end(), blob.begin(), blob.end());
    return Finish(std::move(frame));
}

bool DecodeBodyResult(const std::vector<std::uint8_t>& frame, BodyResultMsg& out) {
    if (!Open(frame, ReplMessageType::BodyResult))
        return false;
    Reader r(frame, 5);
    BodyResultMsg m;
    if (!r.U32(m.message_sequence) || !r.U32(m.control_epoch))
        return false;
    std::vector<std::uint8_t> blob;
    if (!r.Bytes(r.Remaining(), blob) || !body::DecodeReceipts(blob, m.receipts).ok())
        return false;
    if (m.receipts.empty() || m.receipts.size() > kMaxBodyResultReceipts ||
        !std::all_of(m.receipts.begin(), m.receipts.end(), IsTerminalReceipt))
        return false;
    if (EncodeBodyResult(m) != frame)
        return false;
    out = std::move(m);
    return true;
}

// ---- BodyCommandInbox --------------------------------------------------------

BodyCommandInbox::BodyCommandInbox(const BodyInboxConfig& config)
    : m_ledger(config.initial, config.support)
    , m_lead(std::min<std::uint8_t>(config.lead_ticks, kMaxBodyCommandLeadTicks))
    , m_acked_tick(config.initial.tick) {}

BodyIntake BodyCommandInbox::OnCommandFrame(const std::vector<std::uint8_t>& frame) {
    BodyIntake intake;
    BodyCommandEnvelope envelope;
    if (!DecodeBodyCommand(frame, envelope)) {
        intake.malformed = true;
        return intake;
    }
    m_last_outstanding = envelope.outstanding_edges;
    // Order by epoch, tick, sequence: the packet order is whatever the network made it.
    auto commands = std::move(envelope.commands);
    std::stable_sort(commands.begin(), commands.end(), [](const auto& a, const auto& b) {
        return std::tie(a.control_epoch, a.tick, a.command_sequence) <
               std::tie(b.control_epoch, b.tick, b.command_sequence);
    });
    for (const auto& command : commands) {
        // Never trust a command's tick: bound it by the negotiated lead first.
        if (command.tick > m_ledger.next_tick() + m_lead) {
            ++intake.too_far;
            continue;
        }
        auto result = m_ledger.Admit(command);
        switch (result.status) {
            case body::AdmitStatus::Accepted:
                ++intake.accepted;
                if (result.late)
                    ++intake.late;
                break;
            case body::AdmitStatus::Duplicate:
                ++intake.duplicates;
                break;
            default:
                ++intake.refused;
                break;
        }
        QueueTerminal(result.receipts);
    }
    return intake;
}

bool BodyCommandInbox::Commit(body::ResolvedTick&& resolved) {
    const auto receipts = resolved.receipts;
    if (!m_ledger.Commit(std::move(resolved)))
        return false;
    // The acknowledgement is the contiguous committed tick: nothing else moves it.
    m_acked_tick = m_ledger.state().tick;
    m_ack_dirty = true;
    QueueTerminal(receipts);
    return true;
}

void BodyCommandInbox::QueueTerminal(const std::vector<body::EdgeReceipt>& receipts) {
    for (const auto& receipt : receipts) {
        if (!body::IsTerminal(receipt.status))
            continue;
        if (!m_reported.insert(receipt.sequence).second)
            continue; // exactly one terminal result per edge
        m_pending_results.push_back(receipt);
    }
    // Keep the reported set bounded by the receipt window.
    const auto cursor = m_ledger.state().ledger.receipt_cursor;
    while (m_reported.size() > 4 * body::kEdgeSequenceWindow && *m_reported.begin() <= cursor)
        m_reported.erase(m_reported.begin());
}

std::vector<std::vector<std::uint8_t>> BodyCommandInbox::TakeResults() {
    std::vector<std::vector<std::uint8_t>> frames;
    std::size_t at = 0;
    while (at < m_pending_results.size()) {
        BodyResultMsg message;
        message.message_sequence = m_next_result_sequence++;
        message.control_epoch = m_ledger.state().control_epoch;
        const auto n = std::min(kMaxBodyResultReceipts, m_pending_results.size() - at);
        message.receipts.assign(m_pending_results.begin() + static_cast<std::ptrdiff_t>(at),
                                m_pending_results.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
        frames.push_back(EncodeBodyResult(message));
    }
    m_pending_results.clear();
    return frames;
}

std::optional<std::vector<std::uint8_t>> BodyCommandInbox::TakeConsumptionAck() {
    if (!m_ack_dirty)
        return std::nullopt;
    m_ack_dirty = false;
    BodyAckMsg ack;
    ack.kind = BodyAckKind::Consumed;
    ack.control_epoch = m_ledger.state().control_epoch;
    ack.tick = m_acked_tick;
    return EncodeBodyAck(ack);
}

// ---- BodyCommandSender -------------------------------------------------------

bool BodyCommandSender::Push(const body::BodyIntentV1& sealed) {
    if (sealed.control_epoch != m_epoch) {
        // Control changed: the old group's commands, edges and consumption are void.
        m_epoch = sealed.control_epoch;
        m_sealed.clear();
        m_unresolved.clear();
        m_outstanding.clear();
        m_consumed = 0;
    }
    if (sealed.tick <= m_consumed)
        return false;
    if (!m_sealed.empty() && sealed.tick <= m_sealed.back().tick)
        return false; // sealed commands only ever append in ascending tick order
    m_sealed.push_back(sealed);
    for (const auto& edge : sealed.edges)
        m_outstanding.insert(edge.sequence);
    return true;
}

BodyCommandEnvelope BodyCommandSender::Build(std::uint32_t last_applied_state_seq) {
    BodyCommandEnvelope envelope;
    if (m_sealed.empty())
        return envelope;
    envelope.packet_sequence = ++m_packet_sequence;
    envelope.last_applied_state_seq = last_applied_state_seq;
    // A consumed command goes first (its tick is older than every sealed one). It
    // may displace the oldest fresh command only in every other packet, so a lost
    // result never costs the newest input its redundancy.
    std::size_t fresh = std::min(m_sealed.size(), kBodyEnvelopeCommands);
    if (fresh < kBodyEnvelopeCommands || envelope.packet_sequence % 2 == 0) {
        if (const auto* lost = NextUnresolved()) {
            envelope.commands.push_back(*lost);
            fresh = std::min(fresh, kBodyEnvelopeCommands - 1);
        }
    }
    const auto first = m_sealed.size() - fresh;
    envelope.commands.insert(envelope.commands.end(),
                             m_sealed.begin() + static_cast<std::ptrdiff_t>(first),
                             m_sealed.end());
    envelope.intended_tick = envelope.commands.back().tick;
    for (const auto edge : m_outstanding) {
        if (envelope.outstanding_edges.size() >= kMaxBodyEnvelopeEdges)
            break;
        envelope.outstanding_edges.push_back(edge);
    }
    return envelope;
}

void BodyCommandSender::OnConsumed(std::uint64_t tick) {
    m_consumed = std::max(m_consumed, tick);
    // Consumption drops the command, never its edges: only a result retires those.
    // Every packet that carried the command may have been lost, so one whose edges
    // still wait for a result stays available for resending.
    for (const auto& command : m_sealed) {
        if (command.tick <= m_consumed && AwaitsResult(command))
            m_unresolved.push_back(command);
    }
    m_sealed.erase(std::remove_if(m_sealed.begin(),
                                  m_sealed.end(),
                                  [this](const auto& c) { return c.tick <= m_consumed; }),
                   m_sealed.end());
}

void BodyCommandSender::OnResults(const std::vector<body::EdgeReceipt>& receipts) {
    for (const auto& receipt : receipts) {
        if (body::IsTerminal(receipt.status))
            m_outstanding.erase(receipt.sequence);
    }
    std::erase_if(m_unresolved, [this](const auto& c) { return !AwaitsResult(c); });
}

bool BodyCommandSender::AwaitsResult(const body::BodyIntentV1& command) const {
    return std::any_of(command.edges.begin(), command.edges.end(), [this](const auto& edge) {
        return m_outstanding.contains(edge.sequence);
    });
}

const body::BodyIntentV1* BodyCommandSender::NextUnresolved() {
    // A press waits until its buffer window has closed on the server. Resent any
    // sooner it could start an action whose release was already refused.
    const auto due = [this](const body::BodyIntentV1& command) {
        return std::all_of(command.edges.begin(), command.edges.end(), [&](const auto& edge) {
            const auto* spec = body::FindVerbSpec(edge.verb_namespace, edge.verb);
            return spec == nullptr || edge.direction == body::EdgeDirection::Up ||
                   command.tick + spec->window_ticks <= m_consumed;
        });
    };
    for (std::size_t i = 0; i < m_unresolved.size(); ++i) {
        const std::size_t at = (m_resend_cursor + i) % m_unresolved.size();
        if (due(m_unresolved[at])) {
            m_resend_cursor = at + 1;
            return &m_unresolved[at];
        }
    }
    return nullptr;
}

// ---- BodyResultReceiver ------------------------------------------------------

bool BodyResultReceiver::Hold(std::uint32_t sequence, Held&& held) {
    if (sequence < m_next)
        return false; // already applied
    if (sequence - m_next >= kBodyResultReorderWindow)
        return false;
    if (!m_held.emplace(sequence, std::move(held)).second)
        return false;
    while (!m_held.empty() && m_held.begin()->first == m_next) {
        const Held& next = m_held.begin()->second;
        if (next.control) {
            m_ready_controls.push_back(next.message);
        } else {
            for (const auto& receipt : next.result.receipts) {
                // Edge sequences restart with each control epoch, so dedupe per epoch.
                const std::uint64_t key =
                    (static_cast<std::uint64_t>(next.result.control_epoch) << 32) |
                    receipt.sequence;
                if (!m_seen_edges.insert(key).second)
                    continue;
                m_ready.push_back({next.result.control_epoch, receipt});
            }
        }
        m_held.erase(m_held.begin());
        ++m_next;
    }
    while (m_seen_edges.size() > kBodyResultDedupeCap)
        m_seen_edges.erase(m_seen_edges.begin());
    return true;
}

bool BodyResultReceiver::Receive(const BodyResultMsg& message) {
    Held held;
    held.result = message;
    return Hold(message.message_sequence, std::move(held));
}

bool BodyResultReceiver::ReceiveControl(const BodyControlMsg& message) {
    Held held;
    held.control = true;
    held.message = message;
    return Hold(message.message_sequence, std::move(held));
}

std::vector<BodyControlMsg> BodyResultReceiver::TakeControls() {
    return std::exchange(m_ready_controls, {});
}

std::vector<body::EdgeReceipt> BodyResultReceiver::Take(std::uint32_t control_epoch) {
    std::vector<body::EdgeReceipt> out;
    for (const auto& ready : std::exchange(m_ready, {})) {
        if (ready.control_epoch == control_epoch)
            out.push_back(ready.receipt);
    }
    return out;
}

// ---- BodyIdTable -------------------------------------------------------------

BodyIdTable::Ident BodyIdTable::Acquire(std::uint64_t key) {
    if (const auto it = m_live.find(key); it != m_live.end())
        return it->second;
    Ident ident;
    if (!m_free.empty()) {
        ident.net_id = *m_free.begin();
        m_free.erase(m_free.begin());
        ident.generation = ++m_generation[ident.net_id]; // reuse: another body in the slot
    } else {
        ident.net_id = m_next++;
        ident.generation = m_generation[ident.net_id] = 1;
    }
    m_live.emplace(key, ident);
    return ident;
}

void BodyIdTable::Release(std::uint64_t key) {
    const auto it = m_live.find(key);
    if (it == m_live.end())
        return;
    m_free.insert(it->second.net_id);
    m_live.erase(it);
}

void BodyIdTable::Retain(const std::set<std::uint64_t>& keep) {
    std::vector<std::uint64_t> gone;
    for (const auto& [key, ident] : m_live) {
        if (!keep.contains(key))
            gone.push_back(key);
    }
    for (const auto key : gone)
        Release(key);
}

std::optional<BodyIdTable::Ident> BodyIdTable::Find(std::uint64_t key) const {
    const auto it = m_live.find(key);
    if (it == m_live.end())
        return std::nullopt;
    return it->second;
}

// ---- Interest ----------------------------------------------------------------

std::optional<std::vector<std::size_t>>
SelectBodyInterest(const std::vector<BodyInterestCandidate>& candidates,
                   const BodyInterestRequest& request) {
    std::map<std::uint64_t, std::size_t> by_key;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].key == 0 || candidates[i].key == candidates[i].parent_key ||
            !by_key.emplace(candidates[i].key, i).second)
            return std::nullopt;
    }
    const auto controlled = by_key.find(request.controlled_key);
    if (controlled == by_key.end() || request.max_records == 0 ||
        request.max_records > kMaxBodyPageRecords)
        return std::nullopt;
    // Every parent must exist and no chain may loop.
    const auto root_of = [&](std::size_t i) -> std::optional<std::size_t> {
        std::size_t at = i;
        for (std::size_t hops = 0; hops <= candidates.size(); ++hops) {
            const auto parent = candidates[at].parent_key;
            if (parent == 0)
                return at;
            const auto it = by_key.find(parent);
            if (it == by_key.end())
                return std::nullopt;
            at = it->second;
        }
        return std::nullopt;
    };
    std::vector<std::optional<std::size_t>> roots(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        roots[i] = root_of(i);
        if (!roots[i])
            return std::nullopt;
    }
    std::set<std::size_t> chosen;
    // Mandatory: the whole linked tree of the controlled body. Never trimmed.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (roots[i] == roots[controlled->second])
            chosen.insert(i);
    }
    if (chosen.size() > request.max_records)
        return std::nullopt;
    // Optional: nearest first, each with the ancestors it needs, only if it all fits.
    const auto& origin = candidates[*roots[controlled->second]];
    const auto dist2 = [&](const BodyInterestCandidate& c) {
        const std::int64_t dx = static_cast<std::int64_t>(c.px_mm) - origin.px_mm;
        const std::int64_t dy = static_cast<std::int64_t>(c.py_mm) - origin.py_mm;
        const std::int64_t dz = static_cast<std::int64_t>(c.pz_mm) - origin.pz_mm;
        return dx * dx + dy * dy + dz * dz;
    };
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!chosen.contains(i) && dist2(candidates[i]) <= request.radius_mm * request.radius_mm)
            order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return std::make_tuple(dist2(candidates[a]), candidates[a].key) <
               std::make_tuple(dist2(candidates[b]), candidates[b].key);
    });
    for (const auto i : order) {
        std::vector<std::size_t> needed;
        for (std::size_t at = i;;) {
            if (chosen.contains(at))
                break;
            needed.push_back(at);
            const auto parent = candidates[at].parent_key;
            if (parent == 0)
                break;
            at = by_key.at(parent);
        }
        if (chosen.size() + needed.size() <= request.max_records)
            chosen.insert(needed.begin(), needed.end());
    }
    return std::vector<std::size_t>(chosen.begin(), chosen.end());
}

std::vector<BodyRecord> BuildBodyRecords(BodyIdTable& ids,
                                         const std::vector<BodyInterestCandidate>& candidates,
                                         const std::vector<std::size_t>& chosen) {
    std::set<std::uint64_t> keep;
    for (const auto i : chosen)
        keep.insert(candidates[i].key);
    ids.Retain(keep);
    // Deterministic id assignment: by stable key.
    for (const auto key : keep)
        (void)ids.Acquire(key);
    std::vector<BodyRecord> records;
    records.reserve(chosen.size());
    for (const auto i : chosen) {
        const auto& c = candidates[i];
        const auto ident = *ids.Find(c.key);
        BodyRecord record;
        record.net_id = ident.net_id;
        record.generation = ident.generation;
        if (c.parent_key != 0) {
            const auto parent = ids.Find(c.parent_key);
            if (!parent)
                return {}; // a chosen body without its parent: refuse, never replicate
            record.parent_net_id = parent->net_id;
        }
        record.px_mm = c.px_mm;
        record.py_mm = c.py_mm;
        record.pz_mm = c.pz_mm;
        record.payload = c.payload;
        records.push_back(std::move(record));
    }
    std::sort(records.begin(), records.end(), [](const BodyRecord& a, const BodyRecord& b) {
        return a.net_id < b.net_id;
    });
    return records;
}

// ---- BodyReplicationOut --------------------------------------------------------

namespace {
constexpr std::size_t kBodyHistoryDepth = 16;
constexpr std::size_t kBodyClientHistoryDepth = 32;

template<typename Map>
void TrimHistory(Map& history) {
    while (history.size() > kBodyHistoryDepth)
        history.erase(history.begin());
}
} // namespace

void BodyReplicationOut::BeginControl(std::uint32_t control_epoch) {
    m_control_epoch = control_epoch;
    ++m_interest_epoch;
    m_state_acked = 0;
    m_state_history.clear();
    m_snapshot_acked = 0;
    m_snapshot_history.clear();
}

std::vector<std::uint8_t> BodyReplicationOut::MakeState(const std::vector<std::uint8_t>& canonical,
                                                        std::uint64_t server_tick,
                                                        std::uint64_t consumed_tick,
                                                        std::uint32_t control_epoch,
                                                        BodyIdTable::Ident ident) {
    if (canonical.empty() || canonical.size() > kMaxBodyOwnerStateBytes)
        return {};
    BodyStateMsg full;
    full.state_seq = ++m_state_seq;
    full.server_tick = server_tick;
    full.consumed_tick = consumed_tick;
    full.control_epoch = control_epoch;
    full.net_id = ident.net_id;
    full.generation = ident.generation;
    full.target_hash = BodyHash64(canonical);
    full.bytes = canonical;
    BodyStateMsg wire = full;
    // Delta only against the acknowledged baseline of the very same body and epoch.
    if (const auto base = m_state_history.find(m_state_acked);
        m_state_acked != 0 && base != m_state_history.end() &&
        base->second.control_epoch == control_epoch && base->second.ident.net_id == ident.net_id &&
        base->second.ident.generation == ident.generation) {
        if (auto delta = MakeBodyStateDelta(base->second.bytes, m_state_acked, full))
            wire = std::move(*delta);
    }
    auto frame = EncodeBodyState(wire);
    if (frame.empty())
        return {};
    (wire.delta_from_seq != 0 ? m_deltas_sent : m_fulls_sent) += 1;
    m_state_history[full.state_seq] = StateSlot{canonical, ident, control_epoch};
    TrimHistory(m_state_history);
    return frame;
}

std::vector<std::uint8_t> BodyReplicationOut::MakeSnapshot(const std::vector<BodyRecord>& records,
                                                           std::uint64_t server_tick) {
    if (!BodyRecordSetValid(records))
        return {};
    BodySnapshotMsg full;
    full.snapshot_seq = ++m_snapshot_seq;
    full.server_tick = server_tick;
    full.interest_epoch = m_interest_epoch;
    full.records = records;
    full.target_hash = BodyRecordSetHash(records);
    BodySnapshotMsg wire = full;
    if (const auto base = m_snapshot_history.find(m_snapshot_acked);
        m_snapshot_acked != 0 && base != m_snapshot_history.end()) {
        if (auto delta = MakeBodySnapshotDelta(base->second, full))
            wire = std::move(*delta);
    }
    auto frame = EncodeBodySnapshot(wire);
    if (frame.empty())
        return {};
    (wire.delta_from_seq != 0 ? m_deltas_sent : m_fulls_sent) += 1;
    m_snapshot_history[full.snapshot_seq] = std::move(full);
    TrimHistory(m_snapshot_history);
    return frame;
}

void BodyReplicationOut::OnAck(const BodyAckMsg& ack) {
    if (ack.kind == BodyAckKind::State) {
        if (ack.control_epoch != m_control_epoch)
            return;
        if (ack.seq == 0) {
            m_state_acked = 0; // replacement requested
            return;
        }
        if (ack.seq > m_state_acked && m_state_history.contains(ack.seq)) {
            m_state_acked = ack.seq;
            m_state_history.erase(m_state_history.begin(), m_state_history.find(ack.seq));
        }
    } else if (ack.kind == BodyAckKind::Snapshot) {
        if (ack.control_epoch != m_interest_epoch)
            return;
        if (ack.seq == 0) {
            m_snapshot_acked = 0;
            return;
        }
        if (ack.seq > m_snapshot_acked && m_snapshot_history.contains(ack.seq)) {
            m_snapshot_acked = ack.seq;
            m_snapshot_newest_acked = std::max(m_snapshot_newest_acked, ack.seq);
            m_snapshot_history.erase(m_snapshot_history.begin(), m_snapshot_history.find(ack.seq));
        }
    }
}

// ---- BodyReplicationIn ---------------------------------------------------------

std::vector<std::uint8_t>
BodyReplicationIn::Ack(BodyAckKind kind, std::uint32_t epoch, std::uint32_t seq) {
    BodyAckMsg ack;
    ack.kind = kind;
    ack.control_epoch = epoch;
    ack.seq = seq;
    return EncodeBodyAck(ack);
}

void BodyReplicationIn::BeginControl(std::uint32_t control_epoch) {
    if (control_epoch == m_control_epoch)
        return;
    m_control_epoch = control_epoch;
    m_state.clear();
    m_state_seq = 0;
    m_state_history.clear();
    m_records.clear();
    m_snapshot_seq = 0;
    m_interest_epoch = 0;
    m_snapshot_history.clear();
}

std::optional<std::vector<std::uint8_t>> BodyReplicationIn::OnState(const BodyStateMsg& msg) {
    if (msg.control_epoch < m_control_epoch)
        return std::nullopt; // another, older control
    if (msg.control_epoch > m_control_epoch)
        BeginControl(msg.control_epoch);
    if (msg.state_seq <= m_state_seq)
        return std::nullopt; // stale or duplicate: the newest wins
    std::vector<std::uint8_t> rebuilt;
    if (msg.delta_from_seq == 0) {
        if (msg.bytes.empty() || BodyHash64(msg.bytes) != msg.target_hash) {
            ++m_replacements;
            return Ack(BodyAckKind::State, m_control_epoch, 0);
        }
        rebuilt = msg.bytes;
    } else {
        const auto base = m_state_history.find(msg.delta_from_seq);
        const bool same_body = base != m_state_history.end() && base->second.net_id == msg.net_id &&
                               base->second.generation == msg.generation;
        auto applied = same_body ? TryApplyBodyStateDelta(base->second.bytes, msg) : std::nullopt;
        if (!applied) {
            ++m_replacements;
            return Ack(BodyAckKind::State, m_control_epoch, 0);
        }
        rebuilt = std::move(*applied);
    }
    m_state = rebuilt;
    m_state_seq = msg.state_seq;
    m_state_consumed_tick = msg.consumed_tick;
    m_state_history[msg.state_seq] = StateSlot{std::move(rebuilt), msg.net_id, msg.generation};
    while (m_state_history.size() > kBodyClientHistoryDepth)
        m_state_history.erase(m_state_history.begin());
    return Ack(BodyAckKind::State, m_control_epoch, msg.state_seq);
}

std::optional<std::vector<std::uint8_t>> BodyReplicationIn::OnSnapshot(const BodySnapshotMsg& msg) {
    if (msg.interest_epoch < m_interest_epoch)
        return std::nullopt;
    if (msg.interest_epoch == m_interest_epoch && msg.snapshot_seq <= m_snapshot_seq)
        return std::nullopt;
    std::vector<BodyRecord> rebuilt;
    if (msg.delta_from_seq == 0) {
        rebuilt = msg.records;
        if (!BodyRecordSetValid(rebuilt) || BodyRecordSetHash(rebuilt) != msg.target_hash) {
            ++m_replacements;
            return Ack(BodyAckKind::Snapshot, msg.interest_epoch, 0);
        }
    } else {
        const auto base = m_snapshot_history.find(msg.delta_from_seq);
        auto applied = base != m_snapshot_history.end() && msg.interest_epoch == m_interest_epoch
                           ? TryApplyBodySnapshotDelta(base->second, m_interest_epoch, msg)
                           : std::nullopt;
        if (!applied) {
            ++m_replacements;
            return Ack(BodyAckKind::Snapshot, msg.interest_epoch, 0);
        }
        rebuilt = std::move(*applied);
    }
    if (msg.interest_epoch != m_interest_epoch)
        m_snapshot_history.clear(); // a new interest never builds on the old one
    m_records = rebuilt;
    m_snapshot_seq = msg.snapshot_seq;
    m_interest_epoch = msg.interest_epoch;
    m_snapshot_history[msg.snapshot_seq] = std::move(rebuilt);
    while (m_snapshot_history.size() > kBodyClientHistoryDepth)
        m_snapshot_history.erase(m_snapshot_history.begin());
    return Ack(BodyAckKind::Snapshot, m_interest_epoch, msg.snapshot_seq);
}

} // namespace Luminumbra::Net
