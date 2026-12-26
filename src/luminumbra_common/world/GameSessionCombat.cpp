// What hands and strikes do to the world after a published body step. The step
// itself only reports. Items leave and enter the ground here, and creatures react.
#include "GameSession.h"

#include "../ai/CreatureWounds.h"
#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../core/Log.h"
#include "../game/BipedRoster.h"
#include "../game/ThrownHits.h"
#include "../game/ThrownItems.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "LooseProps.h"
#include "PlayerAvatar.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
namespace Comp = Luminumbra::Components;

constexpr double kCreatureRangeM = 4.0;
constexpr double kPropRangeM = 4.0;
// A thrown item flies less than two metres in a tick, and the largest animal is ten sizes big.
constexpr double kThrownRangeM = 12.0;
// The owner may change this rule. It holds for every world.
constexpr bool kThrownItemsHurtAnimals = true;
constexpr double kCreatureHeightMm = 900.0;
constexpr double kCreatureRadiusMm = 350.0;
constexpr double kCreatureMassG = 40000.0;

// Persistent creatures have a stable number. The others exist only in this
// session, so their handle is enough.
std::uint64_t CreatureId(const entt::registry& registry, entt::entity entity) {
    if (const auto* identity = registry.try_get<Comp::SimulationIdentityComponent>(entity))
        return identity->id;
    return (std::uint64_t{1} << 40) | entt::to_integral(entity);
}

std::int64_t Millimetres(double metres) {
    return std::llround(metres * 1000.0);
}

glm::dvec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return glm::dvec3(mm[0], mm[1], mm[2]) / 1000.0;
}

// Where a prop goes that a body lets go of: well ahead of the eyes, or to its feet.
glm::dvec3
PropAim(const body::BodyState& state, bool thrown, const Systems::SHIELD_WorldSystem* terrain) {
    const auto unit = [](std::int64_t q30) {
        return static_cast<double>(q30) / static_cast<double>(body::kQ30One);
    };
    constexpr double kEyeM = 1.6, kThrowM = 6.0, kSetDownM = 1.2;
    const auto yaw = body::RotationOf(state.yaw);
    const auto pitch = body::RotationOf(state.pitch);
    const double level = thrown ? kThrowM * unit(pitch.c) : kSetDownM;
    auto aim = Metres(state.position_mm);
    aim.x += level * unit(yaw.s);
    aim.z += level * unit(yaw.c);
    if (thrown)
        aim.y += kEyeM + kThrowM * unit(pitch.s);
    if (terrain) {
        const double ground =
            terrain->GetTerrainHeightAt(static_cast<float>(aim.x), static_cast<float>(aim.z));
        aim.y = thrown ? std::max(aim.y, ground) : ground;
    }
    return aim;
}
} // namespace

std::vector<luminumbra::game::CombatTarget> GameSession::CombatTargets() const {
    std::vector<Vec3> around;
    for (const auto& participant : m_bodyParticipants) {
        const auto motion = participant.biped && participant.biped->arms
                                ? BodyParticipantMotion(participant.key)
                                : std::nullopt;
        if (motion)
            around.push_back(motion->position);
    }
    return CreaturesNear(around, kCreatureRangeM);
}

