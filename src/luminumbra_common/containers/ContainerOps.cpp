#include "ContainerOps.h"

#include "../components/SimulationIdentityComponent.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Containers {
namespace {

constexpr const char* kTakeCue = "container_take";
constexpr const char* kPutCue = "container_put";

bool InReach(const ContainerComponent& c, const ContainerDefinition& def, const Actor& a) {
    const std::int64_t radius = def.access_radius_mm;
    const std::int64_t dx = a.x_mm - c.access_x_mm;
    const std::int64_t dy = a.y_mm - c.access_y_mm;
    const std::int64_t dz = a.z_mm - c.access_z_mm;
    // Per-axis early out keeps the squared sum far from int64 overflow.
    if (dx > radius || dx < -radius || dy > radius || dy < -radius || dz > radius || dz < -radius)
        return false;
    return dx * dx + dy * dy + dz * dz <= radius * radius;
}

bool ItemAccepted(const ItemStore& store, const ItemTraits& item) {
    const auto has = [&](const std::string& tag) {
        return std::binary_search(item.tags.begin(), item.tags.end(), tag);
    };
    if (std::any_of(store.denied_tags.begin(), store.denied_tags.end(), has))
        return false;
    return store.allowed_tags.empty() ||
           std::any_of(store.allowed_tags.begin(), store.allowed_tags.end(), has);
}

// Plans inserting `count` units of `item_id` into `store`. On success `planned` holds the
// resulting slot array (merge into existing stacks first, lowest slot first, then the first
// empty slots); `store` itself is never touched.
Refusal PlanInsert(const OpContext& ctx,
                   const ItemStore& store,
                   const std::string& item_id,
                   std::uint32_t count,
                   ItemState state,
                   std::vector<ItemStack>& planned) {
    const ItemTraits* item = ctx.items.Find(item_id);
    if (!item)
        return Refusal::UnknownItem;
    if (!state.Fits(item->state_kind) || !ItemAccepted(store, *item)) {
        return Refusal::FilterRejected;
    }
    // One serial is one physical item: a count above one would copy it into several places.
    if (state.Serialized() && count != 1) {
        return Refusal::InvalidCount;
    }
    // ... and a second copy of a serial already in this store would be a duplicate.
    if (SharesSerial(store, state)) {
        return Refusal::FilterRejected;
    }
    planned = store.slots;
    std::uint32_t remaining = count;
    for (auto& slot : planned) {
        if (remaining == 0)
            break;
        if (!slot.empty() && slot.item_id == item_id && slot.count < item->max_stack) {
            const std::uint32_t add = std::min(remaining, item->max_stack - slot.count);
            slot.Merge(add, state);
            remaining -= add;
        }
    }
    for (auto& slot : planned) {
        if (remaining == 0)
            break;
        if (slot.empty()) {
            const std::uint32_t add = std::min(remaining, item->max_stack);
            slot = ItemStack{item_id, add, state};
            remaining -= add;
        }
    }
    if (remaining != 0)
        return Refusal::NoRoom;
    ItemStore probe;
    probe.slots = planned;
    if (StoreMassG(probe, ctx.items) > store.max_mass_g)
        return Refusal::MassLimit;
    if (StoreVolumeMl(probe, ctx.items) > store.max_volume_ml)
        return Refusal::VolumeLimit;
    return Refusal::None;
}

Refusal CheckSource(const ItemStore& from, std::uint32_t slot, std::uint32_t count) {
    if (slot >= from.slots.size())
        return Refusal::InvalidSlot;
    if (count == 0)
        return Refusal::InvalidCount;
    const ItemStack& stack = from.slots[slot];
    if (stack.empty())
        return Refusal::SlotEmpty;
    if (count > stack.count)
        return Refusal::NotEnoughItems;
    return Refusal::None;
}

// Shared move validation: source slot, then destination plan.
Refusal PlanMove(const OpContext& ctx,
                 const ItemStore& from,
                 const ItemStore& to,
                 std::uint32_t slot,
                 std::uint32_t count,
                 std::vector<ItemStack>& planned) {
    if (const Refusal r = CheckSource(from, slot, count); r != Refusal::None)
        return r;
    const auto& source = from.slots.at(slot);
    return PlanInsert(ctx, to, source.item_id, count, source.state, planned);
}

void Emit(const OpContext& ctx, ContainerEvent event) {
    if (ctx.events) {
        event.tick = ctx.tick;
        ctx.events->Push(std::move(event));
    }
}

void EmitRefusal(const OpContext& ctx,
                 std::uint64_t id,
                 const ContainerComponent& c,
                 Verb verb,
                 Refusal refusal,
                 std::uint32_t slot,
                 std::uint32_t count) {
    ContainerEvent e;
    e.container_id = id;
    e.kind = EventKind::Refused;
    e.verb = verb;
    e.refusal = refusal;
    e.slot = slot;
    e.count = count;
    if (const auto* def = ctx.definitions.Find(c.definition_id)) {
        e.cue = def->refuse_cue.event;
        e.cue_fallback = def->refuse_cue.fallback;
    } else {
        e.cue_fallback = "container_refuse";
    }
    Emit(ctx, std::move(e));
}

void EmitCue(const OpContext& ctx,
             std::uint64_t id,
             EventKind kind,
             Verb verb,
             const CueRef& cue,
             std::uint32_t slot = 0,
             std::uint32_t count = 0,
             std::string item_id = {}) {
    ContainerEvent e;
    e.container_id = id;
    e.kind = kind;
    e.verb = verb;
    e.slot = slot;
    e.count = count;
    e.item_id = std::move(item_id);
    e.cue = cue.event;
    e.cue_fallback = cue.fallback;
    Emit(ctx, std::move(e));
}

Refusal ReachAndDefinition(const OpContext& ctx,
                           const ContainerComponent& c,
                           const Actor& a,
                           const ContainerDefinition*& def) {
    def = ctx.definitions.Find(c.definition_id);
    if (!def)
        return Refusal::UnknownDefinition;
    return InReach(c, *def, a) ? Refusal::None : Refusal::OutOfReach;
}

Refusal ItemAccessState(const ContainerComponent& c) {
    if (c.locked)
        return Refusal::Locked;
    return c.lid == LidState::Open ? Refusal::None : Refusal::NotOpen;
}

OpResult Refused(const OpContext& ctx,
                 std::uint64_t id,
                 const ContainerComponent& c,
                 Verb verb,
                 Refusal refusal,
                 std::uint32_t slot = 0,
                 std::uint32_t count = 0) {
    EmitRefusal(ctx, id, c, verb, refusal, slot, count);
    return OpResult{refusal, 0};
}

void Bump(ContainerComponent& c) {
    ++c.revision;
}

bool ChargesHere(const OpContext& ctx, const ContainerComponent& c) {
    return ctx.chargers && ctx.chargers->Charges(c.definition_id);
}

bool HoldsLooseCell(const ItemStack& stack) {
    return !stack.empty() && stack.state.tool_serial == 0 && stack.state.cell.present();
}

// The contents as a withdrawal from `slot` sees them: a cell in a charger has the charge it has
// at the tick of the action. Nothing is changed in `c`; a refused or failed withdrawal leaves
// the base state and the anchor as they were. Null when the charge cannot be told.
std::optional<ItemStore>
SettledForTake(const OpContext& ctx, const ContainerComponent& c, std::uint32_t slot) {
    ItemStore seen = c.store;
    if (!ChargesHere(ctx, c) || slot >= seen.slots.size() || !HoldsLooseCell(seen.slots[slot]))
        return seen;
    ItemStack& stack = seen.slots[slot];
    const auto cell = ctx.chargers->At(
        c.definition_id, stack.item_id, stack.state.cell, c.charge_since_tick, ctx.charge_tick);
    if (!cell)
        return std::nullopt;
    stack.state.cell = *cell;
    return seen;
}

// After a successful withdrawal: a charger without a cell counts nothing.
void RestIfEmpty(const OpContext& ctx, ContainerComponent& c) {
    if (ChargesHere(ctx, c) && std::ranges::none_of(c.store.slots, HoldsLooseCell))
        c.charge_since_tick = 0;
}

// After a successful deposit: the cell that arrived starts counting at the tick of the action.
void StartCounting(const OpContext& ctx, ContainerComponent& c, const ItemState& arrived) {
    if (ChargesHere(ctx, c) && arrived.tool_serial == 0 && arrived.cell.present())
        c.charge_since_tick = ctx.charge_tick;
}

} // namespace

