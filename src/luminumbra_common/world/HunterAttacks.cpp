#include "HunterAttacks.h"

#include "../ai/CreatureSpeciesRegistry.h"
#include "../ai/CreatureTickAdmission.h"
#include "../ai/CreatureWounds.h"
#include "../body/BodySweep.h"
#include "../components/MortalComponents.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "BodyHealth.h"
#include "GameSession.h"
#include "Hearths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <tuple>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;
namespace ai = luminumbra::ai;
namespace Comp = Luminumbra::Components;
using Stage = Comp::CreatureThreatStage;
using Threat = Comp::CreatureThreatComponent;
using Params = ai::CreatureAttackParams;

constexpr auto& kT = HunterAttacks::kTuning;
// The record of the rule. No body has this id.
constexpr std::uint64_t kRuleEntity = std::numeric_limits<std::uint64_t>::max();
constexpr std::string_view kYes = "\1";
// Command arguments are floats, which hold every whole number up to here.
constexpr float kMaxCommandId = 16'777'216.0f;
constexpr std::int64_t kFarMm = 1'000'000; // farther than any rule reaches
constexpr std::int64_t kHeadMm = 700;      // of a hunter, above its feet
constexpr std::int64_t kStrikeDepthMm = 200;

struct Place {
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::int64_t z = 0;
};

Place At(const glm::vec3& metres) {
    return {std::llround(static_cast<double>(metres.x) * 1000.0),
            std::llround(static_cast<double>(metres.y) * 1000.0),
            std::llround(static_cast<double>(metres.z) * 1000.0)};
}

glm::vec3 Metres(const Place& at, std::int64_t up_mm = 0) {
    return {static_cast<float>(static_cast<double>(at.x) / 1000.0),
            static_cast<float>(static_cast<double>(at.y + up_mm) / 1000.0),
            static_cast<float>(static_cast<double>(at.z) / 1000.0)};
}

std::int64_t Chest(const body::BodyState& state) {
    return state.posture == 0 ? 1'000 : state.posture == 1 ? 600 : 250;
}

bool Sees(GameSession& session, const Place& hunter, const Place& target, std::int64_t chest_mm) {
    const auto* physics = session.GetPhysicsSystem();
    return physics && !physics->authority_hit(Metres(hunter, kHeadMm), Metres(target, chest_mm));
}

std::int64_t Level(std::int64_t dx, std::int64_t dz) {
    dx = std::clamp(dx, -kFarMm, kFarMm);
    dz = std::clamp(dz, -kFarMm, kFarMm);
    return static_cast<std::int64_t>(body::ISqrt(static_cast<std::uint64_t>(dx * dx + dz * dz)));
}

std::int64_t Level(const Place& a, const Place& b) {
    return Level(b.x - a.x, b.z - a.z);
}

std::int32_t Narrow(std::int64_t value, std::int64_t most = 1'000'000'000) {
    return static_cast<std::int32_t>(std::clamp(value, -most, most));
}

void Aim(Threat& threat, const Place& from, const Place& to) {
    threat.aim_x_mm = Narrow(to.x - from.x, kFarMm);
    threat.aim_z_mm = Narrow(to.z - from.z, kFarMm);
}

bool Engaged(Stage stage) {
    return stage == Stage::Close || stage == Stage::WindUp || stage == Stage::Recover;
}

void Begin(Threat& threat, Stage stage, std::uint64_t tick) {
    threat.stage = stage;
    threat.since = tick;
    threat.until = 0;
}

void Mark(Threat& threat, const Place& at, std::uint64_t tick) {
    threat.mark_tick = tick;
    threat.mark_x_mm = Narrow(at.x);
    threat.mark_z_mm = Narrow(at.z);
}

// Whether a strike in the fixed direction still meets this offset: within 45 degrees.
bool Ahead(const Threat& threat, std::int64_t dx, std::int64_t dz) {
    const std::int64_t ax = threat.aim_x_mm, az = threat.aim_z_mm;
    const std::int64_t dot = ax * dx + az * dz;
    return dot > 0 && 2 * dot * dot >= (ax * ax + az * az) * (dx * dx + dz * dz);
}

bool WithinFireRange(const Place& at, const Place& fire) {
    return Level(at, fire) < kT.fire_mm && std::abs(at.y - fire.y) < kT.fire_mm;
}

bool NearActiveHearth(const Hearths& hearths, const Place& at) {
    return std::ranges::any_of(hearths.All(), [&](const auto& hearth) {
        return Hearths::Rules().Read(hearth.bed).heat_milli != 0 &&
               WithinFireRange(
                   at, {hearth.position_mm[0], hearth.position_mm[1], hearth.position_mm[2]});
    });
}