std::vector<luminumbra::game::CombatTarget> GameSession::CreaturesNear(std::span<const Vec3> around,
                                                                       double range_m) const {
    std::vector<luminumbra::game::CombatTarget> out;
    if (around.empty())
        return out;
    const auto view = m_registry.view<Comp::CreatureComponent, Comp::TransformComponent>();
    for (const auto entity : view) {
        const auto& at = view.get<Comp::TransformComponent>(entity).position;
        if (view.get<Comp::CreatureComponent>(entity).eaten ||
            std::ranges::none_of(around, [&](const Vec3& body) {
                return std::abs(static_cast<double>(at.x) - body.x) < range_m &&
                       std::abs(static_cast<double>(at.y) - body.y) < range_m &&
                       std::abs(static_cast<double>(at.z) - body.z) < range_m;
            }))
            continue;
        double scale = 1.0;
        if (const auto* genome = m_registry.try_get<Comp::CreatureGenomeComponent>(entity))
            scale = std::clamp(static_cast<double>(genome->size_scale), 0.1, 10.0);
        luminumbra::game::CombatTarget target;
        target.id = CreatureId(m_registry, entity);
        target.feet_mm = {Millimetres(at.x), Millimetres(at.y), Millimetres(at.z)};
        target.height_mm = static_cast<std::int32_t>(std::lround(kCreatureHeightMm * scale));
        target.radius_mm = static_cast<std::int32_t>(std::lround(kCreatureRadiusMm * scale));
        target.mass_g = static_cast<std::uint32_t>(std::lround(kCreatureMassG * scale));
        out.push_back(target);
    }
    std::ranges::sort(out, {}, &luminumbra::game::CombatTarget::id);
    return out;
}

luminumbra::game::CombatProps GameSession::PropsForCombat() const {
    luminumbra::game::CombatProps out;
    const auto* const props = Props();
    if (!props)
        return out;
    std::map<std::uint64_t, luminumbra::game::CombatProp> around;
    for (const auto& participant : m_bodyParticipants) {
        const auto* entry = m_bodyRoster.Find(participant.key);
        if (!entry || !participant.biped || !participant.biped->arms)
            continue;
        if (props->HeldBy(participant.key.id))
            out.carriers.push_back(participant.key.id);
        for (const auto& box :
             props->Boxes(Metres(entry->ledger.state().position_mm), kPropRangeM)) {
            const auto& solid = box.solid;
            luminumbra::game::CombatProp target;
            target.id = box.id;
            target.center_mm = {Millimetres(solid.center.x),
                                Millimetres(solid.center.y),
                                Millimetres(solid.center.z)};
            const auto half = [](float metres) {
                return std::max<std::int64_t>(Millimetres(metres), 1);
            };
            target.half_mm = {
                half(solid.half_extents.x), half(solid.half_extents.y), half(solid.half_extents.z)};
            target.yaw = body::RadiansToYaw(solid.yaw);
            target.mass_g = static_cast<std::uint32_t>(Millimetres(box.kilograms));
            around.emplace(box.id, target);
        }
    }
    for (const auto& [id, target] : around)
        out.targets.push_back(target);
    return out;
}

luminumbra::game::CombatWorld
GameSession::CombatScene(const std::vector<luminumbra::game::CombatTarget>& creatures,
                         const luminumbra::game::CombatProps& props) const {
    luminumbra::game::CombatWorld world;
    // A world without active regions could not give the item back.
    if (m_activeRegionsEnabled)
        world.ground = [this](std::uint64_t id) -> std::optional<GroundObject> {
            const auto* found = m_groundObjects.find(id);
            return found ? std::optional(*found) : std::nullopt;
        };
    world.creatures = creatures;
    world.props = props.targets;
    world.carriers = props.carriers;
    world.spenders = m_handSpends;
    world.gifts = m_handGifts;
    world.strikes = m_strikes;
    return world;
}

void GameSession::PutDown(GroundObject object, const body::SweepPose& at) {
    object.x_mm = at.position_mm[0];
    object.y_mm = at.position_mm[1];
    object.z_mm = at.position_mm[2];
    if (!ReturnGroundObject(object))
        LUMINUMBRA_CORE_WARN("The dropped item {} found no place in the world.", object.id);
}

bool GameSession::Release(GroundObject object,
                          const body::CustodyEvent& event,
                          const body::BodyKey& owner) {
    auto* const thrown = Thrown();
    if (event.thrown && thrown) {
        object.x_mm = event.destination.position_mm[0];
        object.y_mm = event.destination.position_mm[1];
        object.z_mm = event.destination.position_mm[2];
        if (thrown->Launch(owner.id, object, event.velocity_mm_s))
            return true;
    }
    // Too many items are in the air. This one falls where it was let go.
    PutDown(object, event.destination);
    return false;
}

