#include "ComponentReplication.h"

#include "ReplicationProtocol.h"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <utility>

namespace Luminumbra::Net {
namespace {

using Records = std::vector<ComponentRecord>;

void Put(std::vector<std::uint8_t>& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8u * i)) & 0xffu));
}

void PutText(std::vector<std::uint8_t>& out, std::string_view text) {
    Put(out, text.size(), 4);
    out.insert(out.end(), text.begin(), text.end());
}

struct Reader {
    std::string_view bytes;
    bool ok = true;

    std::string_view text(std::uint64_t size) {
        if (size > bytes.size()) {
            ok = false;
            bytes = {};
            return {};
        }
        const auto result = bytes.substr(0, static_cast<std::size_t>(size));
        bytes.remove_prefix(result.size());
        return result;
    }
    std::uint64_t number(unsigned width) {
        std::uint64_t value = 0;
        unsigned shift = 0;
        for (const char byte : text(width)) {
            value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(byte)) << shift;
            shift += 8;
        }
        return value;
    }
};

// Keeps the records of `left` whose entity `right` does not have in the same form.
template<typename Matches>
Records Without(const Records& left, const Records& right, const Matches& matches) {
    Records result;
    auto other = right.begin();
    for (const auto& record : left) {
        while (other != right.end() && other->entity < record.entity)
            ++other;
        if (other == right.end() || other->entity != record.entity || !matches(record, *other))
            result.push_back(record);
    }
    return result;
}

bool SameEntity(const ComponentRecord&, const ComponentRecord&) {
    return true;
}

const ComponentBlock* Find(const std::vector<ComponentBlock>& blocks, std::string_view id) {
    const auto found = std::ranges::find(blocks, id, &ComponentBlock::id);
    return found == blocks.end() ? nullptr : &*found;
}

// The records of `left` that `right` does not have. Another version shares nothing.
template<typename Matches>
std::vector<ComponentBlock> Subtract(const std::vector<ComponentBlock>& left,
                                     const std::vector<ComponentBlock>& right,
                                     const Matches& matches) {
    std::vector<ComponentBlock> result;
    for (const auto& block : left) {
        const auto* other = Find(right, block.id);
        const bool same =
            other && other->version == block.version && other->required == block.required;
        auto records = same ? Without(block.records, other->records, matches) : block.records;
        if (!records.empty())
            result.push_back({block.id, block.version, block.required, std::move(records)});
    }
    return result;
}

std::vector<std::uint8_t> EncodePacket(std::uint64_t sequence,
                                       std::uint64_t server_tick,
                                       const ComponentState* before,
                                       const ComponentState& now) {
    static const std::vector<ComponentBlock> kNone;
    const auto& old = before ? before->blocks : kNone;
    const auto changed = Subtract(
        now.blocks, old, [](const ComponentRecord& a, const ComponentRecord& b) { return a == b; });
    auto removed = Subtract(old, now.blocks, SameEntity);
    for (auto& block : removed)
        for (auto& record : block.records)
            record.bytes.clear();
    std::vector<std::uint8_t> packet;
    Put(packet, sequence, 8);
    Put(packet, server_tick, 8);
    PutText(packet, now.schema);
    PutText(packet, EncodeComponentBlocks(removed));
    PutText(packet, EncodeComponentBlocks(changed));
    return packet;
}

} // namespace

void ComponentSender::Update(std::uint64_t server_tick,
                             const std::shared_ptr<const ComponentState>& state) {
    if (!state || !m_packet.empty() || state == m_sent)
        return;
    // A peer without components hears nothing until some are registered.
    if (m_sent ? m_sent->schema == state->schema && m_sent->bytes == state->bytes
               : state->schema.empty())
        return;
    m_packet = EncodePacket(++m_sequence, server_tick, m_sent.get(), *state);
    m_offset = 0;
    m_sent = state;
}

std::vector<std::uint8_t> ComponentSender::Frame(std::size_t limit) const {
    return EncodeComponentFrame(m_packet, m_offset, limit);
}

void ComponentSender::FrameSent(std::size_t frame_bytes) {
    m_offset += frame_bytes - std::min(frame_bytes, kSliceHeaderBytes);
    if (m_offset >= m_packet.size()) {
        m_packet.clear();
        m_offset = 0;
    }
}

void ComponentReceiver::Receive(const std::vector<std::uint8_t>& frame) {
    std::vector<std::uint8_t> packet;
    if (!m_error.empty())
        return;
    const auto held = m_partial.size();
    if (!DecodeComponentFrame(frame, m_partial, packet)) {
        // Every slice before the last adds bytes. Delivery is reliable, so a slice that
        // does not fit will never be repaired.
        if (m_partial.size() <= held) {
            m_partial = {};
            m_error = "Component replication refused: malformed or oversized slice";
        }
        return;
    }
    std::string error;
    if (!Apply(packet, error))
        m_error = "Component replication refused: " + error;
}

bool ComponentReceiver::Apply(std::span<const std::uint8_t> packet, std::string& error) {
    const auto refuse = [&](const char* reason) {
        error = reason;
        return false;
    };
    Reader input{{reinterpret_cast<const char*>(packet.data()), packet.size()}};
    const auto sequence = input.number(8);
    const auto server_tick = input.number(8);
    const auto schema = input.text(input.number(4));
    const auto removed_bytes = input.text(input.number(4));
    const auto changed_bytes = input.text(input.number(4));
    if (!input.ok || !input.bytes.empty())
        return refuse("malformed packet");
    if (sequence != m_sequence + 1)
        return refuse("a packet is missing");
    if (const auto own = m_registry.Schema(ComponentScope::Required); schema != own) {
        error =
            "the server has components [" + std::string(schema) + "], this peer has [" + own + "]";
        return false;
    }
    std::vector<ComponentBlock> removed;
    std::vector<ComponentBlock> next;
    if (!DecodeComponentBlocks(removed_bytes, removed, error) ||
        !DecodeComponentBlocks(changed_bytes, next, error))
        return false;

    // Everything that was neither removed nor replaced stays.
    const auto kept = Subtract(Subtract(m_blocks, removed, SameEntity), next, SameEntity);
    for (const auto& block : kept) {
        const auto found = std::ranges::find(next, block.id, &ComponentBlock::id);
        if (found == next.end()) {
            next.push_back(block);
            continue;
        }
        if (found->version != block.version || found->required != block.required)
            return refuse("a component changed its version");
        Records merged;
        std::ranges::merge(found->records,
                           block.records,
                           std::back_inserter(merged),
                           {},
                           &ComponentRecord::entity,
                           &ComponentRecord::entity);
        if (merged.size() > ComponentCodec::kMaxRecords)
            return refuse("a component has too many records");
        found->records = std::move(merged);
    }
    std::ranges::sort(next, {}, &ComponentBlock::id);
    if (EncodeComponentBlocks(next).size() > ComponentRegistry::kMaxBytes)
        return refuse("the state exceeds the byte limit");
    if (!std::ranges::all_of(next, &ComponentBlock::required))
        return refuse("an optional component was sent");
    if (!m_registry.Admit(next, error))
        return false;
    m_blocks = std::move(next);
    m_sequence = sequence;
    m_server_tick = server_tick;
    return true;
}

} // namespace Luminumbra::Net
