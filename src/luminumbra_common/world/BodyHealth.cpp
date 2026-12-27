#include "BodyHealth.h"

#include "../body/GroundActions.h"
#include "../core/Log.h"
#include "../game/BipedRoster.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "BodyNeeds.h"
#include "BodyPacks.h"
#include "GameSession.h"
#include "GroundObjectStore.h"
#include "Hearths.h"
#include "LooseProps.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;
using Millimetres3 = std::array<std::int32_t, 3>;

constexpr std::size_t kRecordWords = 16;
constexpr std::size_t kRecordBytes = 4 * kRecordWords;
// The record of the rule about players. It comes last, and no body has this id.
constexpr std::uint64_t kRuleEntity = std::numeric_limits<std::uint64_t>::max();
constexpr std::string_view kPlayersDoNotHurt = "\1";
// Command arguments are floats, which hold every whole number up to here.
constexpr float kMaxCommandId = 16'777'216.0f;

constexpr float kChest = 1.1f;     // above the feet: where a fire warms
constexpr float kFlameRise = 0.6f; // above the hearth, so its own stones do not block it
constexpr std::uint32_t kDeepWaterMm = 1'000;
constexpr std::int64_t kDropMm = 2'000; // the ground is this near to a body that rests on it
// Places on the ground kept free, so that a drop never fills the world.
constexpr std::size_t kSpareGroundObjects = 256;

// Twelve places in a circle, for a radius of 1000 mm.
constexpr auto kCircle = std::to_array<std::array<std::int32_t, 2>>({{1000, 0},
                                                                     {-1000, 0},
                                                                     {0, 1000},
                                                                     {0, -1000},
                                                                     {866, 500},
                                                                     {-866, -500},
                                                                     {-500, 866},
                                                                     {500, -866},
                                                                     {500, 866},
                                                                     {-500, -866},
                                                                     {-866, 500},
                                                                     {866, -500}});
// Clear of the stones and the flames, and still within the light.
constexpr std::array<std::int32_t, 2> kFireRings{1'900, 2'800};
constexpr std::array<std::int32_t, 3> kStartRings{1'500, 3'000, 5'000};
// Nobody returns nearer than this to any hearth.
constexpr std::int64_t kBurningMm = 1'500;
// A place follows the ground only this far up or down. A fire in a cave stays in its cave.
constexpr std::int32_t kStepMm = 1'500;

void Put32(std::string& bytes, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<char>(static_cast<unsigned char>(value >> shift)));
}

std::uint32_t Get32(std::string_view bytes, std::size_t index) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
        value |= std::uint32_t{static_cast<unsigned char>(bytes[index * 4 + i])} << (8 * i);
    return value;
}

std::string Encode(const BodyHealthRecord& person) {
    const auto& own = person.health;
    std::string bytes;
    bytes.reserve(kRecordBytes);
    for (const std::uint32_t value :
         {person.key.generation,
          own.health,
          own.leg_ticks,
          own.quiet_ticks,
          own.down_ticks,
          own.safe_ticks,
          static_cast<std::uint32_t>(own.last) | static_cast<std::uint32_t>(own.gear) << 8 |
              static_cast<std::uint32_t>(own.cost) << 16,
          static_cast<std::uint32_t>(person.start_mm[0]),
          static_cast<std::uint32_t>(person.start_mm[1]),
          static_cast<std::uint32_t>(person.start_mm[2]),
          person.fire,
          static_cast<std::uint32_t>(person.fire_mm[0]),
          static_cast<std::uint32_t>(person.fire_mm[1]),
          static_cast<std::uint32_t>(person.fire_mm[2]),
          person.rest_ticks,
          0u})
        Put32(bytes, value);
    return bytes;
}

