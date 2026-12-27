#include "ContainerPersistence.h"

#include "../components/SimulationIdentityComponent.h"
#include "../core/IntegerPrimitives.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Containers {
namespace {
using Luminumbra::Components::SimulationIdentityComponent;
constexpr std::string_view kMagic = "CTN1";

// True when a container needs the wider layout: it names a serialized item (a cell, or a tool
// with a cell socket) or counts charge from a tick. Worlds without any of that keep the exact
// bytes, and so the exact hash, they had before cells existed.
bool NeedsCellLayout(const ContainerComponent& c) {
    if (c.charge_since_tick != 0)
        return true;
    return std::any_of(c.store.slots.begin(), c.store.slots.end(), [](const ItemStack& stack) {
        return stack.state.Serialized();
    });
}

void PutU(std::string& out, std::uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xffu));
}

class Reader {
public:
    explicit Reader(std::string_view bytes)
        : m_bytes(bytes) {}
    bool U(std::uint64_t& value, unsigned bytes) {
        if (m_bytes.size() - m_pos < bytes)
            return false;
        value = 0;
        for (unsigned i = 0; i < bytes; ++i)
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(m_bytes[m_pos + i]))
                     << (8 * i);
        m_pos += bytes;
        return true;
    }
    bool Str(std::string& out, std::size_t length) {
        if (m_bytes.size() - m_pos < length)
            return false;
        out.assign(m_bytes.substr(m_pos, length));
        m_pos += length;
        return true;
    }
    [[nodiscard]] std::size_t pos() const {
        return m_pos;
    }
    [[nodiscard]] bool done() const {
        return m_pos == m_bytes.size();
    }

private:
    std::string_view m_bytes;
    std::size_t m_pos = 0;
};

std::uint64_t Fnv1a(std::string_view bytes) {
    return Core::Fnv1a64(bytes.data(), bytes.size(), Core::kFnv1a64StandardBasis);
}

bool ValidateRecord(const ContainerRecord& record,
                    const ContainerDefinitionTable& definitions,
                    const ItemTraitsTable& items,
                    std::string& error) {
    const ContainerComponent& c = record.state;
    const auto* def = definitions.Find(c.definition_id);
    if (!def) {
        error = "unknown container definition: " + c.definition_id;
        return false;
    }
    if (c.store.slots.size() != def->slots) {
        error = "slot count differs from definition " + def->id;
        return false;
    }
    ItemStore probe = MakeStore(def->slots, def->max_mass_g, def->max_volume_ml);
    probe.allowed_tags = def->allowed_tags;
    probe.denied_tags = def->denied_tags;
    for (const auto& stack : c.store.slots) {
        if (stack.empty()) {
            if (!stack.item_id.empty()) {
                error = "empty slot carries an item id";
                return false;
            }
            continue;
        }
        const auto* item = items.Find(stack.item_id);
        if (!item) {
            error = "unknown item id in container: " + stack.item_id;
            return false;
        }
        if (!stack.state.Fits(item->state_kind)) {
            error = "invalid state for container item: " + stack.item_id;
            return false;
        }
        if (stack.count > item->max_stack) {
            error = "stack exceeds item stack limit: " + stack.item_id;
            return false;
        }
        const bool denied = std::any_of(
            def->denied_tags.begin(), def->denied_tags.end(), [&](const std::string& tag) {
                return std::binary_search(item->tags.begin(), item->tags.end(), tag);
            });
        const bool allowed =
            def->allowed_tags.empty() ||
            std::any_of(
                def->allowed_tags.begin(), def->allowed_tags.end(), [&](const std::string& tag) {
                    return std::binary_search(item->tags.begin(), item->tags.end(), tag);
                });
        if (denied || !allowed) {
            error = "item violates the container filter: " + stack.item_id;
            return false;
        }
    }
    if (StoreMassG(c.store, items) > def->max_mass_g ||
        StoreVolumeMl(c.store, items) > def->max_volume_ml) {
        error = "container contents exceed mass or volume limits";
        return false;
    }
    if (HasDuplicateSerial(c.store)) {
        error = "one serial appears more than once in the container";
        return false;
    }
    if (c.charge_since_tick != 0 &&
        std::none_of(c.store.slots.begin(), c.store.slots.end(), [](const ItemStack& stack) {
            return stack.state.cell.present();
        })) {
        error = "charge anchor set while no cell is held";
        return false;
    }
    const bool moving = c.lid == LidState::Opening || c.lid == LidState::Closing;
    if ((c.settle_remaining != 0) != moving ||
        c.settle_remaining >
            (c.lid == LidState::Opening ? def->open_settle_ticks : def->close_settle_ticks)) {
        error = "settle countdown inconsistent with lid state";
        return false;
    }
    if (c.locked && (!def->lockable || c.lid != LidState::Closed || c.lock_code == 0)) {
        error = "locked state inconsistent with definition or lid";
        return false;
    }
    if (!c.locked && c.lock_code != 0) {
        error = "lock code present while unlocked";
        return false;
    }
    return true;
}
} // namespace