const char* RefusalName(Refusal refusal) {
    switch (refusal) {
        case Refusal::None:
            return "none";
        case Refusal::UnknownDefinition:
            return "unknown_definition";
        case Refusal::OutOfReach:
            return "out_of_reach";
        case Refusal::AlreadyOpen:
            return "already_open";
        case Refusal::AlreadyClosed:
            return "already_closed";
        case Refusal::Busy:
            return "busy";
        case Refusal::NotOpen:
            return "not_open";
        case Refusal::NotClosed:
            return "not_closed";
        case Refusal::Locked:
            return "locked";
        case Refusal::NotLockable:
            return "not_lockable";
        case Refusal::AlreadyLocked:
            return "already_locked";
        case Refusal::NotLocked:
            return "not_locked";
        case Refusal::WrongCode:
            return "wrong_code";
        case Refusal::InvalidSlot:
            return "invalid_slot";
        case Refusal::InvalidCount:
            return "invalid_count";
        case Refusal::SlotEmpty:
            return "slot_empty";
        case Refusal::NotEnoughItems:
            return "not_enough_items";
        case Refusal::UnknownItem:
            return "unknown_item";
        case Refusal::FilterRejected:
            return "filter_rejected";
        case Refusal::NoRoom:
            return "no_room";
        case Refusal::MassLimit:
            return "mass_limit";
        case Refusal::VolumeLimit:
            return "volume_limit";
        case Refusal::SameStore:
            return "same_store";
        case Refusal::NoInventory:
            return "no_inventory";
        case Refusal::NotSettled:
            return "not_settled";
    }
    return "unknown";
}

