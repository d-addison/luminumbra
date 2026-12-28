#include "BodyNeeds.h"

#include "../systems/PhysicsSystem.h"
#include "../systems/WeatherSystem.h"
#include "BodyHealth.h"
#include "GameSession.h"
#include "Hearths.h"
#include "LivingDanger.h"
#include "SessionAction.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace body = luminumbra::body;

constexpr std::uint64_t kSkyTicks = 15;
constexpr float kHead = 1.9f;      // above the feet: where the sky is measured
constexpr float kChest = 1.1f;     // above the feet: where a fire warms
constexpr float kFlameRise = 0.6f; // above the hearth, so its own stones do not block it
constexpr std::size_t kRecordBytes = 4 + 4 * 4;
// The record of the survival rule. It comes last, and no body has this id.
constexpr std::uint64_t kRuleEntity = std::numeric_limits<std::uint64_t>::max();
constexpr std::string_view kSurvivalRule = "\1";
// Command arguments are floats, which hold every whole number up to here.
constexpr float kMaxCommandId = 16'777'216.0f;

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

std::string Encode(const BodyNeedsRecord& person) {
    std::string bytes;
    bytes.reserve(kRecordBytes);
    for (const std::uint32_t value : {person.key.generation,
                                      person.needs.warmth,
                                      person.needs.wetness,
                                      person.needs.food,
                                      person.sky_open_milli})
        Put32(bytes, value);
    return bytes;
}

const char* Decode(const ComponentRecord& record, BodyNeedsRecord& person) {
    if (record.entity == 0)
        return "body id out of range";
    if (record.bytes.size() != kRecordBytes)
        return "wrong body needs record size";
    person.key = {body::BodyKind::Avatar, record.entity, Get32(record.bytes, 0)};
    person.needs = {Get32(record.bytes, 1), Get32(record.bytes, 2), Get32(record.bytes, 3)};
    person.sky_open_milli = Get32(record.bytes, 4);
    if (!BodyNeedsRules::Valid(person.needs) || person.sky_open_milli > 1000)
        return "body needs out of range";
    return nullptr;
}

std::uint32_t Raise(std::uint32_t value, std::uint32_t by, std::uint32_t limit) {
    return value >= limit ? value : value + (std::min)(by, limit - value);
}

std::uint32_t Lower(std::uint32_t value, std::uint32_t by, std::uint32_t limit) {
    return value <= limit ? value : value - (std::min)(by, value - limit);
}

// kRigUnit at `start` and above, falling evenly to `floor` at zero.
std::int32_t Ramp(std::uint32_t value, std::uint32_t start, std::int32_t floor) {
    if (value >= start)
        return body::kRigUnit;
    return floor + static_cast<std::int32_t>(std::int64_t{body::kRigUnit - floor} * value / start);
}

std::uint32_t DepthMm(float metres) {
    return static_cast<std::uint32_t>(std::floor(std::clamp(metres, 0.0f, 10.0f) * 1000.0f));
}

std::int64_t DistanceSquaredMm(const glm::vec3& a, const glm::vec3& b) {
    std::int64_t sum = 0;
    for (int axis = 0; axis < 3; ++axis) {
        const double metres = std::clamp(
            static_cast<double>(a[axis]) - static_cast<double>(b[axis]), -1'000.0, 1'000.0);
        const auto mm = static_cast<std::int64_t>(std::floor(metres * 1000.0 + 0.5));
        sum += mm * mm;
    }
    return sum;
}