ContainerSnapshot BuildContainerSnapshot(const entt::registry& registry) {
    ContainerSnapshot snapshot;
    const auto view = registry.view<const ContainerComponent, const SimulationIdentityComponent>();
    for (const auto entity : view) {
        ContainerRecord record;
        record.id = view.get<const SimulationIdentityComponent>(entity).id;
        record.state = view.get<const ContainerComponent>(entity);
        snapshot.containers.push_back(std::move(record));
    }
    std::sort(snapshot.containers.begin(),
              snapshot.containers.end(),
              [](const ContainerRecord& a, const ContainerRecord& b) { return a.id < b.id; });
    if (std::adjacent_find(snapshot.containers.begin(),
                           snapshot.containers.end(),
                           [](const ContainerRecord& a, const ContainerRecord& b) {
                               return a.id == b.id;
                           }) != snapshot.containers.end())
        throw std::invalid_argument("duplicate container identity");
    return snapshot;
}

std::string SerializeContainerSnapshot(const ContainerSnapshot& snapshot) {
    if (snapshot.containers.empty())
        return {};
    const bool cells =
        std::any_of(snapshot.containers.begin(),
                    snapshot.containers.end(),
                    [](const ContainerRecord& r) { return NeedsCellLayout(r.state); });
    std::string out(kMagic);
    PutU(out, cells ? kContainerFormatVersionCells : kContainerFormatVersion, 2);
    PutU(out, snapshot.containers.size(), 4);
    for (const auto& record : snapshot.containers) {
        const ContainerComponent& c = record.state;
        PutU(out, record.id, 8);
        PutU(out, c.definition_id.size(), 2);
        out += c.definition_id;
        PutU(out, static_cast<std::uint8_t>(c.lid), 1);
        PutU(out, c.locked ? 1 : 0, 1);
        PutU(out, c.settle_remaining, 2);
        PutU(out, c.lock_code, 8);
        if (cells)
            PutU(out, c.charge_since_tick, 8);
        PutU(out, c.store.slots.size(), 2);
        for (const auto& stack : c.store.slots) {
            PutU(out, stack.item_id.size(), 2);
            out += stack.item_id;
            PutU(out, stack.count, 4);
            PutU(out, stack.state.condition, 1);
            PutU(out, stack.state.made_tick, 8);
            if (cells) {
                PutU(out, stack.state.tool_serial, 8);
                PutU(out, stack.state.cell.serial, 8);
                PutU(out, stack.state.cell.charge, 2);
                PutU(out, stack.state.cell.progress, 2);
                PutU(out, stack.state.cell.damaged, 1);
                PutU(out, stack.state.cell.last_turn_plus_one, 8);
            }
        }
    }
    PutU(out, Fnv1a(out), 8);
    return out;
}

std::string CanonicalContainerState(const entt::registry& registry) {
    // No container entities: skip the snapshot allocation entirely.
    if (registry.view<const ContainerComponent>().empty())
        return {};
    return SerializeContainerSnapshot(BuildContainerSnapshot(registry));
}