// Check clearance for the creature's actual Jolt controller capsule moving from `feet`
// (on floor `here`) to `to` (on floor `there`) along unit horizontal heading `(x, z)`.
bool StepClearsController(const Systems::PhysicsSystem& physics,
                          const glm::vec3& feet,
                          double here,
                          const glm::vec3& to,
                          double there,
                          double x,
                          double z) {
    constexpr float kRadius = Systems::PhysicsSystem::kCreatureCapsuleRadiusM;
    constexpr float kHeight = Systems::PhysicsSystem::kCreatureCapsuleHeightM;
    constexpr float kPadding = Systems::PhysicsSystem::kCreatureCapsulePaddingM;
    constexpr float kCylinderTop = Systems::PhysicsSystem::kCreatureCapsuleOffsetM +
                                   Systems::PhysicsSystem::kCreatureCapsuleHalfHeightM;
    const auto base = static_cast<float>(std::max(here, there));
    const float low = base + static_cast<float>(kT.step_rise_m) + 0.001f;
    const float mid = base + Systems::PhysicsSystem::kCreatureCapsuleOffsetM + 0.35f;
    const float upper = base + kCylinderTop;
    const float top = base + kHeight + kPadding;
    const glm::vec3 lead{
        to.x + static_cast<float>(x) * kRadius, 0.0f, to.z + static_cast<float>(z) * kRadius};

    // Full vertical headroom above the destination floor up to the capsule crown.
    if (physics.authority_hit({to.x, static_cast<float>(there) + 0.05f, to.z}, {to.x, top, to.z}))
        return false;
    // Leading-edge vertical headroom above the legal step and slope envelope.
    if (physics.authority_hit({lead.x, low, lead.z}, {lead.x, top, lead.z}))
        return false;
    // Horizontal sweeps from feet to the capsule's leading face across its height.
    for (const float y : {low, mid, top})
        if (physics.authority_hit({feet.x, y, feet.z}, {lead.x, y, lead.z}))
            return false;
    // Lateral corridor width at the lower body and upper cylinder shoulder.
    const glm::vec3 side{
        -static_cast<float>(z) * (2.0f * kRadius), 0.0f, static_cast<float>(x) * (2.0f * kRadius)};
    for (const float y : {low, upper}) {
        const glm::vec3 center{to.x, y, to.z};
        const float right = physics.authority_hit(center, center + side).value_or(1.0f);
        const float left = physics.authority_hit(center, center - side).value_or(1.0f);
        if (left + right < 1.0f)
            return false;
    }
    return true;
}

std::optional<luminumbra::game::CreatureContact>
Contact(GameSession& session,
        const Hearths& hearths,
        entt::entity entity,
        std::uint32_t reach_mm,
        const body::BodyState& state,
        std::span<const body::BodyImpact> impacts) {
    const auto& registry = session.GetRegistry();
    const auto* creature = registry.try_get<Comp::CreatureComponent>(entity);
    const auto* threat = registry.try_get<Threat>(entity);
    const auto* transform = registry.try_get<Comp::TransformComponent>(entity);
    const auto* mortal = registry.try_get<Comp::MortalComponent>(entity);
    const auto* wound = registry.try_get<Comp::CreatureWoundComponent>(entity);
    if (!creature || creature->eaten || (mortal && mortal->dead) || !transform || !threat ||
        threat->stage != Stage::Recover || threat->since != state.tick ||
        threat->target != state.key.id || threat->target_generation != state.key.generation ||
        (wound && state.tick < ai::CreatureFleeUntil(*wound, state.tick)))
        return std::nullopt;
    // Hand strikes have been resolved, but their wounds are applied after the body step.
    const auto id = ai::CreatureId(registry, entity);
    for (const auto& impact : impacts)
        if (impact.id.target.kind == body::BodyKind::Creature && impact.id.target.id == id &&
            impact.damage != 0)
            return std::nullopt;
    const auto from = At(transform->position);
    const Place at{state.position_mm[0], state.position_mm[1], state.position_mm[2]};
    if (NearActiveHearth(hearths, from) || NearActiveHearth(hearths, at))
        return std::nullopt;
    const std::int64_t dx = at.x - from.x, dz = at.z - from.z;
    const auto away = Level(dx, dz);
    if (away > reach_mm || std::abs(from.y - at.y) > kT.strike_height_mm ||
        (away >= kStrikeDepthMm && !Ahead(*threat, dx, dz)) ||
        !Sees(session, from, at, Chest(state)))
        return luminumbra::game::CreatureContact{.missed = true};
    // The near side of the body at the end of this step.
    const auto depth = std::min(kStrikeDepthMm, away);
    return luminumbra::game::CreatureContact{{from.x, from.y + kHeadMm, from.z},
                                             {at.x - (away ? dx * depth / away : 0),
                                              at.y + Chest(state),
                                              at.z - (away ? dz * depth / away : 0)}};
}

Commands::Definition
Command(HunterAttacks* own, std::string name, std::string description, bool with_body) {
    Commands::Definition command;
    command.name = std::move(name);
    command.description = std::move(description);
    if (with_body)
        command.arguments.push_back({.name = "body",
                                     .type = Commands::ArgumentType::Float,
                                     .minimum = 1.0f,
                                     .maximum = kMaxCommandId});
    command.arguments.push_back(
        {.name = "value", .type = Commands::ArgumentType::Float, .minimum = 0.0f, .maximum = 1.0f});
    command.authority = Commands::Authority::Authoritative;
    command.state = own;
    return command;
}

std::optional<bool> Choice(const Commands::Invocation& invocation) {
    const float value = std::get<float>(invocation.arguments.back());
    if (value != 0.0f && value != 1.0f)
        return std::nullopt;
    return value == 1.0f;
}

} // namespace

struct HunterAttacks::Person {
    body::BodyKey key;
    Place at;
    std::uint32_t health = 0;
    std::int64_t chest_mm = 0;
    std::uint32_t hidden = 1; // divides the range in which a hunter notices it
    bool fit = false;         // may be warned and struck
    bool stands = false;      // alive and present: company for the others
    bool safe = false;
    std::size_t hunters = 0;
    bool engaged = false;
    std::uint64_t wait_ticks = 0;
};