const char* Decode(const ComponentRecord& record, BodyHealthRecord& person) {
    if (record.entity == 0)
        return "body id out of range";
    if (record.bytes.size() != kRecordBytes)
        return "wrong body health record size";
    const auto word = [&](std::size_t index) {
        return Get32(record.bytes, index);
    };
    const auto place = [&](std::size_t index) {
        return Millimetres3{static_cast<std::int32_t>(word(index)),
                            static_cast<std::int32_t>(word(index + 1)),
                            static_cast<std::int32_t>(word(index + 2))};
    };
    person.key = {body::BodyKind::Avatar, record.entity, word(0)};
    const std::uint32_t choices = word(6);
    if (choices >> 24 != 0 || word(15) != 0)
        return "unknown body health flags";
    person.health = {.health = word(1),
                     .leg_ticks = word(2),
                     .quiet_ticks = word(3),
                     .down_ticks = word(4),
                     .safe_ticks = word(5),
                     .last = static_cast<HurtBy>(choices & 255u),
                     .gear = static_cast<DeathGear>(choices >> 8 & 255u),
                     .cost = static_cast<DeathCost>(choices >> 16 & 255u)};
    person.start_mm = place(7);
    person.fire = word(10);
    person.fire_mm = place(11);
    person.rest_ticks = word(14);
    if (!BodyHealthRules::Valid(person.health) || person.fire > Hearths::kMaxHearths ||
        (person.fire == 0 && person.fire_mm != Millimetres3{}) ||
        person.rest_ticks > BodyHealthRules::kTuning.rest_ticks)
        return "body health out of range";
    return nullptr;
}

std::optional<Millimetres3> Whole(const std::array<std::int64_t, 3>& position) {
    Millimetres3 out{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (position[axis] < std::numeric_limits<std::int32_t>::min() ||
            position[axis] > std::numeric_limits<std::int32_t>::max())
            return std::nullopt;
        out[axis] = static_cast<std::int32_t>(position[axis]);
    }
    return out;
}

glm::vec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return {static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[2]) / 1000.0)};
}

template<typename A, typename B>
std::int64_t DistanceSquared(const A& a, const B& b) {
    std::int64_t sum = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const std::int64_t away = std::clamp<std::int64_t>(
            std::int64_t{a[axis]} - std::int64_t{b[axis]}, -1'000'000, 1'000'000);
        sum += away * away;
    }
    return sum;
}

// The hits, the landing and the needs of one body in the tick that just ended.
BodyHealthTick Events(std::span<const body::BodyImpact> impacts,
                      const body::BodyKey& key,
                      bool players_hurt,
                      std::uint64_t tick) {
    BodyHealthTick out;
    for (const auto& impact : impacts) {
        if (impact.tick != tick)
            continue;
        const auto& by = impact.id.action.key;
        const auto& target = impact.id.target;
        if (by == key &&
            (target.kind == body::BodyKind::Avatar || target.kind == body::BodyKind::Creature))
            out.struck_out = true;
        const bool player = by.kind == body::BodyKind::Avatar;
        if (target != key || (player && !players_hurt))
            continue;
        (player ? out.player_points : out.creature_points) += impact.damage;
        out.leg_hit = out.leg_hit || impact.leg_injury;
    }
    return out;
}

const GameSession::BodyParticipant* Participant(const GameSession& session,
                                                const body::BodyKey& key) {
    const auto all = session.BodyParticipants();
    const auto found = std::ranges::find(all, key, &GameSession::BodyParticipant::key);
    return found == all.end() ? nullptr : &*found;
}

// A body that waited keeps its last state, and that is no second landing.
bool Stepped(const GameSession& session, const body::BodyKey& key) {
    const auto& published = session.LastBodyStep().published;
    return std::ranges::find(published, key, &body::BodyPublication::key) != published.end();
}

std::int32_t Landing(const body::BodyProfile& profile, const body::BodyState& state) {
    body::GroundMemory ground;
    return body::ReadGround(profile, state, ground) ? ground.impact_mm_s : 0;
}

// Ground that holds what a body lets go of: under its feet, and not under water.
bool GearLands(GameSession& session, const body::BodyState& state) {
    const auto& at = state.position_mm;
    if (state.support.kind == body::SupportKind::None ||
        session.BodyWaterDepth(state.key) * 1000.0f >= static_cast<float>(kDeepWaterMm))
        return false;
    const auto ground = session.GroundBelowMm({at[0], at[1] + kDropMm / 2, at[2]});
    return ground && std::abs(at[1] - *ground) <= kDropMm;
}