void AdvanceSession(BodyNeedsModule& own, const SessionTaskContext& context) {
    GameSession& session = context.session;
    const auto* const health = session.Health();
    std::vector<BodyNeedsModule::Person> people;
    for (const auto& participant : session.BodyParticipants()) {
        if (participant.key.kind != body::BodyKind::Avatar)
            continue;
        const auto* const record = health ? health->Find(participant.key.id) : nullptr;
        const bool suspended = record && record->key == participant.key && record->suspended;
        if (const auto motion = session.BodyParticipantMotion(participant.key))
            people.push_back({participant.key,
                              glm::vec3(motion->position.x, motion->position.y, motion->position.z),
                              DepthMm(session.BodyWaterDepth(participant.key)),
                              suspended});
    }
    const auto* weather = session.GetWeatherSystem();
    const auto* physics = session.GetPhysicsSystem();
    own.Advance(context.tick,
                people,
                {.rain_milli =
                     [weather](const glm::vec3& at) {
                         const float rain =
                             weather ? weather->RainAt(Vec3(at.x, at.y, at.z)).total : 0.0f;
                         return static_cast<std::uint32_t>(
                             std::floor(std::clamp(rain, 0.0f, 1.0f) * 1000.0f));
                     },
                 .sky_open_milli =
                     [physics](const glm::vec3& at) {
                         return physics ? physics->sky_open_milli(at) : 1000;
                     },
                 .blocked =
                     [physics](const glm::vec3& from, const glm::vec3& to) {
                         return physics && physics->world_blocks(from, to);
                     }});
}

std::optional<std::uint64_t> BodyId(const Commands::Invocation& invocation) {
    const float id = std::get<float>(invocation.arguments[0]);
    return id == std::floor(id) ? std::optional(static_cast<std::uint64_t>(id)) : std::nullopt;
}

Commands::Result Report(const BodyNeedsModule& own, std::uint64_t id) {
    const auto* person = own.Find(id);
    if (!person)
        return {Commands::Status::Failed, "No such body has needs"};
    const auto percent = [](std::uint32_t value) {
        return std::to_string(value / (kFullNeed / 100)) + " %";
    };
    const auto condition =
        BodyNeedsRules::Condition(person->needs, BodyNeedsRules::Tuning(own.survival()));
    return {Commands::Status::Ok,
            "Body " + std::to_string(id) + ": warmth " + percent(person->needs.warmth) +
                ", wetness " + percent(person->needs.wetness) + ", food " +
                percent(person->needs.food) + ", open sky " +
                std::to_string(person->sky_open_milli / 10) + " %, speed " +
                percent(static_cast<std::uint32_t>(condition.speed_ppm)) + ", recovery " +
                percent(static_cast<std::uint32_t>(condition.recovery_ppm))};
}

Commands::Definition Command(BodyNeedsModule* own,
                             std::string name,
                             std::string description,
                             std::initializer_list<const char*> parts) {
    using Commands::ArgumentType;
    Commands::Definition command;
    command.name = std::move(name);
    command.description = std::move(description);
    command.arguments.push_back(
        {.name = "body", .type = ArgumentType::Float, .minimum = 1.0f, .maximum = kMaxCommandId});
    for (const char* part : parts)
        command.arguments.push_back(
            {.name = part, .type = ArgumentType::Float, .minimum = 0.0f, .maximum = 1.0f});
    command.authority = Commands::Authority::Authoritative;
    command.state = own;
    return command;
}

std::uint32_t Part(const Commands::Invocation& invocation, std::size_t index) {
    return static_cast<std::uint32_t>(std::floor(
        static_cast<double>(std::get<float>(invocation.arguments[index])) * kFullNeed + 0.5));
}

Commands::Definition EatCommand(BodyNeedsModule* own) {
    auto command = Command(own, "needs.eat", "Feed a body part of a full meal", {"amount"});
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& needs = *static_cast<BodyNeedsModule*>(state);
        const auto id = BodyId(invocation);
        if (!id)
            return {Commands::Status::InvalidInput, "The body id is a whole number"};
        if (needs.Find(*id) && !needs.Eat(*id, Part(invocation, 1)))
            return {Commands::Status::Failed, "There is nothing to eat or no room for it"};
        return Report(needs, *id);
    };
    return command;
}

Commands::Definition SetCommand(BodyNeedsModule* own) {
    auto command = Command(own,
                           "needs.set",
                           "Set the warmth, wetness and food of a body, each 0 to 1",
                           {"warmth", "wetness", "food"});
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& needs = *static_cast<BodyNeedsModule*>(state);
        const auto id = BodyId(invocation);
        if (!id)
            return {Commands::Status::InvalidInput, "The body id is a whole number"};
        (void)needs.Set(*id, {Part(invocation, 1), Part(invocation, 2), Part(invocation, 3)});
        return Report(needs, *id);
    };
    return command;
}