namespace {
// Shared strict decoder. With null tables only the framing is checked (magic, bounds, checksum,
// ordering, field ranges, no trailing bytes); with both tables the records are also validated
// against their definitions and the item table.
bool DecodeContainerSnapshot(std::string_view bytes,
                             const ContainerDefinitionTable* definitions,
                             const ItemTraitsTable* items,
                             ContainerSnapshot& out,
                             std::string& error) {
    const auto refuse = [&](const char* what) {
        error = std::string("container state: ") + what;
        return false;
    };
    if (bytes.empty()) {
        out = {};
        error.clear();
        return true;
    }
    if (bytes.size() > kMaxPersistedBytes || bytes.size() < kMagic.size() + 2 + 4 + 8)
        return refuse("size out of range");
    if (bytes.substr(0, kMagic.size()) != kMagic)
        return refuse("bad magic");
    const std::string_view body = bytes.substr(0, bytes.size() - 8);
    Reader trailer(bytes.substr(bytes.size() - 8));
    std::uint64_t checksum = 0;
    if (!trailer.U(checksum, 8) || checksum != Fnv1a(body))
        return refuse("checksum mismatch");
    Reader in(body);
    std::string magic;
    std::uint64_t version = 0, count = 0;
    if (!in.Str(magic, kMagic.size()) || !in.U(version, 2) || !in.U(count, 4))
        return refuse("truncated header");
    // Version 2 is the layout before cells existed; it reads with no cells and no anchor.
    if (version != kContainerFormatVersion && version != kContainerFormatVersionCells)
        return refuse("unsupported version");
    const bool cells = version == kContainerFormatVersionCells;
    if (count == 0 || count > kMaxPersistedContainers)
        return refuse("container count out of range");
    ContainerSnapshot candidate;
    candidate.containers.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(count, 1024)));
    std::uint64_t previous = 0;
    for (std::uint64_t index = 0; index < count; ++index) {
        ContainerRecord record;
        std::uint64_t def_len = 0, lid = 0, locked = 0, settle = 0, code = 0, slots = 0;
        if (!in.U(record.id, 8) || !in.U(def_len, 2))
            return refuse("truncated record");
        if (record.id == 0 || (index != 0 && record.id <= previous))
            return refuse("ids must be nonzero, ascending and unique");
        previous = record.id;
        ContainerComponent& c = record.state;
        if (def_len == 0 || def_len > kMaxIdBytes || !in.Str(c.definition_id, def_len) ||
            !IsValidId(c.definition_id))
            return refuse("invalid definition id");
        if (!in.U(lid, 1) || !in.U(locked, 1) || !in.U(settle, 2) || !in.U(code, 8) ||
            (cells && !in.U(record.state.charge_since_tick, 8)) || !in.U(slots, 2))
            return refuse("truncated record");
        if (record.state.charge_since_tick > world::WorldClock::kTickLimit)
            return refuse("charge anchor out of range");
        if (lid > static_cast<std::uint64_t>(LidState::Closing) || locked > 1 || slots == 0 ||
            slots > kMaxSlots)
            return refuse("field out of range");
        c.lid = static_cast<LidState>(lid);
        c.locked = locked == 1;
        c.settle_remaining = static_cast<std::uint16_t>(settle);
        c.lock_code = code;
        c.store.slots.resize(static_cast<std::size_t>(slots));
        for (auto& stack : c.store.slots) {
            std::uint64_t item_len = 0, stack_count = 0;
            if (!in.U(item_len, 2) || item_len > kMaxIdBytes || !in.Str(stack.item_id, item_len) ||
                !in.U(stack_count, 4))
                return refuse("truncated or oversized slot");
            if ((item_len == 0) != (stack_count == 0) ||
                (item_len != 0 && !IsValidId(stack.item_id)))
                return refuse("slot item id and count disagree");
            stack.count = static_cast<std::uint32_t>(stack_count);
            std::uint64_t condition = 0;
            if (!in.U(condition, 1) || !in.U(stack.state.made_tick, 8)) {
                return refuse("invalid item state");
            }
            stack.state.condition = static_cast<std::uint8_t>(condition);
            if (cells) {
                std::uint64_t charge = 0, progress = 0, damaged = 0;
                if (!in.U(stack.state.tool_serial, 8) || !in.U(stack.state.cell.serial, 8) ||
                    !in.U(charge, 2) || !in.U(progress, 2) || !in.U(damaged, 1) ||
                    !in.U(stack.state.cell.last_turn_plus_one, 8)) {
                    return refuse("invalid item state");
                }
                stack.state.cell.charge = static_cast<std::uint16_t>(charge);
                stack.state.cell.progress = static_cast<std::uint16_t>(progress);
                stack.state.cell.damaged = static_cast<std::uint8_t>(damaged);
            }
            if (!stack.ValidState()) {
                return refuse("invalid item state");
            }
        }
        if (definitions && items) {
            const auto* def = definitions->Find(c.definition_id);
            if (def) {
                // Limits and filters come from the definition, never from the save.
                c.store.max_mass_g = def->max_mass_g;
                c.store.max_volume_ml = def->max_volume_ml;
                c.store.allowed_tags = def->allowed_tags;
                c.store.denied_tags = def->denied_tags;
            }
            if (!ValidateRecord(record, *definitions, *items, error)) {
                error = "container state: " + error;
                return false;
            }
        }
        candidate.containers.push_back(std::move(record));
    }
    if (!in.done())
        return refuse("trailing bytes");
    out = std::move(candidate);
    error.clear();
    return true;
}
} // namespace

