#pragma once

// Authoritative container operations: open, close, lock, unlock, take, put, transfer.
//
// Every operation is validated before any state changes. A refused operation returns an
// explicit Refusal, leaves every store byte-identical, and emits one `Refused` cue event so
// the player (or an AI/script caller) always gets feedback. A successful operation emits the
// state-change cue events (OpenStarted/OpenSettled, ItemTaken, ...). Players, AI and mods call
// the same functions: nothing here knows who the actor is.
//
// Check order (the first failing check wins), used by every verb:
//   definition known -> reach (actor within the access radius of the access frame) ->
//   lock/lid state -> item/slot validity -> filter -> room -> mass -> volume.

#include "ContainerTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Containers {

enum class Verb : std::uint8_t {
    Open = 0,
    Close,
    Lock,
    Unlock,
    Take,
    Put,
    Transfer
};

enum class Refusal : std::uint8_t {
    None = 0,
    UnknownDefinition,
    OutOfReach,
    AlreadyOpen,
    AlreadyClosed,
    Busy,      // lid is mid-settle
    NotOpen,   // item operations need a fully open lid
    NotClosed, // locking needs a fully closed lid
    Locked,
    NotLockable,
    AlreadyLocked,
    NotLocked,
    WrongCode,
    InvalidSlot,
    InvalidCount,
    SlotEmpty,
    NotEnoughItems,
    UnknownItem,
    FilterRejected,
    NoRoom,
    MassLimit,
    VolumeLimit,
    SameStore,
    NoInventory,
    NotSettled, // a cell in a charger whose charge cannot be brought up to date
};
[[nodiscard]] const char* RefusalName(Refusal refusal);
[[nodiscard]] const char* VerbName(Verb verb);

// Whoever performs the verb: a player avatar, an AI creature or a script. Position is integer
// millimetres in the same frame as ContainerComponent::access_*_mm.
struct Actor {
    std::int64_t x_mm = 0, y_mm = 0, z_mm = 0;
    ItemStore* inventory = nullptr; // carried inventory; may be null for open/close/lock verbs
};

enum class EventKind : std::uint8_t {
    OpenStarted = 0,
    OpenSettled,
    CloseStarted,
    CloseSettled,
    Locked,
    Unlocked,
    ItemTaken,
    ItemPut,
    Refused,
};
[[nodiscard]] const char* EventKindName(EventKind kind);

// One cue for audio/VFX/UI. `tick` and `ordinal` order events deterministically: a consumer
// that plays them in (tick, ordinal) order replays the exact authoritative sequence. The cue
// names are the kit's event name and its fallback; the engine never plays audio here.
struct ContainerEvent {
    std::uint64_t tick = 0;
    std::uint32_t ordinal = 0;
    std::uint64_t container_id = 0;
    EventKind kind = EventKind::Refused;
    Verb verb = Verb::Open;          // verb that produced the event
    Refusal refusal = Refusal::None; // set for Refused
    std::uint32_t slot = 0;
    std::uint32_t count = 0;
    std::string item_id;
    std::string cue;
    std::string cue_fallback;
    bool operator==(const ContainerEvent&) const = default;
};

// Bounded per-drain stream. A full stream drops further events and counts them, so a runaway
// caller cannot grow memory; consumers drain once per fixed tick.
class ContainerEventStream {
public:
    static constexpr std::size_t kMaxEvents = 1024;
    void Push(ContainerEvent event);
    // Moves out the pending events and resets the dropped counter.
    [[nodiscard]] std::vector<ContainerEvent> Drain();
    [[nodiscard]] const std::vector<ContainerEvent>& pending() const {
        return m_events;
    }
    [[nodiscard]] std::uint64_t dropped() const {
        return m_dropped;
    }

private:
    std::vector<ContainerEvent> m_events;
    std::uint64_t m_dropped = 0;
    std::uint32_t m_next_ordinal = 0;
    std::uint64_t m_ordinal_tick = 0;
};

// How a charger treats the cell it holds. The game layer knows which containers charge and at
// what rate; the verbs below only ask. A container that is not a charger never charges.
class StoreCharging {
public:
    virtual ~StoreCharging() = default;
    [[nodiscard]] virtual bool Charges(const std::string& definition_id) const = 0;
    // The cell as it is at `now`, when it was `base` from `anchor` on. Null when that cannot be
    // told (an anchor in the future, an impossible cell).
    [[nodiscard]] virtual std::optional<CellState> At(const std::string& definition_id,
                                                      const std::string& item_id,
                                                      const CellState& base,
                                                      std::uint64_t anchor,
                                                      std::uint64_t now) const = 0;
};

struct OpContext {
    const ItemTraitsTable& items;
    const ContainerDefinitionTable& definitions;
    ContainerEventStream* events = nullptr; // null: no feedback sink (tests of pure validation)
    std::uint64_t tick = 0;
    // Charging. Without `chargers` no container charges. `charge_tick` is the tick of the action
    // itself: a cell put into a charger starts counting there, and a cell taken out is settled to
    // there, whatever the container step has counted so far.
    const StoreCharging* chargers = nullptr;
    std::uint64_t charge_tick = 0;
};

