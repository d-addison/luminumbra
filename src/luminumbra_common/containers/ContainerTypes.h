#pragma once

// Prop containers: generic item-stack model, container definitions and the opt-in
// ContainerComponent.
//
// The engine knows no game items. An item is a string id (`^[a-z][a-z0-9_]{0,63}$`), an
// integer count, per-stack state and physical traits (mass in grams, volume in millilitres,
// a per-slot stack limit and tags) supplied by an ItemTraitsTable that the game or a fixture
// fills. Everything here is integer state so it can feed hashes, saves and replication.
//
// OPT-IN: a registry with no ContainerComponent does zero container work and contributes zero
// bytes to any hash, save or replication message.

#include "ItemState.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <entt/entt.hpp>
#include <nlohmann/json_fwd.hpp>

namespace Luminumbra::Containers {

inline constexpr std::size_t kMaxIdBytes = 64;
inline constexpr std::size_t kMaxTagBytes = 32;
inline constexpr std::size_t kMaxNodeNameBytes = 64;
inline constexpr std::size_t kMaxSlots = 64;
inline constexpr std::size_t kMaxTags = 16;
inline constexpr std::uint32_t kMaxSettleTicks = 120;
inline constexpr std::uint32_t kMaxAccessRadiusMm = 10'000;
inline constexpr std::uint32_t kMaxStackCount = 1'000'000;

// `^[a-z][a-z0-9_]{0,63}$`: item ids, definition ids and cue event names.
[[nodiscard]] bool IsValidId(std::string_view id);
// `^[a-z][a-z0-9_]{0,31}$`
[[nodiscard]] bool IsValidTag(std::string_view tag);
// `^[A-Za-z0-9_.:-]{1,64}$`: GLB node and socket names (plain strings; the joint format is
// owned elsewhere).
[[nodiscard]] bool IsValidNodeName(std::string_view name);

// --- Item model ------------------------------------------------------------------------------

struct ItemTraits {
    std::uint32_t mass_g = 0;      // per unit
    std::uint32_t volume_ml = 0;   // per unit
    std::uint32_t max_stack = 1;   // units per slot, 1..kMaxStackCount
    std::vector<std::string> tags; // sorted, unique
    ItemStateKind state_kind = ItemStateKind::None;
    // Only for SocketTool: the item id whose cell fits the socket. An installed cell adds its own
    // mass and volume to the tool it sits in.
    std::string socket_item{};
};

// Deterministic id -> traits lookup. Owned by the game (or a test fixture).
class ItemTraitsTable {
public:
    // Refuses invalid ids/tags/limits and duplicates; leaves the table unchanged on failure.
    [[nodiscard]] bool Add(std::string id, ItemTraits traits, std::string& error);
    [[nodiscard]] const ItemTraits* Find(std::string_view id) const;
    [[nodiscard]] std::size_t size() const {
        return m_items.size();
    }

private:
    std::map<std::string, ItemTraits, std::less<>> m_items;
};

struct ItemStack {
    std::string item_id; // empty when the slot is empty
    std::uint32_t count = 0;
    ItemState state{};

    // Checks possible without a catalogue, including while reading a replication delta.
    [[nodiscard]] bool ValidState() const {
        if (empty()) {
            return state == ItemState{};
        }
        return state.Valid() && count <= kMaxStackCount &&
               (count == 1 || (state.condition == 100 && !state.Serialized()));
    }