// For a player alone in a world. Players of a shared world act through SessionActions,
// which knows who asks.
Commands::Result EatHeld(GameSession* session, std::uint64_t tick) {
    std::optional<body::BodyKey> alone;
    if (session)
        for (const auto& participant : session->BodyParticipants())
            if (participant.key.kind == body::BodyKind::Avatar) {
                if (alone)
                    return {Commands::Status::Unavailable, "Several players are in this world"};
                alone = participant.key;
            }
    if (!alone)
        return {Commands::Status::Unavailable, "Nobody is here to eat"};
    switch (session->EatHeldItem(*alone, tick)) {
        case SessionActionResult::Done:
            return {Commands::Status::Ok, "Eaten"};
        case SessionActionResult::NothingHeld:
            return {Commands::Status::Failed, "There is nothing in your hand"};
        case SessionActionResult::NotFood:
            return {Commands::Status::Failed, "You cannot eat that"};
        case SessionActionResult::Spoiled:
            return {Commands::Status::Failed, "That food has spoiled"};
        case SessionActionResult::NotHungry:
            return {Commands::Status::Failed, "You are not hungry"};
        default:
            return {Commands::Status::Failed, "You cannot eat now"};
    }
}

Commands::Definition SurvivalCommand(BodyNeedsModule* own) {
    Commands::Definition command;
    command.name = "needs.survival";
    command.description = "Choose survival needs (1) or gentle ones (0) for this world";
    command.arguments.push_back({.name = "survival",
                                 .type = Commands::ArgumentType::Float,
                                 .minimum = 0.0f,
                                 .maximum = 1.0f});
    command.authority = Commands::Authority::Authoritative;
    command.state = own;
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        const float value = std::get<float>(invocation.arguments[0]);
        if (value != 0.0f && value != 1.0f)
            return {Commands::Status::InvalidInput, "Give 1 for survival or 0 for gentle"};
        static_cast<BodyNeedsModule*>(state)->SetSurvival(value == 1.0f);
        return {Commands::Status::Ok,
                value == 1.0f ? "Needs follow the survival rule" : "Needs are gentle"};
    };
    return command;
}

} // namespace

bool BodyNeedsRules::Valid(const BodyNeeds& needs) {
    return needs.warmth <= kFullNeed && needs.wetness <= kFullNeed && needs.food <= kFullNeed;
}

void BodyNeedsRules::Advance(BodyNeeds& needs, const BodySurroundings& around) {
    Advance(needs, around, kTuning);
}

void BodyNeedsRules::Advance(BodyNeeds& needs,
                             const BodySurroundings& around,
                             const BodyNeedsTuning& t) {
    const std::uint32_t rain = (std::min)(around.rain_milli, 1000u) *
                               (std::min)(around.sky_open_milli, 1000u) / 1000 *
                               t.rain_wet_per_tick / 1000;
    const std::uint32_t fire = (std::min)(around.fire_milli, 1000u);
    // A metre of water soaks everything; shallower water only wets what stands in it.
    const std::uint32_t soaked = (std::min)(around.water_mm, 1000u) * (kFullNeed / 1000);
    const std::uint32_t dry = t.fire_dry_per_tick * fire / 1000 + (rain ? 0 : t.air_dry_per_tick);
    needs.wetness = Lower(needs.wetness, dry, soaked);
    needs.wetness = Raise(needs.wetness, rain, kFullNeed);
    needs.wetness = Raise(needs.wetness, t.water_wet_per_tick, soaked);

    // Warmth moves toward the level that the wetness allows. A fire lifts that level.
    const std::uint64_t cold = std::uint64_t{kFullNeed - t.soaked_warmth} * needs.wetness /
                               kFullNeed * (1000 - fire) / 1000;
    const auto level = static_cast<std::uint32_t>(kFullNeed - cold);
    needs.warmth = Lower(needs.warmth, t.cooling_per_tick, level);
    needs.warmth =
        Raise(needs.warmth, t.warmth_per_tick + t.fire_warmth_per_tick * fire / 1000, level);

    needs.food = Lower(needs.food, t.hunger_per_tick, 0);
}

body::BodyCondition BodyNeedsRules::Condition(const BodyNeeds& needs) {
    return Condition(needs, kTuning);
}

