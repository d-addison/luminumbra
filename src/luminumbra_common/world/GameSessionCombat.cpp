// What hands and strikes do to the world after a published body step. The step
// itself only reports. Items leave and enter the ground here, and creatures react.
#include "GameSession.h"

#include "../components/AlarmComponents.h"
#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../core/Log.h"
#include "../game/BipedRoster.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
namespace Comp = Luminumbra::Components;

constexpr double kCreatureRangeM = 4.0;
constexpr double kCreatureHeightMm = 900.0;
constexpr double kCreatureRadiusMm = 350.0;
constexpr double kCreatureMassG = 40000.0;
constexpr std::int64_t kGravityMmS2 = 9810;
constexpr int kMaxFlightTicks = 10 * body::kTickDivisor;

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

luminumbra::game::CombatWorld
GameSession::CombatScene(const std::vector<luminumbra::game::CombatTarget>& creatures) const {
    luminumbra::game::CombatWorld world;
    // A world without active regions could not give the item back.
    if (m_activeRegionsEnabled)
        world.ground = [this](std::uint64_t id) -> std::optional<GroundObject> {
            const auto* found = m_groundObjects.find(id);
            return found ? std::optional(*found) : std::nullopt;
        };
    world.creatures = creatures;
    return world;
}

void GameSession::PutDown(GroundObject object,
                          const body::SweepPose& from,
                          std::array<std::int32_t, 3> velocity_mm_s) {
    auto& at = from.position_mm;
    object.x_mm = at[0];
    object.y_mm = at[1];
    object.z_mm = at[2];
    // The throw is decided at once. The item has no body of its own in flight.
    if (velocity_mm_s != std::array<std::int32_t, 3>{}) {
        for (int step = 0; step < kMaxFlightTicks; ++step) {
            const auto ground = GroundHeightMm(object);
            if (!ground || object.y_mm <= *ground)
                break;
            velocity_mm_s[1] -= static_cast<std::int32_t>(kGravityMmS2 / body::kTickDivisor);
            object.x_mm += velocity_mm_s[0] / body::kTickDivisor;
            object.y_mm += velocity_mm_s[1] / body::kTickDivisor;
            object.z_mm += velocity_mm_s[2] / body::kTickDivisor;
        }
    }
    if (ReturnGroundObject(object))
        return;
    // The far end is not loaded or has no room. The item falls where it was let go.
    object.x_mm = at[0];
    object.y_mm = at[1];
    object.z_mm = at[2];
    if (!ReturnGroundObject(object))
        LUMINUMBRA_CORE_WARN("The dropped item {} found no place in the world.", object.id);
}

void GameSession::ApplyCombat(const luminumbra::game::CombatReport& report, std::uint64_t tick) {
    m_bodyCombat = report;
    if (!report.taken.empty() || !report.custody.transfers.empty() || !report.impacts.empty()) {
        constexpr std::size_t kLoggedTicks = 64;
        if (m_combatLog.size() == kLoggedTicks)
            m_combatLog.erase(m_combatLog.begin());
        m_combatLog.push_back({++m_combatSerial, tick, report});
    }
    for (const auto& take : report.taken) {
        const auto* participant = FindBodyParticipant(take.owner);
        const auto object = TakeGroundObject(take.object);
        if (!participant || !participant->biped || !participant->biped->arms || !object) {
            LUMINUMBRA_CORE_ERROR("The item {} left the world before it was taken.", take.object);
            continue;
        }
        m_bodyCustody.push_back(
            {luminumbra::game::HeldItem(*participant->biped->arms, *object, take.owner), object});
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
    for (const auto& event : report.custody.transfers) {
        const auto item = held(event.object);
        if (item == m_bodyCustody.end())
            continue;
        const auto object = item->retained;
        m_bodyCustody.erase(item);
        if (object)
            PutDown(*object,
                    event.destination,
                    event.thrown ? event.velocity_mm_s : std::array<std::int32_t, 3>{});
    }
    // Records are saved in the order of their items, not in the order of pick-up.
    std::ranges::sort(m_bodyCustody, [](const auto& a, const auto& b) {
        return body::CompareKeys(a.object.key, b.object.key) < 0;
    });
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
            PutDown(*item.retained, item.object.pose, {});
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
    hands.grab = 1;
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