struct HunterAttacks::Hunter {
    entt::entity entity = entt::null;
    std::uint64_t id = 0;
    const Params* params = nullptr;
    Place at;
    std::uint32_t hunger_ppm = 0;
    bool full = false;   // simulated in full detail
    bool strong = false; // enough health to attack
    std::uint64_t flee_until = 0;
    bool warm = false;  // next to a burning hearth
    bool rested = true; // awake, grown and not driven off
    std::uint32_t points = 0;
    std::size_t person = 0;
};

struct HunterAttacks::Scene {
    GameSession& session;
    entt::registry& registry;
    std::uint64_t tick = 0;
    std::vector<Person> people;
    std::vector<Place> fires;

    [[nodiscard]] bool NearFire(const Place& at) const {
        return std::ranges::any_of(fires,
                                   [&](const Place& fire) { return WithinFireRange(at, fire); });
    }
    // What makes it bold, against what holds it back.
    [[nodiscard]] std::uint32_t Points(const Hunter& hunter, const Person& person) const {
        const auto& p = *hunter.params;
        const std::int64_t notice = p.notice_mm;
        const std::int64_t closeness =
            std::max<std::int64_t>(notice - Level(hunter.at, person.at), 0);
        std::int64_t points =
            p.boldness + p.close * closeness / notice +
            std::int64_t{p.injured} * (kFullHealth - person.health) / kFullHealth +
            std::int64_t{p.hungry} * hunter.hunger_ppm / 1'000'000;
        for (const auto& other : people)
            if (other.key != person.key && other.stands &&
                Level(other.at, person.at) < kT.company_mm)
                points -= p.company;
        return static_cast<std::uint32_t>(std::max<std::int64_t>(points, 0));
    }
    struct Move {
        Hunter hunter;
        std::int64_t dx;
        std::int64_t dz;
    };
    std::vector<Move> close{};
    std::vector<Move> leave{};

    // At most one floor here, then a floor, head and possible roof ray per heading.
    void Steer(const Move& move) {
        const auto& hunter = move.hunter;
        auto& threat = registry.get<Threat>(hunter.entity);
        const auto* physics = session.GetPhysicsSystem();
        const auto* world = session.GetWorldSystem();
        if (!world || !physics)
            return;
        const auto floor = [&](const glm::vec3& at) -> std::optional<double> {
            // One millimetre over the highest legal step, below a walkable overhang.
            const glm::vec3 offset{0.0f, static_cast<float>(kT.step_rise_m) + 0.001f, 0.0f};
            const auto hit = physics->authority_hit(at + offset, at - offset);
            if (!hit || *hit <= 0.0f)
                return std::nullopt;
            return at.y + offset.y * (1.0 - 2.0 * *hit);
        };
        const auto* motion =
            registry.try_get<Comp::CreatureLocomotionStateComponent>(hunter.entity);
        const auto feet = Metres(hunter.at);
        const auto here = motion && motion->grounded ? std::optional<double>{feet.y} : floor(feet);
        if (!here)
            return;
        const auto try_step = [&](std::int64_t dx, std::int64_t dz) {
            const auto length = Level(dx, dz);
            if (!length)
                return false;
            const double x = static_cast<double>(dx) / static_cast<double>(length);
            const double z = static_cast<double>(dz) / static_cast<double>(length);
            const Place next{hunter.at.x + std::llround(x * kT.step_m * 1000.0),
                             std::llround(*here * 1000.0),
                             hunter.at.z + std::llround(z * kT.step_m * 1000.0)};
            const auto to = Metres(next);
            const auto there = floor(to);
            if (!there || std::llround(std::abs(*there - *here) * 1000.0) >
                              std::llround(kT.step_rise_m * 1000.0))
                return false;
            if (!StepClearsController(*physics, feet, *here, to, *there, x, z))
                return false;
            if (DeepWater(to, *there, kT.wade_m))
                return false;
            threat.go_x = static_cast<float>(x);
            threat.go_z = static_cast<float>(z);
            threat.steers = true;
            return true;
        };
        const auto dx = move.dx, dz = move.dz;
        const auto side = hunter.id % 2 == 0 ? 1 : -1;
        if (try_step(dx, dz))
            return;
        // Keep a sidestep off the blocked axis even when the target is slightly
        // off centre. For a diagonal approach both components are equally large.
        const auto side_x = std::abs(dz) >= std::abs(dx) ? -dz : 0;
        const auto side_z = std::abs(dx) >= std::abs(dz) ? dx : 0;
        for (const auto sign : {side, -side})
            if (try_step(sign * side_x, sign * side_z))
                return;
        // Try diagonals if both sides are blocked.
        for (const auto sign : {side, -side})
            if (try_step(dx - sign * dz, dz + sign * dx))
                return;
    }

    bool DeepWater(const glm::vec3& at, double floor, double limit) const {
        const auto* world = session.GetWorldSystem();
        if (!world)
            return false;
        // Generated water is seed-derived even before a client streams this column.
        const float level = world->WaterLevelAt(at.x, at.z);
        if (level - floor <= limit)
            return false;
        // An open pit is wet however far it lies below the generated bed. A roof
        // between the water surface and the feet separates a dry cave below it.
        const auto* physics = session.GetPhysicsSystem();
        return !physics || !physics->authority_hit({at.x, level, at.z},
                                                   {at.x, static_cast<float>(floor) + 0.05f, at.z});
    }

    void MoveHunters(std::vector<Move>& moves) {
        if (moves.empty())
            return;
        std::ranges::sort(moves, {}, [](const Move& move) { return move.hunter.id; });
        const auto start = (tick * kT.moves_per_stage) % moves.size();
        for (std::size_t i = 0; i < std::min(moves.size(), kT.moves_per_stage); ++i)
            Steer(moves[(start + i) % moves.size()]);
    }