const char* VerbName(Verb verb) {
    switch (verb) {
        case Verb::Open:
            return "open";
        case Verb::Close:
            return "close";
        case Verb::Lock:
            return "lock";
        case Verb::Unlock:
            return "unlock";
        case Verb::Take:
            return "take";
        case Verb::Put:
            return "put";
        case Verb::Transfer:
            return "transfer";
    }
    return "unknown";
}

const char* EventKindName(EventKind kind) {
    switch (kind) {
        case EventKind::OpenStarted:
            return "open_started";
        case EventKind::OpenSettled:
            return "open_settled";
        case EventKind::CloseStarted:
            return "close_started";
        case EventKind::CloseSettled:
            return "close_settled";
        case EventKind::Locked:
            return "locked";
        case EventKind::Unlocked:
            return "unlocked";
        case EventKind::ItemTaken:
            return "item_taken";
        case EventKind::ItemPut:
            return "item_put";
        case EventKind::Refused:
            return "refused";
    }
    return "unknown";
}

void ContainerEventStream::Push(ContainerEvent event) {
    if (event.tick != m_ordinal_tick) {
        m_ordinal_tick = event.tick;
        m_next_ordinal = 0;
    }
    if (m_events.size() >= kMaxEvents) {
        ++m_dropped;
        return;
    }
    event.ordinal = m_next_ordinal++;
    m_events.push_back(std::move(event));
}

std::vector<ContainerEvent> ContainerEventStream::Drain() {
    std::vector<ContainerEvent> out = std::move(m_events);
    m_events.clear();
    m_dropped = 0;
    return out;
}

// --- Stores without a lid -----------------------------------------------------------------------

std::uint32_t RoomFor(const OpContext& ctx,
                      const ItemStore& store,
                      const std::string& item_id,
                      std::uint32_t count,
                      ItemState state) {
    // An individual item is one unit however many are asked for.
    if (state.Serialized())
        count = (std::min)(count, 1u);
    // Whatever takes some units also takes fewer.
    std::vector<ItemStack> planned;
    std::uint32_t fits = 0, above = count;
    while (fits < above) {
        const std::uint32_t middle = above - (above - fits) / 2;
        if (PlanInsert(ctx, store, item_id, middle, state, planned) == Refusal::None)
            fits = middle;
        else
            above = middle - 1;
    }
    return fits;
}

Refusal Insert(const OpContext& ctx,
               ItemStore& store,
               const std::string& item_id,
               std::uint32_t count,
               ItemState state) {
    if (count == 0)
        return Refusal::InvalidCount;
    std::vector<ItemStack> planned;
    const Refusal refusal = PlanInsert(ctx, store, item_id, count, state, planned);
    if (refusal == Refusal::None)
        store.slots = std::move(planned);
    return refusal;
}

