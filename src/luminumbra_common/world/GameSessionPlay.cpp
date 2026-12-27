#include "../game/ItemCatalogue.h"
#include "../game/ItemContainers.h"
#include "../game/SessionWorld.h"
#include "../game/ThrownItems.h"
#include "BodyNeeds.h"
#include "BodyPacks.h"
#include "GameSession.h"
#include "Hearths.h"
#include "LivingDanger.h"
#include "LooseProps.h"
#include "SessionAction.h"
#include "WorldContainers.h"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace Luminumbra::world {

bool GameSession::ValidItemAt(const GroundObject& object,
                              const luminumbra::game::ItemCatalogue* items,
                              std::uint64_t tick) {
    const auto* item = items ? items->FindByType(object.type) : nullptr;
    // Engine objects without a catalogue entry have no game-specific traits.
    // Serialized state is game-specific: nothing without a catalogue entry may carry it.
    return GroundObjectStore::valid(object) && object.spawn_tick <= tick &&
           (item ? item->Accepts(object.state, object.despawn_after) : !object.state.Serialized());
}

bool GameSession::AdmitItemRecords(std::span<const ComponentBlock> blocks,
                                   std::span<const body::HeldContinuation> custody,
                                   const GroundObjectStore& ground,
                                   std::span<const Containers::ContainerRecord> containers,
                                   const luminumbra::game::ItemCatalogue* items,
                                   std::uint64_t tick,
                                   std::uint64_t next_id,
                                   std::set<std::uint64_t>& identities,
                                   std::string& error,
                                   const SessionPlayers* players) {
    for (const auto& [id, object] : ground.objects()) {
        if (!ValidItemAt(object, items, tick)) {
            error = "Invalid ground item for the saved clock or catalogue.";
            return false;
        }
        // Every owner below claims its serials in this same set, so one tool or cell can sit in
        // exactly one place of the whole world.
        if (!Containers::ClaimSerials(object.state, next_id, tick, identities)) {
            error = "A ground item shares a serial with another item or entity.";
            return false;
        }
    }
    const auto admit = [&](const GroundObject& item) {
        return item.id < next_id && ValidItemAt(item, items, tick) &&
               identities.insert(item.id).second &&
               Containers::ClaimSerials(item.state, next_id, tick, identities);
    };
    if (players && !players->actions().CheckItems(admit)) {
        error = "Invalid or duplicate visitor item.";
        return false;
    }
    for (const auto& held : custody) {
        if (held.retained && !admit(*held.retained)) {
            error = "Invalid or duplicate held item.";
            return false;
        }
    }
    for (const auto& block : blocks) {
        if (block.id == BodyPacks::kComponent) {
            const auto* traits = items ? &items->ContainerTraits() : nullptr;
            for (const auto& record : block.records) {
                if (!BodyPacks::Admit(record, traits, tick, error, next_id, &identities)) {
                    return false;
                }
            }
        } else if (block.id == ThrownItems::kComponent) {
            for (const auto& record : block.records) {
                ThrownItem thrown;
                if (!ThrownItems::Decode(record, thrown) || !admit(thrown.item)) {
                    error = "Invalid or duplicate item in flight.";
                    return false;
                }
            }
        }
    }
    for (const auto& container : containers) {
        // An anchor can only name a moment that has already happened.
        const auto rules = items ? items->Containers() : nullptr;
        if (container.state.charge_since_tick > tick ||
            (container.state.charge_since_tick != 0 &&
             !(rules && rules->chargers.contains(container.state.definition_id))) ||
            !Containers::ClaimSerials(container.state.store, next_id, tick, identities)) {
            error =
                "A container holds a serial that another owner has, or an impossible charge time.";
            return false;
        }
    }
    return true;
}

bool GameSession::OwnedSerialsUnique() const {
    // The same combined scan that admits a world: one serial in two places is one item copied.
    if (m_sessionPlayers) {
        return m_sessionPlayers->actions().ItemsFit(*this);
    }
    return SessionActions{}.ItemsFit(*this);
}

std::string GameSession::CarriedItems() const {
    std::string bytes;
    std::vector<const body::HeldContinuation*> hands;
    for (const auto& held : m_bodyCustody) {
        if (held.retained) {
            hands.push_back(&held);
        }
    }
    std::ranges::sort(hands, [](const auto* left, const auto* right) {
        return body::CompareKeys(left->object.parent, right->object.parent) < 0;
    });
    for (const auto* held : hands) {
        const auto& owner = held->object.parent;
        bytes.push_back('H');
        SessionBytes::Put(bytes, static_cast<std::uint8_t>(owner.kind));
        SessionBytes::Put(bytes, owner.id);
        SessionBytes::Put(bytes, owner.generation);
        SessionBytes::PutItem(bytes, *held->retained);
    }
    if (m_sessionPlayers) {
        m_sessionPlayers->actions().AppendItems(bytes);
    }
    return bytes;
}

struct GameSession::PlayModules {
    Hearths hearths;
    LivingDanger danger;
    BodyNeedsModule needs{hearths, danger};
    ThrownItems thrown;
    LooseProps props;
    BodyPacks packs;
    WorldContainers containers;
};

bool GameSession::RegisterPlayModules(std::string& error) {
    return RegisterPlayModules(error, nullptr);
}