    void Leave(const Hunter& hunter, const Person* from, std::uint64_t ticks) {
        auto& threat = registry.get<Threat>(hunter.entity);
        Begin(threat, Stage::Leave, tick);
        threat.until = tick + ticks;
        threat.aim_x_mm = threat.aim_z_mm = 0;
        if (from)
            Aim(threat, from->at, hunter.at);
        if (hunter.full)
            WalkOff(hunter);
    }
    void WalkOff(const Hunter& hunter) {
        auto& threat = registry.get<Threat>(hunter.entity);
        threat.steers = false;
        if (tick - threat.since < kT.walk_ticks && (threat.aim_x_mm || threat.aim_z_mm)) {
            threat.steers = true;
            leave.push_back({hunter, threat.aim_x_mm, threat.aim_z_mm});
        }
    }
};

HunterAttacks::HunterAttacks(const Hearths& hearths, const BodyHealthModule& health)
    : m_hearths(hearths)
    , m_health(health) {
    // Restoring then never allocates.
    m_watching.reserve(kMaxWatching);
    m_waits.reserve(BodyHealthModule::kMaxPeople);
}

bool HunterAttacks::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "The hunters could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

bool HunterAttacks::watching(std::uint64_t body_id) const {
    return std::ranges::binary_search(m_watching, body_id);
}

bool HunterAttacks::SetWatching(std::uint64_t body_id, bool watching) {
    const auto at = std::ranges::lower_bound(m_watching, body_id);
    const bool known = at != m_watching.end() && *at == body_id;
    if (known == watching)
        return true;
    if (known) {
        m_watching.erase(at);
        return true;
    }
    if (body_id == 0 || body_id == kRuleEntity || m_watching.size() == kMaxWatching)
        return false;
    m_watching.insert(at, body_id);
    return true;
}

void HunterAttacks::Gather(GameSession& session, Scene& scene) const {
    for (const auto& hearth : m_hearths.All())
        if (Hearths::Rules().Read(hearth.bed).heat_milli != 0)
            scene.fires.push_back(
                {hearth.position_mm[0], hearth.position_mm[1], hearth.position_mm[2]});
    for (const auto& participant : session.BodyParticipants()) {
        const auto* entry = participant.key.kind == body::BodyKind::Avatar
                                ? session.BodyRoster().Find(participant.key)
                                : nullptr;
        // The health of a body begins in its first tick in the world.
        const auto* record = entry ? m_health.Find(participant.key.id) : nullptr;
        if (!record || record->key != participant.key)
            continue;
        const auto& state = entry->ledger.state();
        Person person;
        person.key = participant.key;
        const auto wait = std::ranges::find(m_waits, person.key, &StrikeWait::key);
        if (wait != m_waits.end())
            person.wait_ticks = wait->remaining;
        person.at = {state.position_mm[0], state.position_mm[1], state.position_mm[2]};
        person.health = record->health.health;
        person.hidden = state.posture == 0 ? 1 : state.posture == 1 ? 2 : 4;
        person.chest_mm = Chest(state);
        person.stands = !record->health.down() &&
                        std::ranges::find(m_absent, person.key) == m_absent.end() &&
                        !watching(person.key.id);
        person.safe = person.stands && record->health.safe_ticks != 0;
        person.fit = person.stands && !person.safe && !scene.NearFire(person.at) &&
                     !scene.DeepWater(Metres(person.at), Metres(person.at).y, kT.deep_water_m);
        scene.people.push_back(person);
    }
    std::ranges::sort(scene.people, {}, [](const Person& person) { return person.key.id; });
}