// --- Checks -------------------------------------------------------------------------------------

Refusal CheckOpen(const OpContext& ctx, const ContainerComponent& c, const Actor& a) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (c.locked)
        return Refusal::Locked;
    if (c.lid == LidState::Open || c.lid == LidState::Opening)
        return Refusal::AlreadyOpen;
    if (c.lid == LidState::Closing)
        return Refusal::Busy;
    return Refusal::None;
}

Refusal CheckClose(const OpContext& ctx, const ContainerComponent& c, const Actor& a) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (c.lid == LidState::Closed || c.lid == LidState::Closing)
        return Refusal::AlreadyClosed;
    if (c.lid == LidState::Opening)
        return Refusal::Busy;
    return Refusal::None;
}

Refusal
CheckLock(const OpContext& ctx, const ContainerComponent& c, const Actor& a, std::uint64_t code) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (!def->lockable)
        return Refusal::NotLockable;
    if (c.locked)
        return Refusal::AlreadyLocked;
    if (c.lid != LidState::Closed)
        return Refusal::NotClosed;
    return code == 0 ? Refusal::WrongCode : Refusal::None;
}

Refusal
CheckUnlock(const OpContext& ctx, const ContainerComponent& c, const Actor& a, std::uint64_t code) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (!c.locked)
        return Refusal::NotLocked;
    return code == c.lock_code ? Refusal::None : Refusal::WrongCode;
}

Refusal CheckTake(const OpContext& ctx,
                  const ContainerComponent& c,
                  const Actor& a,
                  std::uint32_t slot,
                  std::uint32_t count) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (const Refusal r = ItemAccessState(c); r != Refusal::None)
        return r;
    if (!a.inventory)
        return Refusal::NoInventory;
    std::vector<ItemStack> planned;
    return PlanMove(ctx, c.store, *a.inventory, slot, count, planned);
}

Refusal CheckPut(const OpContext& ctx,
                 const ContainerComponent& c,
                 const Actor& a,
                 std::uint32_t actor_slot,
                 std::uint32_t count) {
    const ContainerDefinition* def = nullptr;
    if (const Refusal r = ReachAndDefinition(ctx, c, a, def); r != Refusal::None)
        return r;
    if (const Refusal r = ItemAccessState(c); r != Refusal::None)
        return r;
    if (!a.inventory)
        return Refusal::NoInventory;
    std::vector<ItemStack> planned;
    return PlanMove(ctx, *a.inventory, c.store, actor_slot, count, planned);
}

Refusal CheckTransfer(const OpContext& ctx,
                      const ContainerComponent& from,
                      const ContainerComponent& to,
                      const Actor& a,
                      std::uint32_t slot,
                      std::uint32_t count) {
    if (&from == &to)
        return Refusal::SameStore;
    const ContainerDefinition* def = nullptr;
    for (const ContainerComponent* c : {&from, &to}) {
        if (const Refusal r = ReachAndDefinition(ctx, *c, a, def); r != Refusal::None)
            return r;
    }
    for (const ContainerComponent* c : {&from, &to}) {
        if (const Refusal r = ItemAccessState(*c); r != Refusal::None)
            return r;
    }
    std::vector<ItemStack> planned;
    return PlanMove(ctx, from.store, to.store, slot, count, planned);
}

// --- Mutating verbs -----------------------------------------------------------------------------

OpResult Open(const OpContext& ctx, std::uint64_t id, ContainerComponent& c, const Actor& a) {
    if (const Refusal r = CheckOpen(ctx, c, a); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Open, r);
    const ContainerDefinition& def = *ctx.definitions.Find(c.definition_id);
    EmitCue(ctx, id, EventKind::OpenStarted, Verb::Open, def.open_cue);
    if (def.open_settle_ticks == 0) {
        c.lid = LidState::Open;
        c.settle_remaining = 0;
        Bump(c);
        EmitCue(ctx, id, EventKind::OpenSettled, Verb::Open, def.open_cue);
    } else {
        c.lid = LidState::Opening;
        c.settle_remaining = static_cast<std::uint16_t>(def.open_settle_ticks);
        Bump(c);
    }
    return OpResult{};
}

