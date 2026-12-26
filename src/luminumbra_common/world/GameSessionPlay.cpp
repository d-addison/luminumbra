#include "../core/Log.h"
#include "../game/ItemCatalogue.h"
#include "../game/ItemContainers.h"
#include "../game/ThrownItems.h"
#include "BodyHealth.h"
#include "BodyNeeds.h"
#include "BodyPacks.h"
#include "GameSession.h"
#include "Hearths.h"
#include "HunterAttacks.h"
#include "LivingDanger.h"
#include "LooseProps.h"
#include "SessionAction.h"
#include "WorldContainers.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>

namespace Luminumbra::world {

struct GameSession::PlayModules {
    Hearths hearths;
    LivingDanger danger;
    BodyNeedsModule needs{hearths, danger};
    BodyHealthModule health{hearths, needs};
    HunterAttacks hunters{hearths, health};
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
           m_playModules->health.Register(*this, error) &&
           m_playModules->hunters.Register(*this, error) &&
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

BodyHealthModule* GameSession::Health() const {
    return m_playModules ? &m_playModules->health : nullptr;
}

HunterAttacks* GameSession::Hunters() const {
    return m_playModules ? &m_playModules->hunters : nullptr;
}

SessionActionResult GameSession::MayEat(const body::BodyKey& owner, std::uint32_t type) const {
    using Result = SessionActionResult;
    const auto* items = Items();
    const auto* item = items ? items->FindByType(type) : nullptr;
    if (!item || item->food_milli == 0)
        return Result::NotFood;
    const auto* person = m_playModules ? m_playModules->needs.Find(owner.id) : nullptr;
    if (!person)
        return Result::Unavailable;
    return BodyNeedsRules::Hungry(person->needs) ? Result::Done : Result::NotHungry;
}

SessionActionResult GameSession::EatItem(const body::BodyKey& owner, std::uint32_t type) {
    const auto may = MayEat(owner, type);
    if (may != SessionActionResult::Done)
        return may;
    const std::uint32_t food = Items()->FindByType(type)->food_milli * (kFullNeed / 1000);
    return m_playModules->needs.Eat(owner.id, food) ? SessionActionResult::Done
                                                    : SessionActionResult::Unavailable;
}

SessionActionResult GameSession::EatHeldItem(const body::BodyKey& owner) {
    using Result = SessionActionResult;
    const auto held = std::ranges::find_if(
        m_bodyCustody, [&](const auto& item) { return item.object.parent == owner; });
    if (held == m_bodyCustody.end())
        return Result::NothingHeld;
    const auto& retained = held->retained;
    if (!retained)
        return Result::NothingHeld;
    const auto may = MayEat(owner, retained->type);
    if (may != Result::Done)
        return may;
    const bool spent = SpendHeldItem(owner, [this, owner](const GroundObject& item) {
        if (EatItem(owner, item.type) != Result::Done)
            LUMINUMBRA_CORE_WARN("Body {} could not eat item {}.", owner.id, item.id);
    });
    return spent ? Result::Done : Result::Unavailable;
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