void HunterAttacks::Decide(GameSession& session, std::uint64_t tick) {
    auto& registry = session.GetRegistry();
    m_considered = 0;
    m_notice_queries = 0;
    for (auto& wait : m_waits)
        --wait.remaining;
    std::erase_if(m_waits, [&](const StrikeWait& wait) {
        const auto* person = m_health.Find(wait.key.id);
        return !person || person->key != wait.key || wait.remaining == 0;
    });
    std::erase_if(m_watching, [&](std::uint64_t id) {
        return std::ranges::none_of(session.BodyParticipants(), [&](const auto& participant) {
            return participant.key.kind == body::BodyKind::Avatar && participant.key.id == id;
        });
    });
    const auto* species = session.GetSpeciesTable();
    const auto* admission = registry.ctx().find<ai::CreatureTickAdmission>();
    const auto due = [&](entt::entity entity) {
        return !admission || admission->Allows(entity) || admission->AllowsCoarse(entity);
    };
    std::vector<entt::entity> over;
    if (!m_attack_players || !species) {
        for (const auto entity : registry.view<Threat>())
            if (due(entity))
                over.push_back(entity);
        registry.remove<Threat>(over.begin(), over.end());
        return;
    }
    Scene scene{.session = session, .registry = registry, .tick = tick, .people = {}, .fires = {}};
    Gather(session, scene);
    // A saved strike can belong to an off-phase or frozen owner. Read every threat
    // before removing any of them, without advancing its owner or its wound.
    for (const auto entity : registry.view<const Threat>()) {
        const auto& threat = registry.get<const Threat>(entity);
        if (!threat.strike_tick || threat.strike_tick > tick ||
            tick - threat.strike_tick >= kT.strike_gap_ticks)
            continue;
        const body::BodyKey key{body::BodyKind::Avatar, threat.target, threat.target_generation};
        const auto person = std::ranges::find(scene.people, key, &Person::key);
        const auto remaining = kT.strike_gap_ticks - (tick - threat.strike_tick);
        if (person == scene.people.end() || person->wait_ticks >= remaining)
            continue;
        person->wait_ticks = remaining;
        RecordWait(key, remaining);
    }
    const auto within_reach = [&](const Place& at, const Params& params) {
        return std::ranges::any_of(scene.people, [&](const Person& person) {
            const std::int64_t reach = person.safe  ? kT.safe_mm
                                       : person.fit ? std::int64_t{params.notice_mm} / person.hidden
                                                    : 0;
            return Level(at, person.at) < reach;
        });
    };
    if (registry.view<Threat>().empty() &&
        std::ranges::none_of(scene.people, [](const Person& p) { return p.fit || p.safe; }))
        return;

    // The few species that attack, looked up once and not for each animal.
    std::vector<std::pair<std::uint16_t, const Params*>> hunting;
    for (const auto& one : species->all())
        if (one.attack)
            hunting.emplace_back(one.species_id(), &*one.attack);

    std::vector<Hunter> busy, calm;
    for (const auto entity : registry.view<Comp::CreatureComponent, Comp::TransformComponent>()) {
        const auto& creature = registry.get<Comp::CreatureComponent>(entity);
        const auto* threat = registry.try_get<Threat>(entity);
        if ((!creature.is_predator && !threat) || !due(entity))
            continue;
        const auto kind = std::ranges::find(
            hunting, creature.species_id, &std::pair<std::uint16_t, const Params*>::first);
        const auto* mortal = registry.try_get<Comp::MortalComponent>(entity);
        if (creature.eaten || (mortal && mortal->dead) || kind == hunting.end()) {
            if (threat)
                over.push_back(entity);
            continue;
        }
        Hunter hunter;
        hunter.entity = entity;
        hunter.params = kind->second;
        hunter.at = At(registry.get<Comp::TransformComponent>(entity).position);
        if (!threat && !within_reach(hunter.at, *hunter.params))
            continue;
        ++m_considered;
        hunter.id = ai::CreatureId(registry, entity);
        hunter.hunger_ppm = static_cast<std::uint32_t>(
            std::clamp(static_cast<double>(creature.hunger), 0.0, 1.0) * 1'000'000.0);
        const auto* tier = registry.try_get<Comp::CreatureCoarseComponent>(entity);
        hunter.full = !tier || tier->tier == Comp::CreatureTier::Full;
        const auto* wound = registry.try_get<Comp::CreatureWoundComponent>(entity);
        if (wound)
            hunter.flee_until = ai::CreatureFleeUntil(*wound, tick);
        hunter.strong =
            !wound || ai::CreatureHealthAt(*wound, tick) >= hunter.params->min_health_ppm;
        const auto* genome = registry.try_get<Comp::CreatureGenomeComponent>(entity);
        hunter.rested =
            creature.last_action != static_cast<int>(ai::CreatureAction::Sleep) &&
            (!genome || genome->age_ticks >= session.GetReproductionTuning().maturity_ticks) &&
            (!wound || tick >= ai::CreatureCalmUntil(*wound, tick, hunter.params->calm_ticks));
        hunter.warm = scene.NearFire(hunter.at);
        (threat ? busy : calm).push_back(hunter);
    }
    registry.remove<Threat>(over.begin(), over.end());
    std::ranges::sort(busy, {}, &Hunter::id);
    std::ranges::sort(calm, {}, &Hunter::id);

    for (const auto& hunter : busy) {
        const auto& threat = registry.get<Threat>(hunter.entity);
        const auto person = std::ranges::find(
            scene.people,
            body::BodyKey{body::BodyKind::Avatar, threat.target, threat.target_generation},
            &Person::key);
        if (person == scene.people.end())
            continue;
        person->hunters += threat.stage == Stage::Leave ? 0u : 1u;
        person->engaged = person->engaged || Engaged(threat.stage);
    }
    for (auto& hunter : busy)
        Continue(scene, hunter);

    // Those that warned long enough. The boldest goes first, the others keep warning.
    std::erase_if(busy, [&](const Hunter& hunter) {
        const auto* threat = registry.try_get<Threat>(hunter.entity);
        return !threat || threat->stage != Stage::Warn || hunter.points < kT.attack_points ||
               tick - threat->since < hunter.params->warn_ticks;
    });
    const auto bolder = [](const Hunter& a, const Hunter& b) {
        return std::tuple{b.points, a.id} < std::tuple{a.points, b.id};
    };
    std::ranges::sort(busy, bolder);
    for (auto& hunter : busy) {
        auto& person = scene.people[hunter.person];
        if (person.engaged)
            continue;
        person.engaged = true;
        auto& threat = registry.get<Threat>(hunter.entity);
        Begin(threat, Stage::Close, tick);
        if (!threat.chase_tick) {
            threat.chase_tick = tick;
            threat.start_x_mm = Narrow(hunter.at.x);
            threat.start_z_mm = Narrow(hunter.at.z);
        }
        Mark(threat, hunter.at, tick);
        CloseIn(scene, hunter, person);
    }
    Notice(scene, calm);
    scene.MoveHunters(scene.close);
    scene.MoveHunters(scene.leave);
}