bool LoadContainerSnapshot(std::string_view bytes,
                           const ContainerDefinitionTable& definitions,
                           const ItemTraitsTable& items,
                           ContainerSnapshot& out,
                           std::string& error) {
    return DecodeContainerSnapshot(bytes, &definitions, &items, out, error);
}

bool ValidateContainerMemberFraming(std::string_view bytes,
                                    std::string& error,
                                    ContainerSnapshot* decoded) {
    if (bytes.empty()) {
        // A present member is never empty: zero containers write no member at all.
        error = "container state: empty member";
        return false;
    }
    ContainerSnapshot candidate;
    if (!DecodeContainerSnapshot(bytes, nullptr, nullptr, candidate, error))
        return false;
    if (decoded)
        *decoded = std::move(candidate);
    return true;
}

bool WriteContainerStateMember(const std::filesystem::path& save_dir,
                               const std::string& bytes,
                               std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path destination = save_dir / kContainerStatePath;
    if (bytes.size() > kMaxPersistedBytes) {
        error = "container state exceeds the member byte limit";
        return false;
    }
    if (bytes.empty()) {
        fs::remove(destination, ec);
        if (ec) {
            error = "cannot remove stale container state: " + ec.message();
            return false;
        }
        error.clear();
        return true;
    }
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        error = "cannot create save directory: " + ec.message();
        return false;
    }
    fs::path staging = destination;
    staging += ".staging";
    {
        std::ofstream out(staging, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            error = "cannot write container state";
            return false;
        }
    }
    fs::rename(staging, destination, ec);
    if (ec) {
        fs::remove(staging, ec);
        error = "cannot publish container state";
        return false;
    }
    error.clear();
    return true;
}

bool ReadContainerStateMember(const std::filesystem::path& save_dir,
                              std::string& bytes,
                              std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path source = save_dir / kContainerStatePath;
    const auto status = fs::symlink_status(source, ec);
    if (!fs::exists(status)) {
        bytes.clear();
        error.clear();
        return true;
    }
    if (!fs::is_regular_file(status) || fs::file_size(source, ec) > kMaxPersistedBytes || ec) {
        error = "container state member is not a bounded regular file";
        return false;
    }
    std::ifstream in(source, std::ios::binary);
    std::string loaded(static_cast<std::size_t>(fs::file_size(source)), '\0');
    in.read(loaded.data(), static_cast<std::streamsize>(loaded.size()));
    if (!in || in.gcount() != static_cast<std::streamsize>(loaded.size())) {
        error = "cannot read container state";
        return false;
    }
    bytes = std::move(loaded);
    error.clear();
    return true;
}

void ApplyContainerSnapshot(entt::registry& registry, const ContainerSnapshot& snapshot) {
    if (snapshot.containers.empty())
        return;
    std::map<std::uint64_t, entt::entity> by_id;
    for (const auto entity : registry.view<const SimulationIdentityComponent>())
        by_id.emplace(registry.get<const SimulationIdentityComponent>(entity).id, entity);
    for (const auto& record : snapshot.containers) {
        entt::entity entity;
        if (const auto found = by_id.find(record.id); found != by_id.end()) {
            entity = found->second;
        } else {
            entity = registry.create();
            registry.emplace<SimulationIdentityComponent>(entity, record.id);
        }
        ContainerComponent restored = record.state;
        if (const auto* existing = registry.try_get<ContainerComponent>(entity)) {
            restored.access_x_mm = existing->access_x_mm;
            restored.access_y_mm = existing->access_y_mm;
            restored.access_z_mm = existing->access_z_mm;
            // A reload over a live container must look changed to clients that acked it.
            restored.revision = existing->revision + 1;
        }
        registry.emplace_or_replace<ContainerComponent>(entity, std::move(restored));
    }
}

void ReplaceContainerSnapshot(entt::registry& registry, const ContainerSnapshot& snapshot) {
    // The records are sorted by id, so membership is a binary search.
    const auto kept = [&snapshot](std::uint64_t id) {
        return std::binary_search(
            snapshot.containers.begin(),
            snapshot.containers.end(),
            ContainerRecord{id, {}},
            [](const ContainerRecord& a, const ContainerRecord& b) { return a.id < b.id; });
    };
    std::vector<entt::entity> stale;
    const auto view = registry.view<const ContainerComponent, const SimulationIdentityComponent>();
    for (const auto entity : view)
        if (!kept(view.get<const SimulationIdentityComponent>(entity).id))
            stale.push_back(entity);
    registry.destroy(stale.begin(), stale.end());
    ApplyContainerSnapshot(registry, snapshot);
}

} // namespace Luminumbra::Containers