OpResult Close(const OpContext& ctx, std::uint64_t id, ContainerComponent& c, const Actor& a) {
    if (const Refusal r = CheckClose(ctx, c, a); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Close, r);
    const ContainerDefinition& def = *ctx.definitions.Find(c.definition_id);
    EmitCue(ctx, id, EventKind::CloseStarted, Verb::Close, def.close_cue);
    if (def.close_settle_ticks == 0) {
        c.lid = LidState::Closed;
        c.settle_remaining = 0;
        Bump(c);
        EmitCue(ctx, id, EventKind::CloseSettled, Verb::Close, def.close_cue);
    } else {
        c.lid = LidState::Closing;
        c.settle_remaining = static_cast<std::uint16_t>(def.close_settle_ticks);
        Bump(c);
    }
    return OpResult{};
}

OpResult Lock(const OpContext& ctx,
              std::uint64_t id,
              ContainerComponent& c,
              const Actor& a,
              std::uint64_t code) {
    if (const Refusal r = CheckLock(ctx, c, a, code); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Lock, r);
    c.locked = true;
    c.lock_code = code;
    Bump(c);
    EmitCue(
        ctx, id, EventKind::Locked, Verb::Lock, ctx.definitions.Find(c.definition_id)->lock_cue);
    return OpResult{};
}

OpResult Unlock(const OpContext& ctx,
                std::uint64_t id,
                ContainerComponent& c,
                const Actor& a,
                std::uint64_t code) {
    if (const Refusal r = CheckUnlock(ctx, c, a, code); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Unlock, r);
    c.locked = false;
    c.lock_code = 0;
    Bump(c);
    EmitCue(ctx,
            id,
            EventKind::Unlocked,
            Verb::Unlock,
            ctx.definitions.Find(c.definition_id)->lock_cue);
    return OpResult{};
}

OpResult Take(const OpContext& ctx,
              std::uint64_t id,
              ContainerComponent& c,
              const Actor& a,
              std::uint32_t slot,
              std::uint32_t count) {
    if (const Refusal r = CheckTake(ctx, c, a, slot, count); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Take, r, slot, count);
    const auto seen = SettledForTake(ctx, c, slot);
    if (!seen)
        return Refused(ctx, id, c, Verb::Take, Refusal::NotSettled, slot, count);
    std::vector<ItemStack> planned;
    (void)PlanMove(ctx, *seen, *a.inventory, slot, count, planned);
    const std::string item_id = c.store.slots[slot].item_id;
    a.inventory->slots = std::move(planned);
    ItemStack& source = c.store.slots[slot];
    source.Remove(count);
    RestIfEmpty(ctx, c);
    Bump(c);
    EmitCue(ctx, id, EventKind::ItemTaken, Verb::Take, CueRef{"", kTakeCue}, slot, count, item_id);
    return OpResult{Refusal::None, count};
}

OpResult Put(const OpContext& ctx,
             std::uint64_t id,
             ContainerComponent& c,
             const Actor& a,
             std::uint32_t actor_slot,
             std::uint32_t count) {
    if (const Refusal r = CheckPut(ctx, c, a, actor_slot, count); r != Refusal::None)
        return Refused(ctx, id, c, Verb::Put, r, actor_slot, count);
    const std::string item_id = a.inventory->slots[actor_slot].item_id;
    const ItemState arrived = a.inventory->slots[actor_slot].state;
    std::vector<ItemStack> planned;
    (void)PlanMove(ctx, *a.inventory, c.store, actor_slot, count, planned);
    c.store.slots = std::move(planned);
    ItemStack& source = a.inventory->slots[actor_slot];
    source.Remove(count);
    StartCounting(ctx, c, arrived);
    Bump(c);
    EmitCue(
        ctx, id, EventKind::ItemPut, Verb::Put, CueRef{"", kPutCue}, actor_slot, count, item_id);
    return OpResult{Refusal::None, count};
}