struct OpResult {
    Refusal refusal = Refusal::None;
    std::uint32_t moved = 0; // units moved by take/put/transfer
    [[nodiscard]] bool ok() const {
        return refusal == Refusal::None;
    }
};

// A store without a lid, such as what somebody carries. How many units of an item, up to
// `count`, one insert would take, and the insert itself: all of `count`, or nothing.
[[nodiscard]] std::uint32_t RoomFor(const OpContext& ctx,
                                    const ItemStore& store,
                                    const std::string& item_id,
                                    std::uint32_t count,
                                    ItemState state = {});
[[nodiscard]] Refusal Insert(const OpContext& ctx,
                             ItemStore& store,
                             const std::string& item_id,
                             std::uint32_t count,
                             ItemState state = {});

// Pure validation: no state change and no event. The mutating verbs call these first, so the
// context-action list shows exactly what the verb would do.
[[nodiscard]] Refusal CheckOpen(const OpContext& ctx, const ContainerComponent& c, const Actor& a);
[[nodiscard]] Refusal CheckClose(const OpContext& ctx, const ContainerComponent& c, const Actor& a);
[[nodiscard]] Refusal
CheckLock(const OpContext& ctx, const ContainerComponent& c, const Actor& a, std::uint64_t code);
[[nodiscard]] Refusal
CheckUnlock(const OpContext& ctx, const ContainerComponent& c, const Actor& a, std::uint64_t code);
[[nodiscard]] Refusal CheckTake(const OpContext& ctx,
                                const ContainerComponent& c,
                                const Actor& a,
                                std::uint32_t slot,
                                std::uint32_t count);
[[nodiscard]] Refusal CheckPut(const OpContext& ctx,
                               const ContainerComponent& c,
                               const Actor& a,
                               std::uint32_t actor_slot,
                               std::uint32_t count);
[[nodiscard]] Refusal CheckTransfer(const OpContext& ctx,
                                    const ContainerComponent& from,
                                    const ContainerComponent& to,
                                    const Actor& a,
                                    std::uint32_t slot,
                                    std::uint32_t count);

[[nodiscard]] OpResult
Open(const OpContext& ctx, std::uint64_t id, ContainerComponent& c, const Actor& a);
[[nodiscard]] OpResult
Close(const OpContext& ctx, std::uint64_t id, ContainerComponent& c, const Actor& a);
[[nodiscard]] OpResult Lock(const OpContext& ctx,
                            std::uint64_t id,
                            ContainerComponent& c,
                            const Actor& a,
                            std::uint64_t code);
[[nodiscard]] OpResult Unlock(const OpContext& ctx,
                              std::uint64_t id,
                              ContainerComponent& c,
                              const Actor& a,
                              std::uint64_t code);
// Container slot -> actor inventory.
[[nodiscard]] OpResult Take(const OpContext& ctx,
                            std::uint64_t id,
                            ContainerComponent& c,
                            const Actor& a,
                            std::uint32_t slot,
                            std::uint32_t count);
// Actor inventory slot -> container.
[[nodiscard]] OpResult Put(const OpContext& ctx,
                           std::uint64_t id,
                           ContainerComponent& c,
                           const Actor& a,
                           std::uint32_t actor_slot,
                           std::uint32_t count);
// Container slot -> another container; the actor must reach both and both lids must be open.
[[nodiscard]] OpResult Transfer(const OpContext& ctx,
                                std::uint64_t from_id,
                                ContainerComponent& from,
                                std::uint64_t to_id,
                                ContainerComponent& to,
                                const Actor& a,
                                std::uint32_t slot,
                                std::uint32_t count);

// Advances the lid settle countdown by one fixed tick and emits `OpenSettled` or
// `CloseSettled` on the tick the lid lands. No-op (and no event) when no settle is pending.
void TickContainer(const OpContext& ctx, std::uint64_t id, ContainerComponent& c);

// Registry stage: ticks every container carrying a SimulationIdentityComponent, in ascending
// identity order. With no ContainerComponent in the registry this does no work.
void TickContainers(entt::registry& registry, const OpContext& ctx);

// DayZ-style context action list for one container and actor. Every entry is the exact verb
// call that would run; `why_not` is the explicit refusal when disabled so the UI can grey the
// row with a reason instead of hiding it.
struct ContextAction {
    Verb verb = Verb::Open;
    std::uint32_t slot = 0;
    std::uint32_t count = 0;
    Refusal why_not = Refusal::None;
    [[nodiscard]] bool enabled() const {
        return why_not == Refusal::None;
    }
    bool operator==(const ContextAction&) const = default;
};
[[nodiscard]] std::vector<ContextAction>
ListContextActions(const OpContext& ctx, const ContainerComponent& c, const Actor& a);

} // namespace Luminumbra::Containers