    // Only after checking kind and room. The oldest batch wins so moving between stores
    // can never renew food. Unmoved units keep their own date. Tools have no stack room, and an
    // individually identified item (cell, socketed tool) has a stack limit of one, so it is
    // never merged.
    void Merge(std::uint32_t units, ItemState incoming) {
        count += units;
        state.made_tick = (std::min)(state.made_tick, incoming.made_tick);
    }
    void Remove(std::uint32_t units) {
        count -= units;
        if (empty()) {
            *this = {};
        }
    }
    [[nodiscard]] bool empty() const {
        return count == 0;
    }
    bool operator==(const ItemStack&) const = default;
};

// --- Kit definition (the `"container": {...}` object on a placeable prop part) ----------------

struct CueRef {
    std::string event;    // kit-chosen cue event name, may be empty
    std::string fallback; // engine/generic cue used when `event` has no audio/VFX binding
    bool operator==(const CueRef&) const = default;
};

struct ContainerDefinition {
    std::string id; // the prop part id this definition belongs to
    std::uint32_t slots = 1;
    std::uint64_t max_mass_g = 0;
    std::uint64_t max_volume_ml = 0;
    std::vector<std::string> allowed_tags; // empty: any item may enter
    std::vector<std::string> denied_tags;
    std::string access_frame; // socket/frame name the actor must be near
    std::uint32_t access_radius_mm = 1500;
    std::string articulation; // lid/door node name; "" = no moving part
    std::uint32_t open_settle_ticks = 0;
    std::uint32_t close_settle_ticks = 0;
    CueRef open_cue{"", "container_open"};
    CueRef close_cue{"", "container_close"};
    CueRef refuse_cue{"", "container_refuse"};
    CueRef lock_cue{"", "container_lock"};
    bool lockable = false;
    bool operator==(const ContainerDefinition&) const = default;
};

// Strict parse of one `container` object. `id` becomes the definition id (the part id).
// Unknown keys, wrong types, out-of-range values or malformed names refuse with a message.
[[nodiscard]] bool ParseContainerDefinition(const nlohmann::json& object,
                                            std::string_view part_id,
                                            ContainerDefinition& out,
                                            std::string& error);

class ContainerDefinitionTable {
public:
    [[nodiscard]] bool Add(ContainerDefinition definition, std::string& error);
    [[nodiscard]] const ContainerDefinition* Find(std::string_view id) const;
    // Reads a kit snippet: {"parts": [{"id": ..., "container": {...}}, ...]}. Parts without a
    // `container` key are skipped. Transactional.
    [[nodiscard]] bool AddFromKitJson(const nlohmann::json& kit, std::string& error);
    [[nodiscard]] std::size_t size() const {
        return m_definitions.size();
    }

private:
    std::map<std::string, ContainerDefinition, std::less<>> m_definitions;
};

// --- Runtime state -----------------------------------------------------------------------------

// Fixed-size slot array plus the limits it must satisfy. An actor's carried inventory is an
// ItemStore with no lid; a container component owns one more.
struct ItemStore {
    std::vector<ItemStack> slots;
    std::uint64_t max_mass_g = 0;
    std::uint64_t max_volume_ml = 0;
    std::vector<std::string> allowed_tags;
    std::vector<std::string> denied_tags;
    bool operator==(const ItemStore&) const = default;
};

[[nodiscard]] ItemStore
MakeStore(std::uint32_t slots, std::uint64_t max_mass_g, std::uint64_t max_volume_ml);

enum class LidState : std::uint8_t {
    Closed = 0,
    Opening = 1,
    Open = 2,
    Closing = 3
};

struct ContainerComponent {
    std::string definition_id;
    ItemStore store;
    LidState lid = LidState::Closed;
    std::uint16_t settle_remaining = 0; // ticks left in Opening/Closing
    bool locked = false;
    std::uint64_t lock_code = 0; // 0 while unlocked; never replicated
    // Tick the loaded cell last had its charge brought up to date (a charger keeps its cell's
    // charge as whole units counted from this tick). Zero while no charge is being counted.
    // Persisted and replicated with the container; part of the persisted-state equality.
    std::uint64_t charge_since_tick = 0;
    // Placement-derived world position of the access frame (integer mm). Not persisted: the
    // placement system re-supplies it when the prop is re-placed.
    std::int64_t access_x_mm = 0, access_y_mm = 0, access_z_mm = 0;
    // Bumped on every authoritative change; replication compares it against acked values.
    std::uint32_t revision = 0;
    // Persisted-state equality (the placement-derived frame and the revision are excluded).
    [[nodiscard]] bool SameState(const ContainerComponent& other) const;
};

// Carried inventory of an actor (player or AI).
struct InventoryComponent {
    ItemStore store;
};

[[nodiscard]] ContainerComponent MakeContainer(const ContainerDefinition& definition);

// Total mass / volume of the stacks in a store. Unknown ids count as zero; callers validate ids
// before admitting stacks.
[[nodiscard]] std::uint64_t StoreMassG(const ItemStore& store, const ItemTraitsTable& traits);
[[nodiscard]] std::uint64_t StoreVolumeMl(const ItemStore& store, const ItemTraitsTable& traits);

// True when one serial (a tool's or a cell's, installed or loose) appears more than once in the
// store, which would mean one physical item in two places. Stores that carry serialized items
// must never be admitted, saved or produced in that state.
[[nodiscard]] bool HasDuplicateSerial(const ItemStore& store);
// True when any serial of `state` is also carried by a stack of `store`.
[[nodiscard]] bool SharesSerial(const ItemStore& store, const ItemState& state);
// Records every serial of `state` in `identities`, the set that also holds the world's persistent
// identities, so a serial can never equal an entity, a ground object or another item. False when
// a serial is already there, is not below the allocator `cursor`, or the cell's last-turn stamp
// lies after `tick`. A refusal may leave some serials added: callers drop the set then.
[[nodiscard]] bool ClaimSerials(const ItemState& state,
                                std::uint64_t cursor,
                                std::uint64_t tick,
                                std::set<std::uint64_t>& identities);
[[nodiscard]] bool ClaimSerials(const ItemStore& store,
                                std::uint64_t cursor,
                                std::uint64_t tick,
                                std::set<std::uint64_t>& identities);

} // namespace Luminumbra::Containers