template<std::size_t N>
void AddRings(const Millimetres3& centre,
              const std::array<std::int32_t, N>& radii,
              const Systems::SHIELD_WorldSystem* terrain,
              std::vector<Millimetres3>& places) {
    for (const std::int32_t radius : radii)
        for (const auto& [x, z] : kCircle) {
            Millimetres3 at{
                centre[0] + x * radius / 1000, centre[1], centre[2] + z * radius / 1000};
            const double ground =
                terrain
                    ? static_cast<double>(terrain->GetTerrainHeightAt(
                          static_cast<float>(at[0]) * 0.001f, static_cast<float>(at[2]) * 0.001f))
                    : std::numeric_limits<double>::quiet_NaN();
            if (std::isfinite(ground) && std::abs(ground * 1000.0 - centre[1]) <= kStepMm)
                at[1] = static_cast<std::int32_t>(std::ceil(ground * 1000.0));
            places.push_back(at);
        }
}

Commands::Definition
Command(BodyHealthModule* own, std::string name, std::string description, float maximum) {
    Commands::Definition command;
    command.name = std::move(name);
    command.description = std::move(description);
    command.arguments.push_back({.name = "value",
                                 .type = Commands::ArgumentType::Float,
                                 .minimum = 0.0f,
                                 .maximum = maximum});
    command.authority = Commands::Authority::Authoritative;
    command.state = own;
    return command;
}

Commands::Argument BodyArgument() {
    return {.name = "body",
            .type = Commands::ArgumentType::Float,
            .minimum = 1.0f,
            .maximum = kMaxCommandId};
}

Commands::Definition PlayersCommand(BodyHealthModule* own) {
    auto command = Command(own,
                           "health.players_hurt",
                           "Choose whether players can hurt each other in this world (1 or 0)",
                           1.0f);
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        const float value = std::get<float>(invocation.arguments[0]);
        if (value != 0.0f && value != 1.0f)
            return {Commands::Status::InvalidInput, "Give 1 for yes or 0 for no"};
        static_cast<BodyHealthModule*>(state)->SetPlayersHurt(value == 1.0f);
        return {Commands::Status::Ok,
                value == 1.0f ? "Players can hurt each other" : "Players cannot hurt each other"};
    };
    return command;
}

// For a player alone in a world. Players of a shared world act through SessionActions,
// which knows who asks.
Commands::Definition CostCommand(BodyHealthModule* own) {
    auto command = Command(own,
                           "health.death_cost",
                           "What your death costs: 0 drops your gear, 1 keeps it, 2 loses it",
                           static_cast<float>(kDeathCosts - 1));
    command.arguments.insert(command.arguments.begin(), BodyArgument());
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& health = *static_cast<BodyHealthModule*>(state);
        const auto id = static_cast<std::uint64_t>(std::get<float>(invocation.arguments[0]));
        const float value = std::get<float>(invocation.arguments[1]);
        if (value != std::floor(value))
            return {Commands::Status::InvalidInput, "Give 0, 1 or 2"};
        return health.Choose(id, static_cast<DeathCost>(value))
                   ? Commands::Result{Commands::Status::Ok, "Chosen"}
                   : Commands::Result{Commands::Status::Failed, "You cannot choose this now"};
    };
    return command;
}

Commands::Definition SetCommand(BodyHealthModule* own) {
    auto command = Command(own, "health.set", "Set the health of a body, above 0 up to 1", 1.0f);
    command.arguments.insert(command.arguments.begin(), BodyArgument());
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& own_state = *static_cast<BodyHealthModule*>(state);
        const auto id = static_cast<std::uint64_t>(std::get<float>(invocation.arguments[0]));
        BodyHealth health;
        if (const auto* person = own_state.Find(id))
            health.cost = person->health.cost;
        health.health = static_cast<std::uint32_t>(std::floor(
            static_cast<double>(std::get<float>(invocation.arguments[1])) * kFullHealth));
        return own_state.Set(id, health)
                   ? Commands::Result{Commands::Status::Ok, "Health is set"}
                   : Commands::Result{Commands::Status::Failed, "No such body, or no such health"};
    };
    return command;
}

} // namespace

