#include "ContainerReplication.h"

#include "../components/SimulationIdentityComponent.h"
#include "ContainerOps.h"

#include <algorithm>
#include <set>
#include <string_view>

namespace Luminumbra::Containers {
namespace {
using Luminumbra::Components::SimulationIdentityComponent;
constexpr std::string_view kMagic = "CNR3";
constexpr char kAckMagic[4] = {'C', 'N', 'A', '1'};

void PutU(std::vector<std::uint8_t>& out, std::uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu));
}

std::size_t EncodedSize(const ContainerReplState& state) {
    std::size_t size = 8 + 2 + state.definition_id.size() + 1 + 1 + 2 + 4 + 8 + 2;
    for (const auto& stack : state.slots) {
        size += 2 + stack.item_id.size() + 4 + ItemState::kBytes;
    }
    return size;
}

class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& bytes)
        : m_bytes(bytes) {}
    bool U(std::uint64_t& value, unsigned bytes) {
        if (m_bytes.size() - m_pos < bytes)
            return false;
        value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value |= static_cast<std::uint64_t>(m_bytes[m_pos + i]) << (8 * i);
        m_pos += bytes;
        return true;
    }
    bool Str(std::string& out, std::size_t length) {
        if (m_bytes.size() - m_pos < length)
            return false;
        out.assign(reinterpret_cast<const char*>(m_bytes.data()) + m_pos, length);
        m_pos += length;
        return true;
    }
    [[nodiscard]] bool done() const {
        return m_pos == m_bytes.size();
    }

private:
    const std::vector<std::uint8_t>& m_bytes;
    std::size_t m_pos = 0;
};
} // namespace