OpResult Transfer(const OpContext& ctx,
                  std::uint64_t from_id,
                  ContainerComponent& from,
                  std::uint64_t to_id,
                  ContainerComponent& to,
                  const Actor& a,
                  std::uint32_t slot,
                  std::uint32_t count) {
    if (const Refusal r = CheckTransfer(ctx, from, to, a, slot, count); r != Refusal::None)
        return Refused(ctx, from_id, from, Verb::Transfer, r, slot, count);
    const auto seen = SettledForTake(ctx, from, slot);
    if (!seen)
        return Refused(ctx, from_id, from, Verb::Transfer, Refusal::NotSettled, slot, count);
    const std::string item_id = from.store.slots[slot].item_id;
    const ItemState arrived = seen->slots[slot].state;
    std::vector<ItemStack> planned;
    (void)PlanMove(ctx, *seen, to.store, slot, count, planned);
    to.store.slots = std::move(planned);
    ItemStack& source = from.store.slots[slot];
    source.Remove(count);
    RestIfEmpty(ctx, from);
    StartCounting(ctx, to, arrived);
    Bump(from);
    Bump(to);
    EmitCue(ctx,
            from_id,
            EventKind::ItemTaken,
            Verb::Transfer,
            CueRef{"", kTakeCue},
            slot,
            count,
            item_id);
    EmitCue(
        ctx, to_id, EventKind::ItemPut, Verb::Transfer, CueRef{"", kPutCue}, slot, count, item_id);
    return OpResult{Refusal::None, count};
}

void TickContainer(const OpContext& ctx, std::uint64_t id, ContainerComponent& c) {
    if (c.settle_remaining == 0)
        return;
    --c.settle_remaining;
    if (c.settle_remaining != 0)
        return;
    const ContainerDefinition* def = ctx.definitions.Find(c.definition_id);
    const CueRef none{};
    if (c.lid == LidState::Opening) {
        c.lid = LidState::Open;
        Bump(c);
        EmitCue(ctx, id, EventKind::OpenSettled, Verb::Open, def ? def->open_cue : none);
    } else if (c.lid == LidState::Closing) {
        c.lid = LidState::Closed;
        Bump(c);
        EmitCue(ctx, id, EventKind::CloseSettled, Verb::Close, def ? def->close_cue : none);
    }
}

void TickContainers(entt::registry& registry, const OpContext& ctx) {
    auto view =
        registry.view<ContainerComponent, Luminumbra::Components::SimulationIdentityComponent>();
    // The common case (no containers, or none mid-settle) allocates nothing.
    std::vector<std::pair<std::uint64_t, entt::entity>> pending;
    for (const auto entity : view) {
        if (view.get<ContainerComponent>(entity).settle_remaining != 0)
            pending.emplace_back(
                view.get<Luminumbra::Components::SimulationIdentityComponent>(entity).id, entity);
    }
    std::sort(pending.begin(), pending.end());
    for (const auto& [id, entity] : pending)
        TickContainer(ctx, id, view.get<ContainerComponent>(entity));
}

std::vector<ContextAction>
ListContextActions(const OpContext& ctx, const ContainerComponent& c, const Actor& a) {
    std::vector<ContextAction> actions;
    const bool open = c.lid == LidState::Open || c.lid == LidState::Opening;
    if (open)
        actions.push_back({Verb::Close, 0, 0, CheckClose(ctx, c, a)});
    else
        actions.push_back({Verb::Open, 0, 0, CheckOpen(ctx, c, a)});
    if (const auto* def = ctx.definitions.Find(c.definition_id); def && def->lockable) {
        if (c.locked)
            actions.push_back({Verb::Unlock, 0, 0, CheckUnlock(ctx, c, a, c.lock_code)});
        else
            actions.push_back({Verb::Lock, 0, 0, CheckLock(ctx, c, a, 1)});
    }
    for (std::uint32_t slot = 0; slot < c.store.slots.size(); ++slot) {
        const ItemStack& stack = c.store.slots[slot];
        if (!stack.empty())
            actions.push_back(
                {Verb::Take, slot, stack.count, CheckTake(ctx, c, a, slot, stack.count)});
    }
    if (a.inventory) {
        for (std::uint32_t slot = 0; slot < a.inventory->slots.size(); ++slot) {
            const ItemStack& stack = a.inventory->slots[slot];
            if (!stack.empty())
                actions.push_back(
                    {Verb::Put, slot, stack.count, CheckPut(ctx, c, a, slot, stack.count)});
        }
    }
    return actions;
}

} // namespace Luminumbra::Containers