void GameSession::ApplyToProps(const luminumbra::game::CombatReport& report) {
    auto* const props = Props();
    if (!props)
        return;
    const auto hand = [&](const body::BodyKey& owner) -> std::optional<PropWalker> {
        const auto* entry = m_bodyRoster.Find(owner);
        if (!entry)
            return std::nullopt;
        return PropWalker{.body = owner.id, .feet = Metres(entry->ledger.state().position_mm)};
    };
    for (const auto& release : report.prop_releases)
        if (const auto walker = hand(release.owner))
            (void)props->Release(*walker,
                                 PropAim(m_bodyRoster.Find(release.owner)->ledger.state(),
                                         release.thrown,
                                         m_worldSystem.get()));
    for (const auto& impact : report.impacts) {
        const auto& target = impact.id.target;
        const auto prop =
            target.kind == body::BodyKind::Other ? props->Find(target.id) : std::nullopt;
        const auto walker = hand(impact.id.action.key);
        if (prop && walker)
            (void)props->Strike(*walker, props->CenterOf(*prop));
    }
}

bool GameSession::SpendHeldItem(const body::BodyKey& owner, SpentItem then) {
    const auto item = std::ranges::find_if(
        m_bodyCustody, [&](const auto& held) { return held.object.parent == owner; });
    if (item == m_bodyCustody.end() || !item->retained ||
        std::ranges::find(m_handSpends, owner, &luminumbra::game::CombatSpend::owner) !=
            m_handSpends.end())
        return false;
    m_handSpends.push_back({owner, item->object.key});
    m_handSpendFollowUps.push_back(std::move(then));
    return true;
}

bool GameSession::StrikeAvatar(const luminumbra::game::CreatureStrike& strike) {
    const auto* participant = FindBodyParticipant(strike.target);
    const bool known = std::ranges::any_of(m_strikes, [&](const auto& other) {
        return other.creature == strike.creature && other.target == strike.target;
    });
    if (known || strike.creature == 0 || strike.mass_g == 0 || strike.closing_mm_s <= 0 ||
        strike.target.kind != body::BodyKind::Avatar || !participant || !participant->biped ||
        !participant->biped->arms || participant->condition.down)
        return false;
    m_strikes.push_back(strike);
    return true;
}

bool GameSession::GiveGroundItem(const body::BodyKey& owner, std::uint64_t object) {
    if (!m_groundObjects.find(object) || HeldItemOf(owner) ||
        std::ranges::find(m_handGifts, owner, &luminumbra::game::CombatGift::owner) !=
            m_handGifts.end())
        return false;
    m_handGifts.push_back({owner, object});
    return true;
}

const GroundObject* GameSession::HeldItemOf(const body::BodyKey& owner) const {
    const auto item = std::ranges::find_if(
        m_bodyCustody, [&](const auto& held) { return held.object.parent == owner; });
    if (item == m_bodyCustody.end())
        return nullptr;
    const auto& retained = item->retained;
    return retained ? &*retained : nullptr;
}

void GameSession::ApplySpent(std::uint64_t tick) {
    for (auto& spent : m_bodyCombat.spent) {
        const auto item = std::ranges::find_if(
            m_bodyCustody, [&](const auto& held) { return held.object.key == spent.object; });
        if (item == m_bodyCustody.end()) {
            LUMINUMBRA_CORE_ERROR("The spent item {} of body {} was in no hand at tick {}.",
                                  spent.object.id,
                                  spent.owner.id,
                                  tick);
            continue;
        }
        spent.item = item->retained;
        m_bodyCustody.erase(item);
        const auto request =
            std::ranges::find(m_handSpends, spent.owner, &luminumbra::game::CombatSpend::owner);
        const auto& then =
            m_handSpendFollowUps[static_cast<std::size_t>(request - m_handSpends.begin())];
        if (then && spent.item)
            then(*spent.item);
    }
    if (!m_bodyCombat.spent.empty())
        m_combatLog.back().report.spent = m_bodyCombat.spent;
}