body::BodyCondition BodyNeedsRules::Condition(const BodyNeeds& needs,
                                              const BodyNeedsTuning& tuning) {
    const std::uint32_t dryness = kFullNeed - needs.wetness / 1000 * tuning.wet_weight_milli;
    const std::uint32_t worst = (std::min)({needs.warmth, dryness, needs.food});
    return {.speed_ppm = Ramp(worst, tuning.slow, tuning.speed_floor_ppm),
            .recovery_ppm = Ramp(worst, tuning.tired, tuning.recovery_floor_ppm)};
}

std::uint32_t BodyNeedsRules::FireWarmth(std::uint32_t heat_milli,
                                         std::int64_t distance_squared_mm) {
    constexpr std::int64_t near_edge = kTuning.fire_near_mm * kTuning.fire_near_mm;
    constexpr std::int64_t far_edge = kTuning.fire_far_mm * kTuning.fire_far_mm;
    const std::int64_t left = far_edge - std::clamp(distance_squared_mm, near_edge, far_edge);
    return static_cast<std::uint32_t>((std::min)(heat_milli, 1000u) * left /
                                      (far_edge - near_edge));
}

BodyNeedsModule::BodyNeedsModule(const Hearths& hearths)
    : m_hearths(hearths) {
    // Restoring then never allocates.
    m_people.reserve(kMaxPeople);
}

bool BodyNeedsModule::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "Warmth and food could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

const BodyNeedsRecord* BodyNeedsModule::Find(std::uint64_t body_id) const {
    const auto found = std::ranges::find(
        m_people, body_id, [](const BodyNeedsRecord& person) { return person.key.id; });
    return found == m_people.end() ? nullptr : &*found;
}

BodyNeedsRecord* BodyNeedsModule::Mutable(std::uint64_t body_id) {
    return const_cast<BodyNeedsRecord*>(std::as_const(*this).Find(body_id));
}

bool BodyNeedsModule::Eat(std::uint64_t body_id, std::uint32_t food) {
    auto* person = Mutable(body_id);
    if (!person || food == 0 || person->needs.food == kFullNeed)
        return false;
    person->needs.food = Raise(person->needs.food, food, kFullNeed);
    return true;
}

bool BodyNeedsModule::Set(std::uint64_t body_id, const BodyNeeds& needs) {
    auto* person = Mutable(body_id);
    if (!person || !BodyNeedsRules::Valid(needs))
        return false;
    person->needs = needs;
    return true;
}

BodyNeedsRecord*
BodyNeedsModule::Admit(const body::BodyKey& key, std::span<const Person> people, bool& added) {
    added = false;
    if (auto* known = Mutable(key.id)) {
        if (known->key != key) {
            *known = {.key = key, .needs = {}};
            added = true;
        }
        return known;
    }
    if (m_people.size() == kMaxPeople) {
        // Forget someone who left. With everyone present, the newcomer has no needs.
        const auto gone = std::ranges::find_if(m_people, [&](const BodyNeedsRecord& person) {
            return std::ranges::find(people, person.key, &Person::key) == people.end();
        });
        if (gone == m_people.end())
            return nullptr;
        m_people.erase(gone);
    }
    added = true;
    const auto place = std::ranges::find_if(
        m_people, [&](const BodyNeedsRecord& person) { return person.key.id > key.id; });
    return &*m_people.insert(place, BodyNeedsRecord{.key = key, .needs = {}});
}

BodyNeedsModule::BodyNeedsModule(const Hearths& hearths, const LivingDanger& danger)
    : BodyNeedsModule(hearths) {
    m_danger = &danger;
}

std::uint32_t BodyNeedsModule::FireAt(const glm::vec3& feet, const Probe& probe) const {
    std::uint32_t warmth = 0;
    const auto feel = [&](const glm::vec3& fire, std::uint32_t heat_milli) {
        const std::uint32_t reach =
            BodyNeedsRules::FireWarmth(heat_milli, DistanceSquaredMm(fire, feet));
        // The ray last: only a fire that would warm more than the ones before costs one.
        if (reach > warmth && !probe.blocked(fire + glm::vec3(0.0f, kFlameRise, 0.0f),
                                             feet + glm::vec3(0.0f, kChest, 0.0f)))
            warmth = reach;
    };
    for (const auto& hearth : m_hearths.All())
        feel(hearth.Position(), Hearths::Rules().Read(hearth.bed).heat_milli);
    if (m_danger)
        for (const auto& fire : m_danger->Fires())
            feel(fire.position, fire.heat_milli);
    return warmth;
}