bool BodyHealthRules::Valid(const BodyHealth& own) {
    const auto& t = kTuning;
    return own.health <= kFullHealth && own.leg_ticks <= t.leg_ticks &&
           own.quiet_ticks <= t.quiet_ticks && own.down_ticks <= t.down_ticks &&
           own.safe_ticks <= t.safe_ticks && (own.health == 0) == own.down() &&
           own.last <= HurtBy::Creature && own.gear <= DeathGear::Landing &&
           (own.gear == DeathGear::Settled || own.down()) && own.cost <= DeathCost::Lose;
}

std::uint32_t BodyHealthRules::FallLoss(std::int32_t landing_mm_s) {
    const auto& t = kTuning;
    if (landing_mm_s < t.fall_from_mm_s)
        return 0;
    const std::int64_t above = (std::min)(landing_mm_s, t.fall_deadly_mm_s) - t.fall_from_mm_s;
    return t.fall_least +
           static_cast<std::uint32_t>(std::int64_t{kFullHealth - t.fall_least} * above /
                                      (t.fall_deadly_mm_s - t.fall_from_mm_s));
}

bool BodyHealthRules::Advance(BodyHealth& own, const BodyHealthTick& tick) {
    const auto& t = kTuning;
    if (own.down()) {
        own.down_ticks = (std::max)(own.down_ticks - 1, 1u);
        return false;
    }
    const std::uint32_t rest = tick.resting ? t.rest_factor : 1;
    own.leg_ticks -= (std::min)(own.leg_ticks, rest);
    if (own.safe_ticks != 0) {
        own.safe_ticks = tick.struck_out ? 0 : own.safe_ticks - 1;
        own.quiet_ticks = (std::min)(own.quiet_ticks + 1, t.quiet_ticks);
        return false;
    }
    const std::uint64_t player = std::uint64_t{tick.player_points} * t.per_point;
    const std::uint64_t creature = std::uint64_t{tick.creature_points} * t.per_point;
    const std::uint64_t fall = FallLoss(tick.landing_mm_s);
    if (const std::uint64_t loss = player + creature + fall) {
        own.quiet_ticks = 0;
        own.last = creature >= (std::max)(player, fall) ? HurtBy::Creature
                   : player >= fall                     ? HurtBy::Player
                                                        : HurtBy::Fall;
        if (tick.leg_hit || tick.landing_mm_s >= t.fall_leg_mm_s)
            own.leg_ticks = t.leg_ticks;
        own.health -= static_cast<std::uint32_t>((std::min)(loss, std::uint64_t{own.health}));
        if (own.health != 0)
            return false;
        own.leg_ticks = 0;
        own.down_ticks = t.down_ticks;
        own.gear = DeathGear::Waiting;
        return true;
    }
    own.quiet_ticks = (std::min)(own.quiet_ticks + 1, t.quiet_ticks);
    if (own.quiet_ticks == t.quiet_ticks)
        own.health += (std::min)(kFullHealth - own.health,
                                 t.heal_per_tick * rest / (tick.needy ? t.needy_divisor : 1));
    return false;
}

void BodyHealthRules::Return(BodyHealth& own) {
    own = {.safe_ticks = kTuning.safe_ticks, .last = own.last, .cost = own.cost};
}

body::BodyCondition BodyHealthRules::Condition(const BodyHealth& own,
                                               const body::BodyCondition& base) {
    auto out = base;
    if (own.leg_ticks != 0)
        out.speed_ppm = (std::min)(out.speed_ppm, kTuning.leg_speed_ppm);
    if (own.health < kTuning.weak)
        out.speed_ppm = (std::min)(out.speed_ppm, kTuning.weak_speed_ppm);
    if (own.down())
        out = {.speed_ppm = 0, .recovery_ppm = 0, .down = true};
    return out;
}