void HunterAttacks::Continue(Scene& scene, Hunter& hunter) {
    auto& threat = scene.registry.get<Threat>(hunter.entity);
    const auto& params = *hunter.params;
    const std::uint64_t tick = scene.tick;
    const bool gap = threat.seen_tick + 1 != tick;
    threat.seen_tick = tick;
    threat.steers = false;
    threat.go_x = threat.go_z = 0.0f;
    const auto found = std::ranges::find(
        scene.people,
        body::BodyKey{body::BodyKind::Avatar, threat.target, threat.target_generation},
        &Person::key);
    auto* person = found == scene.people.end() ? nullptr : &*found;
    const Stage stage = threat.stage;
    const auto free = [&] {
        if (person && stage != Stage::Leave)
            --person->hunters;
        if (person && Engaged(stage))
            person->engaged = false;
    };
    const auto leave = [&](std::uint64_t extra = 0) {
        free();
        scene.Leave(hunter, person, params.calm_ticks + extra);
    };
    if (stage == Stage::Leave) {
        if (tick < hunter.flee_until) {
            threat.until = std::max(threat.until, hunter.flee_until + params.calm_ticks);
        } else if (tick >= threat.until) {
            scene.registry.remove<Threat>(hunter.entity);
        } else if (hunter.full) {
            scene.WalkOff(hunter);
        }
        return;
    }
    if (tick < hunter.flee_until)
        return leave(hunter.flee_until - tick);
    if (gap || !hunter.full || !hunter.strong || hunter.warm || !person || !person->fit)
        return leave();

    const std::int64_t away = Level(hunter.at, person->at);
    threat.steers = true;
    const bool late =
        threat.chase_tick &&
        (tick - threat.chase_tick > params.chase_ticks || away > params.chase_mm ||
         Level(threat.start_x_mm - hunter.at.x, threat.start_z_mm - hunter.at.z) > params.chase_mm);
    if (stage == Stage::Warn) {
        if (late || tick - threat.since >= 2 * std::uint64_t{params.warn_ticks})
            return leave();
        if (away > params.notice_mm || std::abs(hunter.at.y - person->at.y) > kT.notice_height_mm ||
            !Sees(scene.session, hunter.at, person->at, person->chest_mm)) {
            free();
            scene.registry.remove<Threat>(hunter.entity);
            return;
        }
        Aim(threat, hunter.at, person->at);
        hunter.points = scene.Points(hunter, *person);
        hunter.person = static_cast<std::size_t>(person - scene.people.data());
        return;
    }
    // A swing already under way may finish at the end of the chase.
    if (stage == Stage::WindUp) {
        if (tick - threat.since < params.windup_ticks)
            return;
        Strike(scene, hunter, *person);
        return;
    }
    if (stage == Stage::Recover && tick < threat.until)
        return;
    if (late)
        return leave();
    if (stage == Stage::Recover) {
        // Every swing spends its warning, even if something stopped it. The original
        // chase clock keeps running throughout recovery and the next warning.
        if (away >= std::int64_t{params.notice_mm} / person->hidden ||
            std::abs(hunter.at.y - person->at.y) > kT.notice_height_mm ||
            !Sees(scene.session, hunter.at, person->at, person->chest_mm))
            return leave();
        person->engaged = false;
        Begin(threat, Stage::Warn, tick);
        Aim(threat, hunter.at, person->at);
        return;
    }
    CloseIn(scene, hunter, *person);
    if (threat.stage == Stage::Leave)
        free();
}

void HunterAttacks::CloseIn(Scene& scene, Hunter& hunter, const Person& person) const {
    auto& threat = scene.registry.get<Threat>(hunter.entity);
    const auto& params = *hunter.params;
    const std::uint64_t tick = scene.tick;
    const std::int64_t dx = person.at.x - hunter.at.x, dz = person.at.z - hunter.at.z;
    const std::int64_t away = Level(dx, dz);
    threat.steers = true;
    threat.go_x = threat.go_z = 0.0f;
    Aim(threat, hunter.at, person.at);
    if (away <= params.reach_mm && std::abs(hunter.at.y - person.at.y) <= kT.strike_height_mm &&
        Sees(scene.session, hunter.at, person.at, person.chest_mm)) {
        // Another hunter may have struck at this player a moment ago.
        if (person.wait_ticks > params.windup_ticks) {
            Mark(threat, hunter.at, tick);
            return;
        }
        Begin(threat, Stage::WindUp, tick);
        if (dx == 0 && dz == 0)
            threat.aim_z_mm = 1; // it needs some direction
        return;
    }
    if (Level(threat.mark_x_mm - hunter.at.x, threat.mark_z_mm - hunter.at.z) >= kT.stuck_mm)
        Mark(threat, hunter.at, tick);
    else if (tick - threat.mark_tick >= kT.stuck_ticks)
        return scene.Leave(hunter, &person, params.calm_ticks);
    scene.close.push_back({hunter, dx, dz});
}

void HunterAttacks::Strike(Scene& scene, Hunter& hunter, Person& person) {
    auto& threat = scene.registry.get<Threat>(hunter.entity);
    const auto& params = *hunter.params;
    Begin(threat, Stage::Recover, scene.tick);
    threat.until = scene.tick + params.recover_ticks;
    if (person.wait_ticks != 0)
        return;
    luminumbra::game::CreatureStrike strike;
    strike.creature = hunter.id;
    strike.target = person.key;
    strike.resolve = [&session = scene.session,
                      &hearths = m_hearths,
                      entity = hunter.entity,
                      reach = params.reach_mm](const body::BodyState& state,
                                               std::span<const body::BodyImpact> impacts) {
        return Contact(session, hearths, entity, reach, state, impacts);
    };
    strike.mass_g = params.strike_mass_g;
    strike.closing_mm_s = static_cast<std::int32_t>(params.strike_speed_mm_s);
    strike.item = params.strike_region;
    if (scene.session.StrikeAvatar(strike))
        person.wait_ticks = 1; // Reserve only this tick. AfterStep records completed swings.
}