void BodyNeedsModule::Advance(std::uint64_t tick,
                              std::span<const Person> people,
                              const Probe& probe) {
    for (const auto& person : people) {
        if (person.suspended)
            continue;
        bool added = false;
        auto* record = Admit(person.key, people, added);
        if (!record)
            continue;
        const glm::vec3 head = person.feet + glm::vec3(0.0f, kHead, 0.0f);
        if (added || (tick + person.key.id) % kSkyTicks == 0)
            record->sky_open_milli = (std::min)(probe.sky_open_milli(head), 1000u);
        BodyNeedsRules::Advance(record->needs,
                                {.rain_milli = probe.rain_milli(head),
                                 .sky_open_milli = record->sky_open_milli,
                                 .water_mm = person.water_mm,
                                 .fire_milli = FireAt(person.feet, probe)},
                                BodyNeedsRules::Tuning(m_survival));
    }
}

ComponentCodec BodyNeedsModule::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes =
        (kMaxPeople + 1) * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        const auto& own = *static_cast<const BodyNeedsModule*>(state);
        for (const auto& person : own.m_people)
            out.push_back({person.key.id, Encode(person)});
        if (own.m_survival)
            out.push_back({kRuleEntity, std::string(kSurvivalRule)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (!records.empty() && records.back().entity == kRuleEntity) {
            if (records.back().bytes != kSurvivalRule) {
                reason = "unknown rule for body needs";
                return false;
            }
            records = records.first(records.size() - 1);
        }
        if (records.size() > kMaxPeople) {
            reason = "too many bodies with needs";
            return false;
        }
        for (const auto& record : records) {
            BodyNeedsRecord person;
            if (const char* refusal = Decode(record, person)) {
                reason = refusal;
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<BodyNeedsModule*>(state);
            own.m_people.clear();
            own.m_survival = !records.empty() && records.back().entity == kRuleEntity;
            if (own.m_survival)
                records = records.first(records.size() - 1);
            for (const auto& record : records) {
                BodyNeedsRecord person;
                if (own.m_people.size() < kMaxPeople && Decode(record, person) == nullptr)
                    own.m_people.push_back(person);
            }
        };
    return codec;
}

SessionModule BodyNeedsModule::Module() {
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.components = {Codec()};
    module.tasks = {// From the values as the last tick left them, so a restored world repeats it.
                    {.id = "needs.apply",
                     .phase = "Creatures",
                     .before = {"bodies.step"},
                     .state = this,
                     .run =
                         [](void* state, const SessionTaskContext& context) {
                             const auto& own = *static_cast<BodyNeedsModule*>(state);
                             const auto& tuning = BodyNeedsRules::Tuning(own.m_survival);
                             for (const auto& person : own.m_people)
                                 (void)context.session.SetBodyCondition(
                                     person.key, BodyNeedsRules::Condition(person.needs, tuning));
                         }},
                    // After the bodies, the weather and the fires of this tick are final.
                    {.id = "needs.advance",
                     .phase = "Completion",
                     .after = {"hearths.burn"},
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         AdvanceSession(*static_cast<BodyNeedsModule*>(state), context);
                     }}};
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        static_cast<BodyNeedsModule*>(state)->m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession&) noexcept {
        static_cast<BodyNeedsModule*>(state)->m_session = nullptr;
    };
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
    module.commands = {EatCommand(this), SetCommand(this), SurvivalCommand(this)};
    Commands::Definition eat;
    eat.name = "needs.eat_held";
    eat.description = "Eat the food in your hand";
    eat.authority = Commands::Authority::Authoritative;
    eat.state = this;
    eat.execute = [](void* state, const Commands::Invocation& call) {
        return EatHeld(static_cast<BodyNeedsModule*>(state)->m_session, call.tick);
    };
    module.commands.push_back(std::move(eat));
    return module;
}

} // namespace Luminumbra::world