BodyHealthModule::BodyHealthModule(const Hearths& hearths, BodyNeedsModule& needs)
    : m_hearths(hearths)
    , m_needs(needs) {
    // Restoring then never allocates.
    m_people.reserve(kMaxPeople);
}

bool BodyHealthModule::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error =
            "Health could not join the session (" + std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

const BodyHealthRecord* BodyHealthModule::Find(std::uint64_t body_id) const {
    const auto found = std::ranges::find(
        m_people, body_id, [](const BodyHealthRecord& person) { return person.key.id; });
    return found == m_people.end() ? nullptr : &*found;
}

bool BodyHealthModule::WouldDie(const body::BodyProfile& profile,
                                const body::BodyState& state,
                                std::span<const body::BodyImpact> impacts) const {
    if (state.key.kind != body::BodyKind::Avatar)
        return false;
    const auto* person = Find(state.key.id);
    auto health = person && person->key == state.key ? person->health : BodyHealth{};
    auto events = Events(impacts, state.key, m_players_hurt, state.tick);
    events.landing_mm_s = Landing(profile, state);
    return BodyHealthRules::Advance(health, events);
}

BodyHealthRecord* BodyHealthModule::Mutable(std::uint64_t body_id) {
    return const_cast<BodyHealthRecord*>(std::as_const(*this).Find(body_id));
}

bool BodyHealthModule::Choose(std::uint64_t body_id, DeathCost cost) {
    auto* person = Mutable(body_id);
    if (!person || person->health.down() || cost > DeathCost::Lose)
        return false;
    person->health.cost = cost;
    return true;
}

bool BodyHealthModule::Set(std::uint64_t body_id, const BodyHealth& health) {
    auto* person = Mutable(body_id);
    if (!person || !BodyHealthRules::Valid(health))
        return false;
    person->health = health;
    return true;
}

BodyHealthRecord* BodyHealthModule::Admit(const body::BodyKey& key, const GameSession& session) {
    auto* known = Mutable(key.id);
    if (known && known->key == key)
        return known;
    const auto* entry = session.BodyRoster().Find(key);
    const auto start = entry ? Whole(entry->ledger.state().position_mm) : std::nullopt;
    if (!start)
        return nullptr;
    const BodyHealthRecord fresh{.key = key, .start_mm = *start};
    if (known) {
        *known = fresh;
        return known;
    }
    if (m_people.size() == kMaxPeople) {
        // Forget someone who left. With everyone present, nothing hurts the newcomer.
        const auto gone = std::ranges::find_if(m_people, [&](const BodyHealthRecord& person) {
            return !Participant(session, person.key);
        });
        if (gone == m_people.end())
            return nullptr;
        m_people.erase(gone);
    }
    const auto place = std::ranges::find_if(
        m_people, [&](const BodyHealthRecord& person) { return person.key.id > key.id; });
    return &*m_people.insert(place, fresh);
}

bool BodyHealthModule::Rest(BodyHealthRecord& person, GameSession& session) const {
    const auto& t = BodyHealthRules::kTuning;
    const auto& state = session.BodyRoster().Find(person.key)->ledger.state();
    const auto* physics = session.GetPhysicsSystem();
    const Hearth* nearest = nullptr;
    std::int64_t reach = t.rest_reach_mm * t.rest_reach_mm;
    const bool still = std::abs(state.velocity_mm_s[0]) < t.rest_speed_mm_s &&
                       std::abs(state.velocity_mm_s[2]) < t.rest_speed_mm_s &&
                       state.support.kind != body::SupportKind::None;
    if (still && !person.health.down())
        for (const auto& hearth : m_hearths.All()) {
            const auto away = DistanceSquared(hearth.position_mm, state.position_mm);
            if (away < reach && Hearths::Rules().Read(hearth.bed).heat_milli != 0 &&
                !(physics && physics->world_blocks(
                                 hearth.Position() + glm::vec3(0.0f, kFlameRise, 0.0f),
                                 Metres(state.position_mm) + glm::vec3(0.0f, kChest, 0.0f)))) {
                reach = away;
                nearest = &hearth;
            }
        }
    person.rest_ticks = nearest ? (std::min)(person.rest_ticks + 1, t.rest_ticks) : 0;
    if (person.rest_ticks < t.rest_ticks)
        return false;
    person.fire = nearest->id;
    person.fire_mm = nearest->position_mm;
    return true;
}