void HunterAttacks::Notice(Scene& scene, std::span<const Hunter> calm) {
    struct Pair {
        const Hunter* hunter;
        std::size_t person;
    };
    std::vector<Pair> candidates;
    for (const auto& hunter : calm) {
        if (!hunter.full || !hunter.rested)
            continue;
        const auto safe = std::ranges::find_if(scene.people, [&](const Person& person) {
            return person.safe && Level(hunter.at, person.at) < kT.safe_mm;
        });
        if (safe != scene.people.end()) {
            auto& threat = scene.registry.emplace<Threat>(hunter.entity);
            threat.seen_tick = scene.tick;
            threat.target = safe->key.id;
            threat.target_generation = safe->key.generation;
            scene.Leave(hunter, &*safe, kT.walk_ticks);
            continue;
        }
        if (!hunter.strong || hunter.warm)
            continue;
        for (std::size_t i = 0; i < scene.people.size(); ++i) {
            const auto& person = scene.people[i];
            if (!person.fit || person.hunters >= kT.hunters_per_player ||
                Level(hunter.at, person.at) >=
                    std::int64_t{hunter.params->notice_mm} / person.hidden ||
                std::abs(hunter.at.y - person.at.y) > kT.notice_height_mm)
                continue;
            candidates.push_back({&hunter, i});
        }
    }
    // Rotate through stable (hunter, player) order, independent of score changes.
    // Only score this tick's candidates. Scoring counts company around the target.
    if (candidates.empty())
        return;
    const auto count = std::min(candidates.size(), kT.notice_queries);
    const auto start = (scene.tick * count) % candidates.size();
    std::vector<Hunter> wishes;
    wishes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& pair = candidates[(start + i) % candidates.size()];
        auto& wish = wishes.emplace_back(*pair.hunter);
        wish.person = pair.person;
        wish.points = scene.Points(wish, scene.people[wish.person]);
    }
    std::ranges::sort(wishes, [](const Hunter& a, const Hunter& b) {
        return std::tuple{b.points, a.id, a.person} < std::tuple{a.points, b.id, b.person};
    });
    for (const auto& wish : wishes) {
        auto& person = scene.people[wish.person];
        // The look comes last, because it is the only dear question.
        if (person.hunters >= kT.hunters_per_player || scene.registry.all_of<Threat>(wish.entity))
            continue;
        ++m_notice_queries;
        if (!Sees(scene.session, wish.at, person.at, person.chest_mm))
            continue;
        ++person.hunters;
        auto& threat = scene.registry.emplace<Threat>(wish.entity);
        Begin(threat, Stage::Warn, scene.tick);
        threat.seen_tick = scene.tick;
        threat.target = person.key.id;
        threat.target_generation = person.key.generation;
        Aim(threat, wish.at, person.at);
        threat.steers = true;
    }
}

void HunterAttacks::RecordWait(const body::BodyKey& key, std::uint64_t remaining) {
    if (key.kind != body::BodyKind::Avatar || key.id == 0 || key.id == kRuleEntity ||
        remaining == 0)
        return;
    remaining = std::min(remaining, kT.strike_gap_ticks);
    const auto wait = std::ranges::find_if(
        m_waits, [&](const StrikeWait& entry) { return entry.key.id == key.id; });
    if (wait == m_waits.end()) {
        if (m_waits.size() < BodyHealthModule::kMaxPeople)
            m_waits.push_back({key, remaining});
        return;
    }
    if (wait->key.generation == key.generation)
        wait->remaining = std::max(wait->remaining, remaining);
    else if (key.generation > wait->key.generation)
        *wait = {key, remaining};
}

void HunterAttacks::AfterStep(GameSession& session, std::uint64_t tick) {
    auto& registry = session.GetRegistry();
    const auto& report = session.BodyCombat();
    for (const auto& attempt : report.attempts) {
        if (attempt.tick != tick)
            continue;
        const auto* person = m_health.Find(attempt.target.id);
        if (!person || person->key != attempt.target)
            continue;
        for (const auto entity : registry.view<Threat, Comp::CreatureComponent>()) {
            auto& threat = registry.get<Threat>(entity);
            if (threat.stage != Stage::Recover || threat.since != tick ||
                threat.target != attempt.target.id ||
                threat.target_generation != attempt.target.generation ||
                ai::CreatureId(registry, entity) != attempt.creature)
                continue;
            RecordWait(attempt.target, kT.strike_gap_ticks);
            threat.strike_tick = tick;
            const bool parried = std::ranges::any_of(report.impacts, [&](const auto& impact) {
                const auto& by = impact.id.action.key;
                return impact.tick == tick && by.kind == body::BodyKind::Creature &&
                       by.id == attempt.creature && impact.id.target == attempt.target &&
                       (impact.defense == body::Defense::Parry ||
                        impact.defense == body::Defense::Perfect);
            });
            if (parried)
                threat.until += threat.until - tick;
            break;
        }
    }
}