ContainerDeltaMsg BuildContainerDelta(const entt::registry& registry,
                                      std::uint64_t server_tick,
                                      const AckedRevisions& acked,
                                      const ContainerReplBudgets& budgets,
                                      const InterestFilter& interest) {
    ContainerDeltaMsg msg;
    msg.server_tick = server_tick;
    const std::size_t max_records = std::min(budgets.max_records, kMaxReplRecords);
    const std::size_t max_bytes = std::min(budgets.max_bytes, kMaxReplBytes);
    // Nothing to do: no containers and nothing the client holds.
    const auto view = registry.view<const ContainerComponent, const SimulationIdentityComponent>();
    if (view.begin() == view.end() && acked.empty())
        return msg;
    std::vector<ContainerReplState> live;
    std::map<std::uint64_t, bool> present;
    for (const auto entity : view) {
        const std::uint64_t id = view.get<const SimulationIdentityComponent>(entity).id;
        if (interest && !interest(id))
            continue;
        present.emplace(id, true);
        const ContainerComponent& c = view.get<const ContainerComponent>(entity);
        const auto held = acked.find(id);
        if (held != acked.end() && held->second == c.revision)
            continue;
        ContainerReplState state;
        state.id = id;
        state.definition_id = c.definition_id;
        state.lid = c.lid;
        state.locked = c.locked;
        state.settle_remaining = c.settle_remaining;
        state.revision = c.revision;
        state.charge_since_tick = c.charge_since_tick;
        state.slots = c.store.slots;
        live.push_back(std::move(state));
    }
    std::sort(live.begin(), live.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    std::size_t bytes = 4 + 8 + 2 + 2;
    for (auto& state : live) {
        const std::size_t size = EncodedSize(state);
        if (msg.changed.size() >= max_records || (!msg.changed.empty() && bytes + size > max_bytes))
            break;
        bytes += size;
        msg.changed.push_back(std::move(state));
    }
    for (const auto& [id, revision] : acked) {
        (void)revision;
        if (msg.changed.size() + msg.removed.size() >= max_records ||
            (!msg.changed.empty() && bytes + 8 > max_bytes))
            break;
        if (!present.contains(id)) {
            msg.removed.push_back(id);
            bytes += 8;
        }
    }
    return msg;
}

std::vector<std::uint8_t> EncodeContainerDelta(const ContainerDeltaMsg& msg) {
    std::vector<std::uint8_t> out;
    if (msg.empty())
        return out;
    out.insert(out.end(), std::begin(kMagic), std::end(kMagic));
    PutU(out, msg.server_tick, 8);
    PutU(out, msg.changed.size(), 2);
    PutU(out, msg.removed.size(), 2);
    for (const auto& state : msg.changed) {
        PutU(out, state.id, 8);
        PutU(out, state.definition_id.size(), 2);
        out.insert(out.end(), state.definition_id.begin(), state.definition_id.end());
        PutU(out, static_cast<std::uint8_t>(state.lid), 1);
        PutU(out, state.locked ? 1 : 0, 1);
        PutU(out, state.settle_remaining, 2);
        PutU(out, state.revision, 4);
        PutU(out, state.charge_since_tick, 8);
        PutU(out, state.slots.size(), 2);
        for (const auto& stack : state.slots) {
            PutU(out, stack.item_id.size(), 2);
            out.insert(out.end(), stack.item_id.begin(), stack.item_id.end());
            PutU(out, stack.count, 4);
            PutU(out, stack.state.condition, 1);
            PutU(out, stack.state.made_tick, 8);
            PutU(out, stack.state.tool_serial, 8);
            PutU(out, stack.state.cell.serial, 8);
            PutU(out, stack.state.cell.charge, 2);
            PutU(out, stack.state.cell.progress, 2);
            PutU(out, stack.state.cell.damaged, 1);
            PutU(out, stack.state.cell.last_turn_plus_one, 8);
        }
    }
    for (const std::uint64_t id : msg.removed)
        PutU(out, id, 8);
    return out;
}

bool DecodeContainerDelta(const std::vector<std::uint8_t>& frame,
                          ContainerDeltaMsg& out,
                          const ItemTraitsTable* items) {
    if (frame.empty()) {
        out = {};
        return true;
    }
    if (frame.size() > kMaxReplBytes)
        return false;
    Reader in(frame);
    std::string magic;
    ContainerDeltaMsg msg;
    std::uint64_t changed = 0, removed = 0;
    if (!in.Str(magic, 4) || magic != kMagic || !in.U(msg.server_tick, 8) || !in.U(changed, 2) ||
        !in.U(removed, 2) || changed + removed == 0 || changed + removed > kMaxReplRecords) {
        return false;
    }
    // One serial names one physical item, so no message may show one in two places.
    std::set<std::uint64_t> serials;
    const auto first_sighting = [&](std::uint64_t serial) {
        return serial == 0 || serials.insert(serial).second;
    };
    for (std::uint64_t i = 0; i < changed; ++i) {
        ContainerReplState state;
        std::uint64_t def_len = 0, lid = 0, locked = 0, settle = 0, revision = 0, slots = 0;
        if (!in.U(state.id, 8) || !in.U(def_len, 2) || def_len == 0 || def_len > kMaxIdBytes ||
            !in.Str(state.definition_id, def_len) || !IsValidId(state.definition_id) ||
            !in.U(lid, 1) || !in.U(locked, 1) || !in.U(settle, 2) || !in.U(revision, 4) ||
            !in.U(state.charge_since_tick, 8) || state.charge_since_tick > msg.server_tick ||
            !in.U(slots, 2) || lid > static_cast<std::uint64_t>(LidState::Closing) || locked > 1 ||
            slots == 0 || slots > kMaxSlots || (i != 0 && state.id <= msg.changed.back().id))
            return false;
        state.lid = static_cast<LidState>(lid);
        state.locked = locked == 1;
        state.settle_remaining = static_cast<std::uint16_t>(settle);
        state.revision = static_cast<std::uint32_t>(revision);
        state.slots.resize(static_cast<std::size_t>(slots));
        for (auto& stack : state.slots) {
            std::uint64_t item_len = 0, count = 0;
            if (!in.U(item_len, 2) || item_len > kMaxIdBytes || !in.Str(stack.item_id, item_len) ||
                !in.U(count, 4) || (item_len == 0) != (count == 0) ||
                (item_len != 0 && !IsValidId(stack.item_id)))
                return false;
            stack.count = static_cast<std::uint32_t>(count);
            std::uint64_t condition = 0;
            std::uint64_t charge = 0, progress = 0, damaged = 0;
            if (!in.U(condition, 1) || !in.U(stack.state.made_tick, 8) ||
                !in.U(stack.state.tool_serial, 8) || !in.U(stack.state.cell.serial, 8) ||
                !in.U(charge, 2) || !in.U(progress, 2) || !in.U(damaged, 1) ||
                !in.U(stack.state.cell.last_turn_plus_one, 8)) {
                return false;
            }
            stack.state.condition = static_cast<std::uint8_t>(condition);
            stack.state.cell.charge = static_cast<std::uint16_t>(charge);
            stack.state.cell.progress = static_cast<std::uint16_t>(progress);
            stack.state.cell.damaged = static_cast<std::uint8_t>(damaged);
            // Nothing recorded can lie after the tick the message was cut at.
            if (!stack.ValidState() || stack.state.made_tick > msg.server_tick ||
                stack.state.cell.last_turn_plus_one > msg.server_tick + 1) {
                return false;
            }
            if (!first_sighting(stack.state.tool_serial) ||
                !first_sighting(stack.state.cell.serial)) {
                return false;
            }
            if (items && !stack.empty()) {
                const auto* traits = items->Find(stack.item_id);
                if (!traits || stack.count > traits->max_stack ||
                    !stack.state.Fits(traits->state_kind)) {
                    return false;
                }
            }
        }
        msg.changed.push_back(std::move(state));
    }
    for (std::uint64_t i = 0; i < removed; ++i) {
        std::uint64_t id = 0;
        if (!in.U(id, 8))
            return false;
        msg.removed.push_back(id);
    }
    if (!in.done())
        return false;
    out = std::move(msg);
    return true;
}

void ApplyContainerDelta(std::map<std::uint64_t, ContainerReplState>& mirror,
                         const ContainerDeltaMsg& msg) {
    for (const auto& state : msg.changed) {
        // A serial names one physical item. Deltas arrive one container at a time, so the place
        // an item left may still be shown when its new place arrives: the mirror keeps the
        // newest sighting only. The older container is sent again with its own change.
        for (const auto& stack : state.slots) {
            for (const std::uint64_t serial : {stack.state.tool_serial, stack.state.cell.serial}) {
                if (serial == 0)
                    continue;
                for (auto& [id, other] : mirror) {
                    if (id == state.id)
                        continue;
                    for (auto& held : other.slots) {
                        if (held.state.tool_serial == serial || held.state.cell.serial == serial)
                            held = {};
                    }
                }
            }
        }
        mirror[state.id] = state;
    }
    for (const std::uint64_t id : msg.removed)
        mirror.erase(id);
}

void AckContainerDelta(AckedRevisions& acked, const ContainerDeltaMsg& msg) {
    for (const auto& state : msg.changed)
        acked[state.id] = state.revision;
    for (const std::uint64_t id : msg.removed)
        acked.erase(id);
}

ContainerAckMsg MakeContainerAck(const ContainerDeltaMsg& applied) {
    ContainerAckMsg ack;
    ack.changed.reserve(applied.changed.size());
    for (const auto& state : applied.changed)
        ack.changed.emplace_back(state.id, state.revision);
    ack.removed = applied.removed;
    return ack;
}

std::vector<std::uint8_t> EncodeContainerAck(const ContainerAckMsg& msg) {
    std::vector<std::uint8_t> out;
    if (msg.empty())
        return out;
    out.insert(out.end(), std::begin(kAckMagic), std::end(kAckMagic));
    PutU(out, msg.changed.size(), 2);
    PutU(out, msg.removed.size(), 2);
    for (const auto& [id, revision] : msg.changed) {
        PutU(out, id, 8);
        PutU(out, revision, 4);
    }
    for (const std::uint64_t id : msg.removed)
        PutU(out, id, 8);
    return out;
}

bool DecodeContainerAck(const std::vector<std::uint8_t>& frame, ContainerAckMsg& out) {
    if (frame.empty()) {
        out = {};
        return true;
    }
    if (frame.size() > kMaxReplBytes)
        return false;
    Reader in(frame);
    std::string magic;
    std::uint64_t changed = 0, removed = 0;
    if (!in.Str(magic, 4) || magic != std::string(kAckMagic, 4) || !in.U(changed, 2) ||
        !in.U(removed, 2) || changed + removed == 0 || changed + removed > kMaxReplRecords)
        return false;
    ContainerAckMsg msg;
    msg.changed.reserve(static_cast<std::size_t>(changed));
    for (std::uint64_t i = 0; i < changed; ++i) {
        std::uint64_t id = 0, revision = 0;
        if (!in.U(id, 8) || !in.U(revision, 4))
            return false;
        msg.changed.emplace_back(id, static_cast<std::uint32_t>(revision));
    }
    msg.removed.reserve(static_cast<std::size_t>(removed));
    for (std::uint64_t i = 0; i < removed; ++i) {
        std::uint64_t id = 0;
        if (!in.U(id, 8))
            return false;
        msg.removed.push_back(id);
    }
    if (!in.done())
        return false;
    out = std::move(msg);
    return true;
}

void ApplyContainerAck(AckedRevisions& acked, const ContainerAckMsg& msg) {
    for (const auto& [id, revision] : msg.changed) {
        if (acked.size() >= kMaxAckedContainers && !acked.contains(id))
            continue;
        acked[id] = revision;
    }
    for (const std::uint64_t id : msg.removed)
        acked.erase(id);
}

} // namespace Luminumbra::Containers