void BodyHealthModule::Apply(GameSession& session) {
    for (auto& person : m_people) {
        const auto* needs = m_needs.Find(person.key.id);
        const auto base = needs && needs->key == person.key
                              ? BodyNeedsRules::Condition(
                                    needs->needs, BodyNeedsRules::Tuning(m_needs.survival()))
                              : body::BodyCondition{};
        if (session.SetBodyCondition(person.key, BodyHealthRules::Condition(person.health, base)) &&
            person.health.gear == DeathGear::Landing)
            SettleGear(person, session);
    }
}

// The hand first, because only a body step empties it. The pack follows once the hand is free.
void BodyHealthModule::SettleGear(BodyHealthRecord& person, GameSession& session) const {
    const auto* entry = session.BodyRoster().Find(person.key);
    if (!entry)
        return;
    const bool lose = person.health.cost == DeathCost::Lose;
    const auto at = entry->ledger.state().position_mm;
    const bool room =
        session.GetGroundObjects().size() + kSpareGroundObjects < GroundObjectStore::kMaxObjects &&
        session.GroundTakesObjects(at);
    if (session.HeldItemOf(person.key) && (lose || room)) {
        GameSession::SpentItem then;
        if (!lose)
            then = [&session, at, id = person.key.id](const GroundObject& item) {
                auto object = item;
                object.x_mm = at[0];
                object.y_mm = at[1];
                object.z_mm = at[2];
                if (!session.ReturnGroundObject(object) &&
                    !(session.Packs() && session.Packs()->Collect(id, item)))
                    LUMINUMBRA_CORE_ERROR(
                        "The item {} of body {} fits neither the ground nor its pack.",
                        item.id,
                        id);
            };
        (void)session.SpendHeldItem(person.key, std::move(then));
        return;
    }
    if (auto* const packs = session.Packs()) {
        if (lose)
            (void)packs->Set(person.key.id, Containers::MakeStore(BodyPacks::kPlaces, 0, 0));
        else
            packs->PutDown(person.key.id, Metres(at));
    }
    person.health.gear = DeathGear::Settled;
}

void BodyHealthModule::BringBack(BodyHealthRecord& person, GameSession& session) {
    std::vector<Millimetres3> places;
    const auto* terrain = session.GetWorldSystem();
    if (const auto* fire = m_hearths.Find(person.fire); fire && fire->position_mm == person.fire_mm)
        AddRings(person.fire_mm, kFireRings, terrain, places);
    places.push_back(person.start_mm);
    AddRings(person.start_mm, kStartRings, terrain, places);
    std::erase_if(places, [&](const Millimetres3& place) {
        return std::ranges::any_of(m_hearths.All(), [&](const Hearth& hearth) {
            return DistanceSquared(hearth.position_mm, place) < kBurningMm * kBurningMm;
        });
    });
    if (!session.ReturnBody(person.key, places)) {
        person.health.down_ticks = BodyHealthRules::kTuning.retry_ticks;
        return;
    }
    BodyHealthRules::Return(person.health);
    if (const auto* needs = m_needs.Find(person.key.id)) {
        auto better = needs->needs;
        better.warmth = (std::max)(better.warmth, kFullNeed / 2);
        better.wetness = (std::min)(better.wetness, kFullNeed / 2);
        better.food = (std::max)(better.food, kFullNeed / 2);
        (void)m_needs.Set(person.key.id, better);
    }
}