ComponentCodec HunterAttacks::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes = (kMaxWatching + 1) * (1 + ComponentCodec::kRecordOverheadBytes);
    // One record for each player in a free camera, and one last record if the rule is off.
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const HunterAttacks*>(state);
        for (const auto id : own.m_watching)
            out.push_back({id, std::string(kYes)});
        if (!own.m_attack_players)
            out.push_back({kRuleEntity, std::string(kYes)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        const bool rule = !records.empty() && records.back().entity == kRuleEntity;
        if (records.size() > kMaxWatching + (rule ? 1 : 0)) {
            reason = "too many players in a free camera";
            return false;
        }
        for (const auto& record : records)
            if (record.entity == 0 || record.bytes != kYes) {
                reason = "unknown record about hunters";
                return false;
            }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<HunterAttacks*>(state);
            own.m_watching.clear();
            own.m_absent.clear();
            // A world from before this rule has no record, and gets the default.
            own.m_attack_players = true;
            for (const auto& record : records) {
                if (record.entity == kRuleEntity)
                    own.m_attack_players = false;
                else if (own.m_watching.size() < kMaxWatching)
                    own.m_watching.push_back(record.entity);
            }
        };
    return codec;
}

ComponentCodec HunterAttacks::StrikeWaitCodec() {
    // The striking animal can die before the player may be struck again. Keep the
    // generation (little endian) and remaining ticks only during that short interval.
    static_assert(kT.strike_gap_ticks <= 255);
    constexpr std::size_t size = 5;
    ComponentCodec codec;
    codec.id = "game.hunter_strikes";
    codec.version = 1;
    codec.state = this;
    codec.max_record_bytes =
        BodyHealthModule::kMaxPeople * (size + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& wait : static_cast<const HunterAttacks*>(state)->m_waits) {
            std::string bytes;
            for (int shift = 0; shift < 32; shift += 8)
                bytes.push_back(static_cast<char>((wait.key.generation >> shift) & 255u));
            bytes.push_back(static_cast<char>(wait.remaining));
            out.push_back({wait.key.id, std::move(bytes)});
        }
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (records.size() > BodyHealthModule::kMaxPeople) {
            reason = "too many players waiting between strikes";
            return false;
        }
        for (const auto& record : records)
            if (!record.entity || record.entity == kRuleEntity || record.bytes.size() != size ||
                !record.bytes.back() ||
                static_cast<unsigned char>(record.bytes.back()) > kT.strike_gap_ticks) {
                reason = "invalid wait between hunter strikes";
                return false;
            }
        return true;
    };
    codec.decode = [](void* state,
                      entt::registry&,
                      std::span<const ComponentRecord> records) noexcept {
        auto& own = *static_cast<HunterAttacks*>(state);
        own.m_waits.clear();
        for (const auto& record : records) {
            std::uint32_t generation = 0;
            for (std::size_t i = 0; i < 4; ++i)
                generation |= std::uint32_t{static_cast<unsigned char>(record.bytes[i])} << (8 * i);
            own.RecordWait({body::BodyKind::Avatar, record.entity, generation},
                           static_cast<unsigned char>(record.bytes.back()));
        }
    };
    return codec;
}

SessionModule HunterAttacks::Module() {
    SessionModule module;
    module.state = this;
    module.components = {Codec(), StrikeWaitCodec()};
    module.tasks = {{.id = "hunters.decide",
                     .phase = "Creatures",
                     .before = {"creatures.brain"},
                     .state = this,
                     .run =
                         [](void* state, const SessionTaskContext& context) {
                             static_cast<HunterAttacks*>(state)->Decide(context.session,
                                                                        context.tick);
                         }},
                    {.id = "hunters.after_step",
                     .phase = "Completion",
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<HunterAttacks*>(state)->AfterStep(context.session,
                                                                       context.tick);
                     }}};
    // The components hold all state, and a checkpoint already carries those.
    module.checkpoint = SessionModuleState{.version = 1,
                                           .max_bytes = 1,
                                           .state = this,
                                           .capture =
                                               [](const void*, std::string& bytes) {
                                                   bytes.clear();
                                                   return true;
                                               },
                                           .restore =
                                               [](void*, std::string_view bytes) {
                                                   return bytes.empty();
                                               }};
    auto rule = Command(this,
                        "hunters.attack_players",
                        "Choose whether hunting animals attack players in this world (1 or 0)",
                        false);
    rule.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        const auto attack = Choice(invocation);
        if (!attack)
            return {Commands::Status::InvalidInput, "Give 1 for yes or 0 for no"};
        static_cast<HunterAttacks*>(state)->SetAttackPlayers(*attack);
        return {Commands::Status::Ok,
                *attack ? "Hunters attack players" : "Hunters ignore players"};
    };
    // For a player alone in a world. Players of a shared world act through SessionActions,
    // which knows who asks.
    auto watch = Command(this,
                         "hunters.watching",
                         "Tell hunters to ignore a body whose player uses the free camera (1 or 0)",
                         true);
    watch.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        const auto watching = Choice(invocation);
        const float id = std::get<float>(invocation.arguments[0]);
        if (id != std::floor(id))
            return {Commands::Status::InvalidInput, "The body id is a whole number"};
        if (!watching)
            return {Commands::Status::InvalidInput, "Give 1 for yes or 0 for no"};
        return static_cast<HunterAttacks*>(state)->SetWatching(static_cast<std::uint64_t>(id),
                                                               *watching)
                   ? Commands::Result{Commands::Status::Ok, "Noted"}
                   : Commands::Result{Commands::Status::Failed, "Too many free cameras"};
    };
    module.commands = {std::move(rule), std::move(watch)};
    return module;
}

} // namespace Luminumbra::world