bool GameSession::RegisterPlayModules(std::string& error, World::PropKinds prop_kinds) {
    if (m_playModules) {
        error = "The play modules are already registered";
        return false;
    }
    // Kept after a refusal: a part that joined still refers to it.
    m_playModules = std::make_shared<PlayModules>();
    m_playModules->props.SetKinds(std::move(prop_kinds));
    return m_playModules->hearths.Register(*this, error) &&
           m_playModules->danger.Register(*this, error) &&
           m_playModules->needs.Register(*this, error) &&
           m_playModules->thrown.Register(*this, error) &&
           m_playModules->props.Register(*this, error) &&
           m_playModules->packs.Register(*this, error) &&
           m_playModules->containers.Register(*this, error);
}

bool GameSession::IsPlayContent(std::string_view package) {
    return package == BodyPacks::kModule || package == LooseProps::kModule ||
           package == WorldContainers::kModule;
}

void GameSession::SetItems(std::shared_ptr<const luminumbra::game::ItemCatalogue> items) {
    m_items = std::move(items);
    if (m_items && m_items->Containers())
        SetContainerTables(m_items->Containers()->tables);
}

const Luminumbra::Containers::ItemTraitsTable* GameSession::ItemContainerTraits() const {
    return m_items ? &m_items->ContainerTraits() : nullptr;
}

std::optional<Luminumbra::Containers::ItemTraitsTable>
GameSession::InstalledItemContainerTraits(const std::filesystem::path& root, std::string& error) {
    if (const auto items = luminumbra::game::ItemCatalogue::Installed(root, error))
        return items->ContainerTraits();
    return std::nullopt;
}

WorldContainers* GameSession::PlacedContainers() const {
    return m_playModules ? &m_playModules->containers : nullptr;
}

BodyPacks* GameSession::Packs() const {
    return m_playModules ? &m_playModules->packs : nullptr;
}

ThrownItems* GameSession::Thrown() const {
    return m_playModules ? &m_playModules->thrown : nullptr;
}

const BodyNeedsModule* GameSession::Needs() const {
    return m_playModules ? &m_playModules->needs : nullptr;
}

SessionActionResult GameSession::MayEat(const body::BodyKey& owner,
                                        std::uint32_t type,
                                        Containers::ItemState state,
                                        std::optional<std::uint64_t> at) const {
    using Result = SessionActionResult;
    const auto* items = Items();
    const auto* item = items ? items->FindByType(type) : nullptr;
    const auto tick = at.value_or(GetSimulationTickCount());
    if (state.made_tick > tick || !state.Valid() || (item && !item->Accepts(state, 0))) {
        return Result::Unavailable;
    }
    if (item && item->Spoiled(state, tick)) {
        return Result::Spoiled;
    }
    if (!item || item->food_milli == 0) {
        return Result::NotFood;
    }
    const auto* person = m_playModules ? m_playModules->needs.Find(owner.id) : nullptr;
    if (!person || std::ranges::find(m_meals, owner) != m_meals.end()) {
        return Result::Unavailable;
    }
    return BodyNeedsRules::Hungry(person->needs) ? Result::Done : Result::NotHungry;
}

SessionActionResult GameSession::EatItem(const body::BodyKey& owner,
                                         std::uint32_t type,
                                         Containers::ItemState state,
                                         std::optional<std::uint64_t> tick) {
    const auto may = MayEat(owner, type, state, tick);
    if (may != SessionActionResult::Done) {
        return may;
    }
    const auto food = Items()->FindByType(type)->food_milli * (kFullNeed / 1000);
    if (!m_playModules->needs.Eat(owner.id, food)) {
        return SessionActionResult::Unavailable;
    }
    m_meals.push_back(owner);
    return SessionActionResult::Done;
}

SessionActionResult GameSession::EatHeldItem(const body::BodyKey& owner,
                                             std::optional<std::uint64_t> tick) {
    using Result = SessionActionResult;
    const auto* held = HeldItemOf(owner);
    if (!held) {
        return Result::NothingHeld;
    }
    const auto may = MayEat(owner, held->type, held->state, tick);
    if (may != Result::Done) {
        return may;
    }
    // Reserve the meal at the request tick. The hand clears only if feeding succeeds.
    const auto food = Items()->FindByType(held->type)->food_milli * (kFullNeed / 1000);
    if (!TransferHeldItem(owner, [this, owner, food](const GroundObject&) {
            return m_playModules->needs.Eat(owner.id, food);
        })) {
        return Result::Unavailable;
    }
    m_meals.push_back(owner);
    return Result::Done;
}

LooseProps* GameSession::Props() const {
    return m_playModules ? &m_playModules->props : nullptr;
}

std::span<const Hearth> GameSession::PlacedHearths() const {
    return m_playModules ? std::span<const Hearth>(m_playModules->hearths.All())
                         : std::span<const Hearth>();
}

bool GameSession::PlaceLitHearth(const glm::vec3& position,
                                 std::uint32_t sky_open_milli,
                                 std::size_t logs,
                                 std::string& error) {
    if (!m_playModules || !m_worldSystem) {
        error = "No world with hearths is open";
        return false;
    }
    auto& hearths = m_playModules->hearths;
    const auto placed = hearths.Place(position, sky_open_milli, logs);
    if (!placed.ok()) {
        error = "The hearth cannot be placed there";
        return false;
    }
    // Ends when the bed is full or the pile is empty.
    while (hearths.Add(placed.id).ok()) {}
    if (hearths.Light(placed.id).ok())
        return true;
    error = "The hearth does not light";
    (void)hearths.Remove(placed.id);
    return false;
}

} // namespace Luminumbra::world