void BodyHealthModule::Advance(GameSession& session, std::uint64_t tick) {
    std::vector<std::uint64_t> returning;
    for (const auto& participant : session.BodyParticipants()) {
        const auto* entry = participant.key.kind == body::BodyKind::Avatar
                                ? session.BodyRoster().Find(participant.key)
                                : nullptr;
        auto* person = entry ? Admit(participant.key, session) : nullptr;
        if (!person)
            continue;
        const auto& state = entry->ledger.state();
        const bool stepped = Stepped(session, person->key);
        auto events = Events(session.BodyCombat().impacts, person->key, m_players_hurt, tick);
        if (stepped && participant.biped)
            events.landing_mm_s = Landing(*participant.biped->profile, state);
        events.resting = Rest(*person, session);
        if (const auto* needs = m_needs.Find(person->key.id))
            events.needy =
                BodyNeedsRules::Condition(needs->needs, BodyNeedsRules::Tuning(m_needs.survival()))
                    .recovery_ppm < body::kRigUnit;
        if (BodyHealthRules::Advance(person->health, events)) {
            if (auto* const props = session.Props())
                props->Drop(person->key.id);
            if (person->health.cost == DeathCost::Keep)
                person->health.gear = DeathGear::Settled;
        }
        if (person->health.gear == DeathGear::Waiting &&
            (person->health.cost == DeathCost::Lose || (stepped && GearLands(session, state))))
            person->health.gear = DeathGear::Landing;
        if (person->health.down_ticks == 1)
            returning.push_back(person->key.id);
    }
    // Last, because looking for a place replaces the view of the ground that the rest reads.
    std::ranges::sort(returning);
    for (const auto id : returning)
        BringBack(*Mutable(id), session);
}

ComponentCodec BodyHealthModule::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes =
        (kMaxPeople + 1) * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const BodyHealthModule*>(state);
        for (const auto& person : own.m_people)
            out.push_back({person.key.id, Encode(person)});
        if (!own.m_players_hurt)
            out.push_back({kRuleEntity, std::string(kPlayersDoNotHurt)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (!records.empty() && records.back().entity == kRuleEntity) {
            if (records.back().bytes != kPlayersDoNotHurt) {
                reason = "unknown rule for body health";
                return false;
            }
            records = records.first(records.size() - 1);
        }
        if (records.size() > kMaxPeople) {
            reason = "too many bodies with health";
            return false;
        }
        for (const auto& record : records) {
            BodyHealthRecord person;
            if (const char* refusal = Decode(record, person)) {
                reason = refusal;
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<BodyHealthModule*>(state);
            own.m_people.clear();
            // A world from before this rule has no record, and gets the default.
            own.m_players_hurt = records.empty() || records.back().entity != kRuleEntity;
            if (!own.m_players_hurt)
                records = records.first(records.size() - 1);
            for (const auto& record : records) {
                BodyHealthRecord person;
                if (own.m_people.size() < kMaxPeople && Decode(record, person) == nullptr)
                    own.m_people.push_back(person);
            }
        };
    return codec;
}

SessionModule BodyHealthModule::Module() {
    SessionModule module;
    module.state = this;
    module.components = {Codec()};
    module.tasks = {// From the values as the last tick left them, so a restored world repeats it.
                    {.id = "health.apply",
                     .phase = "Creatures",
                     .after = {"needs.apply"},
                     .before = {"bodies.step"},
                     .state = this,
                     .run =
                         [](void* state, const SessionTaskContext& context) {
                             static_cast<BodyHealthModule*>(state)->Apply(context.session);
                         }},
                    // After the needs, which read the ground that a return replaces.
                    {.id = "health.advance",
                     .phase = "Completion",
                     .after = {"needs.advance"},
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<BodyHealthModule*>(state)->Advance(context.session,
                                                                        context.tick);
                     }}};
    // The component holds all state, and a checkpoint already carries that.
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
    module.commands = {PlayersCommand(this), CostCommand(this), SetCommand(this)};
    return module;
}

} // namespace Luminumbra::world