void GameSession::LogCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick) {
    constexpr std::size_t kLoggedReports = 64;
    if (m_combatLog.size() == kLoggedReports)
        m_combatLog.erase(m_combatLog.begin());
    m_combatLog.push_back({++m_combatSerial, tick, report});
}

void GameSession::ApplyCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick) {
    m_bodyCombat = report;
    if (!report.taken.empty() || !report.custody.transfers.empty() || !report.impacts.empty() ||
        !report.prop_releases.empty() || !report.spent.empty()) {
        LogCombat(report, tick);
    }
    for (const auto& take : report.taken) {
        const auto* participant = FindBodyParticipant(take.owner);
        const auto object = TakeGroundObject(take.object);
        const auto* biped = participant && participant->biped ? &*participant->biped : nullptr;
        if (!biped || !biped->arms || !object) {
            LUMINUMBRA_CORE_ERROR("The item {} left the world before it was taken.", take.object);
            continue;
        }
        m_bodyCustody.push_back(
            {luminumbra::game::HeldItem(*biped->arms, *object, take.owner), object});
    }
    const auto held = [&](const body::BodyKey& key) {
        return std::ranges::find_if(m_bodyCustody,
                                    [&](const auto& item) { return item.object.key == key; });
    };
    for (const auto& carry : report.carried) {
        if (const auto item = held(carry.object); item != m_bodyCustody.end()) {
            item->object.pose = carry.pose;
            item->object.velocity_mm_s = carry.velocity_mm_s;
        }
    }
    for (std::size_t i = 0; i < report.custody.transfers.size(); ++i) {
        const auto& event = report.custody.transfers[i];
        const auto item = held(event.object);
        if (item == m_bodyCustody.end())
            continue;
        const auto object = item->retained;
        const auto owner = item->object.parent;
        m_bodyCustody.erase(item);
        // What fell at the hand was no throw to those who watch and listen.
        if (object && !Release(*object, event, owner) && event.thrown)
            m_combatLog.back().report.custody.transfers[i].thrown = false;
    }
    ApplySpent(tick);
    // Records are saved in the order of their items, not in the order of pick-up.
    std::ranges::sort(m_bodyCustody, [](const auto& a, const auto& b) {
        return body::CompareKeys(a.object.key, b.object.key) < 0;
    });
    ApplyToProps(report);
    for (const auto& impact : report.impacts) {
        const auto& target = impact.id.target;
        if (target.kind != body::BodyKind::Creature)
            continue;
        const auto* const attacker = m_bodyRoster.Find(impact.id.action.key);
        HurtCreatureTarget(target.id,
                           impact,
                           attacker ? attacker->ledger.state().position_mm
                                    : impact.contact.hit.point_mm);
    }
}

void GameSession::HurtCreatureTarget(std::uint64_t id,
                                     const body::BodyImpact& impact,
                                     const std::array<std::int64_t, 3>& from_mm) {
    const auto view = m_registry.view<Comp::CreatureComponent>();
    const auto entity = std::ranges::find_if(
        view, [&](const auto candidate) { return CreatureId(m_registry, candidate) == id; });
    if (entity == view.end())
        return;
    const auto body = std::ranges::find(m_bodyParticipants, *entity, &BodyParticipant::entity);
    if (body != m_bodyParticipants.end())
        (void)QueueBodyImpulse(body->key, impact.impulse_mm_s, impact.tick);
    const auto from = Metres(from_mm);
    (void)luminumbra::ai::HurtCreature(m_registry,
                                       *entity,
                                       impact.damage,
                                       {static_cast<float>(from.x), static_cast<float>(from.z)},
                                       impact.tick,
                                       m_speciesTable.get());
}

