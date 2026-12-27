// What hands and strikes do to the world after a published body step. The step
// itself only reports. Items leave and enter the ground here, and creatures react.
#include "GameSession.h"

#include "../components/AlarmComponents.h"
#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../core/Log.h"
#include "../game/BipedRoster.h"
#include "../game/SessionWorld.h"
#include "../game/ThrownItems.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "LooseProps.h"
#include "WorldContainers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
namespace Comp = Luminumbra::Components;

constexpr double kCreatureRangeM = 4.0;
constexpr double kPropRangeM = 4.0;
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
    std::vector<luminumbra::game::CombatTarget> out;
    std::vector<Vec3> around;
    for (const auto& participant : m_bodyParticipants) {
        const auto motion = participant.biped && participant.biped->arms
                                ? BodyParticipantMotion(participant.key)
                                : std::nullopt;
        if (motion)
            around.push_back(motion->position);
    }
    if (around.empty())
        return out;
    const auto view = m_registry.view<Comp::CreatureComponent, Comp::TransformComponent>();
    for (const auto entity : view) {
        const auto& at = view.get<Comp::TransformComponent>(entity).position;
        if (view.get<Comp::CreatureComponent>(entity).eaten ||
            std::ranges::none_of(around, [&](const Vec3& body) {
                return std::abs(static_cast<double>(at.x) - body.x) < kCreatureRangeM &&
                       std::abs(static_cast<double>(at.y) - body.y) < kCreatureRangeM &&
                       std::abs(static_cast<double>(at.z) - body.z) < kCreatureRangeM;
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

const std::deque<GroundObject>& GameSession::WaitingDrops() const {
    static const std::deque<GroundObject> empty;
    return m_sessionPlayers ? m_sessionPlayers->actions().WaitingDrops() : empty;
}

std::size_t GameSession::GroundPickupRoom() const {
    return m_sessionPlayers ? m_sessionPlayers->actions().AcquisitionRoom(*this)
                            : (std::numeric_limits<std::size_t>::max)();
}

luminumbra::game::CombatWorld
GameSession::CombatScene(const std::vector<luminumbra::game::CombatTarget>& creatures,
                         const luminumbra::game::CombatProps& props) const {
    luminumbra::game::CombatWorld world;
    // A world without active regions could not give the item back.
    if (m_activeRegionsEnabled) {
        world.take_limit = GroundPickupRoom();
        world.waiting = &WaitingDrops();
        world.ground = [this](std::uint64_t id) -> std::optional<GroundObject> {
            const auto* found = m_groundObjects.find(id);
            return found ? std::optional(*found) : std::nullopt;
        };
    }
    world.creatures = creatures;
    world.props = props.targets;
    world.carriers = props.carriers;
    world.spenders = m_handSpends;
    world.gifts = m_handGifts;
    return world;
}

bool GameSession::HandsSettled() const {
    const auto* boxes = PlacedContainers();
    return m_handSpends.empty() && m_handSpendFollowUps.empty() && m_handGifts.empty() &&
           m_meals.empty() && (!boxes || !boxes->HasReservations());
}

void GameSession::CancelHandRequests(const body::BodyKey& owner) {
    std::erase(m_meals, owner);
    std::erase_if(m_handGifts, [&](const auto& gift) { return gift.owner == owner; });
    const auto spend =
        std::ranges::find(m_handSpends, owner, &luminumbra::game::CombatSpend::owner);
    if (spend != m_handSpends.end()) {
        const auto offset = spend - m_handSpends.begin();
        m_handSpendFollowUps.erase(m_handSpendFollowUps.begin() + offset);
        m_handSpends.erase(spend);
    }
    if (auto* boxes = PlacedContainers()) {
        boxes->CancelReservation(owner);
    }
}

void GameSession::ClearHandRequests() {
    m_handSpends.clear();
    m_handSpendFollowUps.clear();
    m_handGifts.clear();
    m_meals.clear();
    if (auto* boxes = PlacedContainers()) {
        boxes->ClearReservations();
    }
}

bool GameSession::Release(GroundObject object, body::CustodyEvent& event) {
    object.x_mm = event.destination.position_mm[0];
    object.y_mm = event.destination.position_mm[1];
    object.z_mm = event.destination.position_mm[2];
    auto* const thrown = Thrown();
    if (event.thrown && thrown && thrown->Launch(event.owner.id, object, event.velocity_mm_s)) {
        return true;
    }
    event.thrown = false;
    return ReturnGroundObject(object);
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
    return TransferHeldItem(owner, [then = std::move(then)](const GroundObject& item) {
        if (then) {
            then(item);
        }
        return true;
    });
}

bool GameSession::TransferHeldItem(const body::BodyKey& owner, ItemDestination accept) {
    const auto item = std::ranges::find_if(
        m_bodyCustody, [&](const auto& held) { return held.object.parent == owner; });
    if (!accept || item == m_bodyCustody.end() || !item->retained ||
        std::ranges::find(m_handSpends, owner, &luminumbra::game::CombatSpend::owner) !=
            m_handSpends.end()) {
        return false;
    }
    m_handSpends.push_back({owner, item->object.key});
    m_handSpendFollowUps.push_back(std::move(accept));
    return true;
}

bool GameSession::GiveGroundItem(const body::BodyKey& owner, std::uint64_t object) {
    if (!m_groundObjects.find(object) || HeldItemOf(owner) ||
        m_handGifts.size() >= GroundPickupRoom() ||
        std::ranges::find(m_handGifts, owner, &luminumbra::game::CombatGift::owner) !=
            m_handGifts.end()) {
        return false;
    }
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

bool GameSession::HandRequestPending(const body::BodyKey& owner) const {
    const auto* boxes = PlacedContainers();
    return std::ranges::find(m_handSpends, owner, &luminumbra::game::CombatSpend::owner) !=
               m_handSpends.end() ||
           std::ranges::find(m_handGifts, owner, &luminumbra::game::CombatGift::owner) !=
               m_handGifts.end() ||
           std::ranges::find(m_meals, owner) != m_meals.end() || (boxes && boxes->Reserves(owner));
}

Containers::ItemState* GameSession::HeldItemStateForEdit(const body::BodyKey& owner,
                                                         std::uint64_t object) {
    const auto held = [&](const auto& item) {
        return item.object.parent == owner;
    };
    if (std::ranges::count_if(m_bodyCustody, held) != 1) {
        return nullptr;
    }
    const auto grip = std::ranges::find_if(m_bodyCustody, held);
    return grip->retained && grip->retained->id == object ? &grip->retained->state : nullptr;
}

std::vector<body::BodyKey> GameSession::ApplyHands(const luminumbra::game::CombatReport& report) {
    std::vector<body::BodyKey> refused;
    m_bodyCombat = report;
    for (const auto& take : report.taken) {
        const auto* participant = FindBodyParticipant(take.owner);
        const auto* biped = participant && participant->biped ? &*participant->biped : nullptr;
        if (!biped || !biped->arms) {
            continue;
        }
        const auto object = take.waiting && m_sessionPlayers
                                ? m_sessionPlayers->m_actions.TakeWaitingDrop(take.object)
                                : TakeGroundObject(take.object);
        if (!object) {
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
    // Commit each destination before releasing custody. A refused transfer leaves the
    // original grip in the publication and emits no release or consumption event.
    const auto transfer = [&](const body::BodyKey& key, auto accept) {
        const auto item = held(key);
        if (item == m_bodyCustody.end() || (item->retained && !accept(*item->retained))) {
            return false;
        }
        m_bodyCustody.erase(item);
        return true;
    };
    m_bodyCombat.custody.transfers.clear();
    for (auto event : report.custody.transfers) {
        const auto place = [&](const GroundObject& item) {
            return Release(item, event);
        };
        if (transfer(event.object, place)) {
            m_bodyCombat.custody.transfers.push_back(event);
        } else {
            refused.push_back(event.owner);
        }
    }
    m_bodyCombat.spent.clear();
    // The body report follows body order. Resolve the destinations in request order.
    auto* boxes = PlacedContainers();
    for (std::size_t index = 0; index < m_handSpends.size(); ++index) {
        const auto owner = m_handSpends.at(index).owner;
        const auto found =
            std::ranges::find(report.spent, owner, &luminumbra::game::CombatSpent::owner);
        if (found != report.spent.end()) {
            auto spent = *found;
            if (transfer(spent.object, [&](const GroundObject& item) {
                    spent.item = item;
                    return m_handSpendFollowUps.at(index)(item);
                })) {
                m_bodyCombat.spent.push_back(spent);
            } else {
                refused.push_back(spent.owner);
            }
        }
        if (boxes) {
            boxes->CommitPacksAfter(owner);
        }
    }
    // Records are saved in the order of their items, not in the order of pick-up.
    std::ranges::sort(m_bodyCustody, [](const auto& a, const auto& b) {
        return body::CompareKeys(a.object.key, b.object.key) < 0;
    });
    std::ranges::sort(refused,
                      [](const auto& a, const auto& b) { return body::CompareKeys(a, b) < 0; });
    return refused;
}

void GameSession::ApplyCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick) {
    for (const auto& carry : report.carried) {
        const auto item = std::ranges::lower_bound(
            m_bodyCustody,
            carry.object,
            [](const auto& a, const auto& b) { return body::CompareKeys(a, b) < 0; },
            [](const auto& held) { return held.object.key; });
        if (item != m_bodyCustody.end() && item->object.key == carry.object) {
            item->object.pose = carry.pose;
            item->object.velocity_mm_s = carry.velocity_mm_s;
        }
    }
    if (!report.taken.empty() || !report.custody.transfers.empty() || !report.impacts.empty() ||
        !report.prop_releases.empty() || !report.spent.empty()) {
        constexpr std::size_t kLoggedTicks = 64;
        if (m_combatLog.size() == kLoggedTicks) {
            m_combatLog.erase(m_combatLog.begin());
        }
        m_combatLog.push_back({++m_combatSerial, tick, report});
    }
    ApplyToProps(report);
    for (const auto& impact : report.impacts) {
        const auto& target = impact.id.target;
        if (target.kind != body::BodyKind::Creature)
            continue;
        const auto view = m_registry.view<Comp::CreatureComponent>();
        for (const auto entity : view) {
            if (CreatureId(m_registry, entity) != target.id)
                continue;
            // Startled as if it had met a predator. The herd system spreads it and lets it fade.
            if (auto* alarm = m_registry.try_get<Comp::AlarmComponent>(entity))
                alarm->level = 1.0f;
            const auto body =
                std::ranges::find(m_bodyParticipants, entity, &BodyParticipant::entity);
            if (body != m_bodyParticipants.end())
                (void)QueueBodyImpulse(body->key, impact.impulse_mm_s, impact.tick);
            break;
        }
    }
}

bool GameSession::DropHeldItems(const body::BodyKey& owner) {
    if (std::ranges::find(m_handSpends, owner, &luminumbra::game::CombatSpend::owner) !=
            m_handSpends.end() ||
        std::ranges::find(m_handGifts, owner, &luminumbra::game::CombatGift::owner) !=
            m_handGifts.end() ||
        std::ranges::find(m_meals, owner) != m_meals.end()) {
        return false;
    }
    const auto held = [&](const auto& item) {
        return item.object.parent == owner;
    };
    const auto grip = std::ranges::find_if(m_bodyCustody, held);
    if (grip == m_bodyCustody.end()) {
        return true;
    }
    if (std::ranges::count_if(m_bodyCustody, held) != 1) {
        return false;
    }
    if (grip->retained) {
        auto item = *grip->retained;
        const auto& at = grip->object.pose.position_mm;
        item.x_mm = at[0];
        item.y_mm = at[1];
        item.z_mm = at[2];
        if (!ReturnGroundObject(item)) {
            return false;
        }
    }
    m_bodyCustody.erase(grip);
    return true;
}

bool GameSession::GroundObjectsToSave(GroundObjectStore& store) const {
    store = m_groundObjects;
    // A full owner record holds the hands itself. Other saves remember only where
    // the player stood, so the item waits there with a mark.
    if (m_continuationOptions.body_plan) {
        return true;
    }
    for (const auto& item : m_bodyCustody) {
        if (!item.retained) {
            continue;
        }
        auto object = *item.retained;
        const auto* entry = m_bodyRoster.Find(item.object.parent);
        const auto& at = entry ? entry->ledger.state().position_mm : item.object.pose.position_mm;
        object.x_mm = at[0];
        object.y_mm = at[1];
        object.z_mm = at[2];
        object.flags = GroundObject::kHeld;
        if (!m_activeRegionsEnabled || !store.insert(object)) {
            LUMINUMBRA_CORE_ERROR("Save refused. Cannot store held item {}.", object.id);
            return false;
        }
    }
    return true;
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