bool GameSession::ThrowAtCreatures(const ThrownItem& thrown,
                                   std::array<std::int64_t, 3>& to_mm,
                                   std::int64_t radius_mm,
                                   std::uint64_t tick) {
    if constexpr (!kThrownItemsHurtAnimals)
        return false;
    const std::array around{Vec3(Metres(to_mm))};
    const auto struck =
        luminumbra::game::FirstStruck(CreaturesNear(around, kThrownRangeM),
                                      {thrown.item.x_mm, thrown.item.y_mm, thrown.item.z_mm},
                                      to_mm,
                                      radius_mm);
    if (!struck)
        return false;
    body::BodyImpact impact;
    if (!luminumbra::game::ThrownImpact(*struck, thrown.velocity_mm_s, impact))
        return false;
    impact.tick = tick;
    impact.id.action.key = World::SessionBodyKey(thrown.player);
    const auto* const thrower = m_bodyRoster.Find(impact.id.action.key);
    to_mm = struck->at_mm;
    HurtCreatureTarget(
        struck->target.id, impact, thrower ? thrower->ledger.state().position_mm : struck->at_mm);
    // For eyes and ears, like a hit by hand.
    luminumbra::game::CombatReport report;
    report.carried.push_back(
        {impact.id.action.key, luminumbra::game::GroundItemKey(thrown.item.id), {}, {}});
    report.impacts.push_back(impact);
    LogCombat(report, tick);
    return true;
}

void GameSession::DropHeldItems(const body::BodyKey& owner) {
    std::vector<body::HeldContinuation> dropped;
    std::erase_if(m_bodyCustody, [&](const auto& item) {
        if (item.object.parent != owner)
            return false;
        dropped.push_back(item);
        return true;
    });
    for (const auto& item : dropped)
        if (item.retained)
            PutDown(*item.retained, item.object.pose);
}

GroundObjectStore GameSession::GroundObjectsToSave() const {
    GroundObjectStore store = m_groundObjects;
    // A full owner record holds the hands itself. Other saves remember only where
    // the player stood, so the item waits there with a mark.
    if (m_continuationOptions.body_plan)
        return store;
    for (const auto& item : m_bodyCustody) {
        if (!item.retained)
            continue;
        auto object = *item.retained;
        const auto* entry = m_bodyRoster.Find(item.object.parent);
        const auto& at = entry ? entry->ledger.state().position_mm : item.object.pose.position_mm;
        object.x_mm = at[0];
        object.y_mm = at[1];
        object.z_mm = at[2];
        object.flags = GroundObject::kHeld;
        if (!store.insert(object))
            LUMINUMBRA_CORE_WARN("The held item {} could not be saved.", object.id);
    }
    return store;
}

bool GameSession::RestoreHeldItem(const luminumbra::game::BipedPolicy& policy,
                                  body::BodyState& state) {
    if (m_continuationOptions.body_plan || !policy.arms)
        return false;
    const auto& arms = *policy.arms;
    const auto& objects = m_groundObjects.objects();
    const auto marked = std::ranges::find_if(
        objects, [](const auto& entry) { return (entry.second.flags & GroundObject::kHeld) != 0; });
    if (marked == objects.end())
        return false;
    body::HandState hands;
    if (!body::BodyHands::Read(*policy.profile, state, hands) || hands.object.valid())
        return false;
    hands = {};
    hands.object = luminumbra::game::GroundItemKey(marked->first);
    hands.grab = body::kHeldBeforeFirstPress;
    auto next = state;
    if (!body::BodyHands::Write(*policy.profile, hands, next))
        return false;
    const auto object = TakeGroundObject(marked->first);
    if (!object)
        return false;
    state = std::move(next);
    auto kept = *object;
    kept.flags = 0;
    m_bodyCustody.push_back({luminumbra::game::HeldItem(arms, kept, state.key), kept});
    return true;
}

} // namespace Luminumbra::world
