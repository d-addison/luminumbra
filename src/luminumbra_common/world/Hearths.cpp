#include "Hearths.h"

#include "../systems/PhysicsSystem.h"
#include "../systems/WeatherSystem.h"
#include "../systems/WindFieldSystem.h"
#include "GameSession.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace sim = luminumbra::sim;
using Components::FuelBedState;
using Components::FuelLog;
using Components::FuelLogFire;

constexpr std::int32_t kMaxCoordinateMm = 2'000'000'000;
constexpr float kMaxCoordinate = 2'000'000.0f; // metres
constexpr std::uint32_t kMaxWindCmS = 100'000;
constexpr std::size_t kRecordBytes = 3 * 4 + 3 * 4                   // site and weather
                                     + Components::kFuelBedSlots * 9 // logs in the bed
                                     + 4 + 1 + 8                     // embers, ash, changes
                                     + kWoodpileLogs * 8;

void Put(std::string& bytes, std::uint64_t value, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i)
        bytes.push_back(static_cast<char>(static_cast<unsigned char>(value >> (8 * i))));
}

std::uint64_t Get(std::string_view bytes, std::size_t& at, std::size_t size) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i)
        value |= std::uint64_t{static_cast<unsigned char>(bytes[at + i])} << (8 * i);
    at += size;
    return value;
}

std::uint32_t Get32(std::string_view bytes, std::size_t& at) {
    return static_cast<std::uint32_t>(Get(bytes, at, 4));
}

std::string Encode(const Hearth& hearth) {
    std::string bytes;
    bytes.reserve(kRecordBytes);
    for (const auto axis : hearth.position_mm)
        Put(bytes, static_cast<std::uint32_t>(axis), 4);
    Put(bytes, hearth.weather.rain_milli, 4);
    Put(bytes, hearth.weather.sky_open_milli, 4);
    Put(bytes, hearth.weather.wind_cm_s, 4);
    for (const auto& slot : hearth.bed.slots) {
        Put(bytes, slot.log.fuel, 4);
        Put(bytes, slot.log.moisture, 4);
        Put(bytes, static_cast<std::uint8_t>(slot.fire), 1);
    }
    Put(bytes, hearth.bed.embers, 4);
    Put(bytes, hearth.bed.ash ? 1 : 0, 1);
    Put(bytes, hearth.bed.transitions, 8);
    for (const auto& log : hearth.pile) {
        Put(bytes, log.fuel, 4);
        Put(bytes, log.moisture, 4);
    }
    return bytes;
}

// Refuses every record that a running world could not have written.
const char* Decode(const ComponentRecord& record, Hearth& hearth) {
    if (record.entity == 0 || record.entity > Hearths::kMaxHearths)
        return "hearth id out of range";
    if (record.bytes.size() != kRecordBytes)
        return "wrong hearth record size";
    const std::string_view bytes = record.bytes;
    std::size_t at = 0;
    hearth.id = static_cast<std::uint32_t>(record.entity);
    for (auto& axis : hearth.position_mm) {
        axis = static_cast<std::int32_t>(Get32(bytes, at));
        if (axis < -kMaxCoordinateMm || axis > kMaxCoordinateMm)
            return "hearth position out of range";
    }
    hearth.weather.rain_milli = Get32(bytes, at);
    hearth.weather.sky_open_milli = Get32(bytes, at);
    hearth.weather.wind_cm_s = Get32(bytes, at);
    if (hearth.weather.rain_milli > 1000 || hearth.weather.sky_open_milli > 1000 ||
        hearth.weather.wind_cm_s > kMaxWindCmS)
        return "hearth weather out of range";
    for (auto& slot : hearth.bed.slots) {
        slot.log.fuel = Get32(bytes, at);
        slot.log.moisture = Get32(bytes, at);
        slot.fire = static_cast<FuelLogFire>(Get(bytes, at, 1));
    }
    hearth.bed.embers = Get32(bytes, at);
    const auto ash = Get(bytes, at, 1);
    if (ash > 1)
        return "hearth ash flag is not 0 or 1";
    hearth.bed.ash = ash == 1;
    hearth.bed.transitions = Get(bytes, at, 8);
    if (!Hearths::Rules().Valid(hearth.bed))
        return "impossible fuel bed";
    bool ended = false;
    for (auto& log : hearth.pile) {
        log.fuel = Get32(bytes, at);
        log.moisture = Get32(bytes, at);
        if (log.fuel == 0 ? log.moisture != 0
                          : ended || log.fuel > Hearths::Rules().Tuning().log_fuel ||
                                log.moisture > Components::kSoakedMoisture)
            return "impossible woodpile";
        ended = ended || log.fuel == 0;
    }
    return nullptr;
}

HearthWeatherSpan SampleWeather(const GameSession& session, const glm::vec3& at) {
    const Vec3 position(at.x, at.y, at.z);
    const auto* weather = session.GetWeatherSystem();
    const std::uint32_t rain = weather ? HearthRain(*weather, at) : 0;
    Vec2 wind(0.0f);
    if (session.ActiveRegionsEnabled())
        wind = session.SampleRegionalWind(position, Systems::WindLayer::Ground);
    else if (const auto* field = session.GetWindFieldSystem())
        wind = field->SampleWind(position, Systems::WindLayer::Ground);
    const auto fixed = sim::QuantizeFuelBedEnvironment(0.0f, 1.0f, glm::vec2(wind.x, wind.y));
    return {rain, fixed.wind_cm_s, 1};
}

using Action = HearthResult (Hearths::*)(std::uint32_t);

Commands::Result Report(const Hearths& hearths, const HearthResult& result) {
    if (!result.ok())
        return {Commands::Status::Failed, std::string(HearthRefusalText(result))};
    std::string text = "Hearth " + std::to_string(result.id);
    if (const Hearth* hearth = hearths.Find(result.id))
        text += ": " + std::string(FuelBedStateText(Hearths::Rules().StateOf(hearth->bed))) + ", " +
                std::to_string(hearth->PileLogs()) + " logs beside it";
    else
        text += " removed";
    return {Commands::Status::Ok, std::move(text)};
}

template<Action Act>
Commands::Result Execute(void* state, const Commands::Invocation& invocation) {
    auto& hearths = *static_cast<Hearths*>(state);
    const float id = std::get<float>(invocation.arguments[0]);
    if (id != std::floor(id))
        return {Commands::Status::InvalidInput, "The hearth id is a whole number"};
    return Report(hearths, (hearths.*Act)(static_cast<std::uint32_t>(id)));
}

template<Action Act>
Commands::Definition ActionCommand(Hearths* hearths, std::string name, std::string description) {
    Commands::Definition command;
    command.name = std::move(name);
    command.description = std::move(description);
    command.arguments = {{.name = "id",
                          .type = Commands::ArgumentType::Float,
                          .minimum = 1.0f,
                          .maximum = static_cast<float>(Hearths::kMaxHearths)}};
    command.authority = Commands::Authority::Authoritative;
    command.state = hearths;
    command.execute = &Execute<Act>;
    return command;
}

// In the order of HearthAction.
constexpr std::array<const char*, 4> kActionNames{"add", "take", "light", "put_out"};

Commands::Definition TendCommand(Hearths* hearths) {
    using Commands::ArgumentType;
    Commands::Definition command;
    command.name = "hearth.tend";
    command.description = "Tend the hearth that stands at a place, in millimetres";
    command.arguments = {{.name = "id",
                          .type = ArgumentType::Float,
                          .minimum = 1.0f,
                          .maximum = static_cast<float>(Hearths::kMaxHearths)},
                         {.name = "action",
                          .type = ArgumentType::Enum,
                          .choices = {kActionNames.begin(), kActionNames.end()}}};
    for (const char* axis : {"x_mm", "y_mm", "z_mm"})
        command.arguments.push_back({.name = axis,
                                     .type = ArgumentType::Float,
                                     .minimum = -static_cast<float>(kMaxCoordinateMm),
                                     .maximum = static_cast<float>(kMaxCoordinateMm)});
    command.authority = Commands::Authority::Authoritative;
    command.state = hearths;
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& own = *static_cast<Hearths*>(state);
        const auto number = [&](std::size_t i) {
            return std::get<float>(invocation.arguments[i]);
        };
        const float id = number(0);
        if (id != std::floor(id))
            return {Commands::Status::InvalidInput, "The hearth id is a whole number"};
        const auto name =
            std::ranges::find(kActionNames, std::get<std::string>(invocation.arguments[1]));
        return Report(own,
                      own.Tend(static_cast<std::uint32_t>(id),
                               static_cast<HearthAction>(std::distance(kActionNames.begin(), name)),
                               glm::vec3(number(2), number(3), number(4)) * 0.001f));
    };
    return command;
}

Commands::Definition PlaceCommand(Hearths* hearths) {
    using Commands::ArgumentType;
    Commands::Definition command;
    command.name = "hearth.place";
    command.description = "Place a hearth with dry logs beside it";
    for (const char* axis : {"x", "y", "z"})
        command.arguments.push_back({.name = axis,
                                     .type = ArgumentType::Float,
                                     .minimum = -kMaxCoordinate,
                                     .maximum = kMaxCoordinate});
    command.arguments.push_back({.name = "sky_open",
                                 .type = ArgumentType::Float,
                                 .optional = true,
                                 .minimum = 0.0f,
                                 .maximum = 1.0f});
    command.arguments.push_back({.name = "logs",
                                 .type = ArgumentType::Float,
                                 .optional = true,
                                 .minimum = 0.0f,
                                 .maximum = static_cast<float>(kWoodpileLogs)});
    command.authority = Commands::Authority::Authoritative;
    command.state = hearths;
    command.execute = [](void* state, const Commands::Invocation& invocation) -> Commands::Result {
        auto& own = *static_cast<Hearths*>(state);
        const auto number = [&](std::size_t i, float fallback) {
            return i < invocation.arguments.size() ? std::get<float>(invocation.arguments[i])
                                                   : fallback;
        };
        const auto sky = sim::QuantizeFuelBedEnvironment(0.0f, number(3, 1.0f), glm::vec2(0.0f));
        const glm::vec3 at{number(0, 0.0f), number(1, 0.0f), number(2, 0.0f)};
        const auto logs = static_cast<std::size_t>(number(4, 6.0f));
        return Report(own,
                      invocation.arguments.size() < 4 ? own.PlaceMeasured(at, logs)
                                                      : own.Place(at, sky.sky_open_milli, logs));
    };
    return command;
}

HearthResult FromBed(const sim::FuelBedResult& result, std::uint32_t id) {
    return {result.ok() ? HearthRefusal::None : HearthRefusal::Bed, result.refusal, id};
}

} // namespace

std::uint32_t HearthRain(const Systems::WeatherSystem& weather, const glm::vec3& at) {
    const auto rain = weather.RainAt(Vec3(at.x, at.y, at.z));
    const auto milli = [](float value) {
        return sim::QuantizeFuelBedEnvironment(value, 0.0f, glm::vec2(0.0f)).rain_milli;
    };
    const std::uint32_t heavy = Hearths::Rules().Tuning().heavy_rain_milli;
    const std::uint32_t total = milli(rain.total);
    return milli(rain.sustained) >= heavy ? total : (std::min)(total, heavy - 1);
}

glm::vec3 Hearth::Position() const {
    return glm::vec3(static_cast<float>(position_mm[0]),
                     static_cast<float>(position_mm[1]),
                     static_cast<float>(position_mm[2])) /
           1000.0f;
}

std::size_t Hearth::PileLogs() const {
    return static_cast<std::size_t>(
        std::ranges::count_if(pile, [](const FuelLog& log) { return log.fuel != 0; }));
}

std::string
HearthTendCommand(std::uint32_t id, HearthAction action, const std::array<std::int32_t, 3>& at_mm) {
    std::string line = "hearth.tend " + std::to_string(id) + ' ' +
                       kActionNames.at(static_cast<std::size_t>(action));
    for (const auto mm : at_mm)
        line += ' ' + std::to_string(mm);
    return line;
}

std::string_view HearthRefusalText(const HearthResult& result) {
    using Bed = sim::FuelBedRefusal;
    switch (result.refusal) {
        case HearthRefusal::None:
            return "";
        case HearthRefusal::NoHearth:
            return "There is no such hearth";
        case HearthRefusal::InvalidSite:
            return "A hearth cannot stand there";
        case HearthRefusal::TooMany:
            return "There are too many hearths";
        case HearthRefusal::PileEmpty:
            return "There is no wood left";
        case HearthRefusal::PileFull:
            return "The woodpile is full";
        case HearthRefusal::NothingToTake:
            return "There is no log to take back";
        case HearthRefusal::Bed:
            break;
    }
    switch (result.bed) {
        case Bed::BedFull:
            return "The hearth is full";
        case Bed::LogBurning:
            return "The log is burning";
        case Bed::NoWood:
            return "There is no wood in the hearth";
        case Bed::WoodWet:
            return "The wood is soaked";
        case Bed::AlreadyBurning:
            return "The fire is already burning";
        case Bed::NotBurning:
            return "The fire is not burning";
        default:
            return "That does not work";
    }
}

std::string_view FuelBedStateText(FuelBedState state) {
    switch (state) {
        case FuelBedState::Cold:
            return "cold";
        case FuelBedState::Laid:
            return "laid";
        case FuelBedState::Burning:
            return "burning";
        case FuelBedState::Embers:
            return "embers";
        case FuelBedState::Wet:
            return "wet";
        case FuelBedState::BurntOut:
            return "burnt out";
        default:
            return "unknown";
    }
}

Hearths::Hearths() {
    m_hearths.reserve(kMaxHearths);
}

const sim::FuelBedRules& Hearths::Rules() {
    static const sim::FuelBedRules rules;
    return rules;
}

bool Hearths::Register(SessionModuleHost& session, std::string& error) {
    const auto result = session.RegisterModule(kModule, Module());
    if (result != SessionModuleResult::Ok)
        error = "The hearths could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

const Hearth* Hearths::Find(std::uint32_t id) const {
    const auto found = std::ranges::find(m_hearths, id, &Hearth::id);
    return found == m_hearths.end() ? nullptr : &*found;
}

Hearth* Hearths::Mutable(std::uint32_t id) {
    return const_cast<Hearth*>(std::as_const(*this).Find(id));
}

HearthResult Hearths::Tend(std::uint32_t id, HearthAction action, const glm::vec3& at) {
    constexpr float kSamePlace = 0.5f; // metres
    const auto* const hearth = Find(id);
    if (!hearth || !(glm::distance(hearth->Position(), at) <= kSamePlace))
        return {HearthRefusal::NoHearth};
    return Apply(id, action);
}

HearthResult
Hearths::Place(const glm::vec3& position, std::uint32_t sky_open_milli, std::size_t logs) {
    Hearth hearth;
    for (int axis = 0; axis < 3; ++axis) {
        const float metres = position[axis];
        if (!std::isfinite(metres) || std::abs(metres) > kMaxCoordinate)
            return {HearthRefusal::InvalidSite};
        // Exact in double for every float, and rounded without the rounding mode.
        hearth.position_mm[static_cast<std::size_t>(axis)] =
            static_cast<std::int32_t>(std::floor(static_cast<double>(metres) * 1000.0 + 0.5));
    }
    if (sky_open_milli > 1000 || logs > kWoodpileLogs)
        return {HearthRefusal::InvalidSite};
    if (m_hearths.size() == kMaxHearths)
        return {HearthRefusal::TooMany};
    hearth.weather.sky_open_milli = sky_open_milli;
    std::fill_n(hearth.pile.begin(), logs, Rules().DryLog());
    auto place = m_hearths.begin();
    for (hearth.id = 1; place != m_hearths.end() && place->id == hearth.id; ++place)
        ++hearth.id;
    m_hearths.insert(place, hearth);
    return {.id = hearth.id};
}

HearthResult Hearths::PlaceMeasured(const glm::vec3& position, std::size_t logs) {
    const auto placed = Place(position, 1000, logs);
    if (placed.ok())
        m_unmeasured.push_back(placed.id);
    return placed;
}

HearthResult Hearths::Remove(std::uint32_t id) {
    if (std::erase_if(m_hearths, [&](const Hearth& hearth) { return hearth.id == id; }) == 0)
        return {HearthRefusal::NoHearth};
    return {.id = id};
}

namespace {

HearthResult AddLog(Hearth& hearth) {
    const std::size_t logs = hearth.PileLogs();
    if (logs == 0)
        return {HearthRefusal::PileEmpty};
    const auto end = hearth.pile.begin() + static_cast<std::ptrdiff_t>(logs);
    const auto driest = std::ranges::min_element(hearth.pile.begin(), end, {}, &FuelLog::moisture);
    const auto result = Hearths::Rules().AddLog(hearth.bed, *driest);
    if (result.ok()) {
        std::move(driest + 1, end, driest);
        *(end - 1) = {};
    }
    return FromBed(result, hearth.id);
}

HearthResult TakeLog(Hearth& hearth) {
    const std::size_t logs = hearth.PileLogs();
    if (logs == kWoodpileLogs)
        return {HearthRefusal::PileFull};
    for (std::size_t slot = hearth.bed.slots.size(); slot-- > 0;) {
        const auto result = Hearths::Rules().TakeLog(hearth.bed, slot);
        if (!result.ok())
            continue;
        hearth.pile[logs] = result.log;
        return {.id = hearth.id};
    }
    return {HearthRefusal::NothingToTake};
}

} // namespace

HearthResult Hearths::Apply(Hearth& hearth, HearthAction action) {
    switch (action) {
        case HearthAction::Add:
            return AddLog(hearth);
        case HearthAction::Take:
            return TakeLog(hearth);
        case HearthAction::Light:
            return FromBed(Rules().Light(hearth.bed), hearth.id);
        case HearthAction::PutOut:
            return FromBed(Rules().Extinguish(hearth.bed), hearth.id);
    }
    return {HearthRefusal::NothingToTake};
}

HearthResult Hearths::Apply(std::uint32_t id, HearthAction action) {
    Hearth* hearth = Mutable(id);
    return hearth ? Apply(*hearth, action) : HearthResult{HearthRefusal::NoHearth};
}

void Hearths::Advance(Hearth& hearth, std::span<const HearthWeatherSpan> spans) {
    const auto warm = [](FuelBedState state) {
        return state == FuelBedState::Burning || state == FuelBedState::Embers;
    };
    for (const auto& span : spans) {
        if (span.ticks == 0)
            continue;
        hearth.weather.rain_milli = span.rain_milli;
        hearth.weather.wind_cm_s = span.wind_cm_s;
        bool beside_fire = warm(Rules().StateOf(hearth.bed));
        const auto advance = Rules().Advance(hearth.bed, hearth.weather, span.ticks);
        // The pile is covered, so rain does not reach it, but the fire dries it faster while
        // it lasts: divide the span where the fire starts or ends.
        std::uint64_t done = 0;
        const auto dry = [&](std::uint64_t until) {
            for (auto& log : hearth.pile)
                if (log.fuel != 0)
                    log.moisture =
                        Rules().AdvanceMoisture(log.moisture, 0, beside_fire, until - done);
            done = until;
        };
        for (const auto& change : advance.changes) {
            dry(change.tick);
            beside_fire = warm(change.after);
        }
        dry(span.ticks);
    }
}

void Hearths::AdvanceTo(std::uint64_t tick, const Sampler& sample) {
    const std::uint64_t skipped = m_tick && tick > *m_tick ? tick - *m_tick - 1 : 0;
    for (auto& hearth : m_hearths) {
        const std::array spans{
            HearthWeatherSpan{hearth.weather.rain_milli, hearth.weather.wind_cm_s, skipped},
            sample(hearth.Position())};
        Advance(hearth, spans);
    }
    m_tick = tick;
}

void Hearths::MeasureSky(const std::function<std::uint32_t(const glm::vec3&)>& sky_open_milli) {
    for (const auto id : m_unmeasured)
        if (Hearth* hearth = Mutable(id))
            hearth->weather.sky_open_milli =
                (std::min)(sky_open_milli(hearth->Position() + glm::vec3(0.0f, 0.5f, 0.0f)), 1000u);
    m_unmeasured.clear();
}

ComponentCodec Hearths::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.state = this;
    codec.max_record_bytes = kMaxHearths * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& hearth : static_cast<const Hearths*>(state)->m_hearths)
            out.push_back({hearth.id, Encode(hearth)});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        for (const auto& record : records) {
            Hearth hearth;
            if (const char* refusal = Decode(record, hearth)) {
                reason = refusal;
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<Hearths*>(state);
            own.m_hearths.clear();
            own.m_unmeasured.clear();
            own.m_tick.reset();
            for (const auto& record : records) {
                Hearth hearth;
                if (Decode(record, hearth) == nullptr)
                    own.m_hearths.push_back(hearth);
            }
        };
    return codec;
}

SessionModule Hearths::Module() {
    SessionModule module;
    module.state = this;
    module.reports_plant_edits = true;
    module.components = {Codec()};
    // After the weather, the wind and the world of this tick are final.
    module.tasks = {{.id = "hearths.burn",
                     .phase = "Completion",
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         const GameSession& session = context.session;
                         auto& own = *static_cast<Hearths*>(state);
                         if (const auto* physics = context.session.GetPhysicsSystem())
                             own.MeasureSky([physics](const glm::vec3& at) {
                                 return physics->sky_open_milli(at);
                             });
                         own.AdvanceTo(context.tick, [&](const glm::vec3& at) {
                             return SampleWeather(session, at);
                         });
                     }}};
    // The component holds all state, and a checkpoint already carries that. This only tells
    // the session that nothing is missing.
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
    module.commands = {
        PlaceCommand(this),
        TendCommand(this),
        ActionCommand<&Hearths::Remove>(this, "hearth.remove", "Remove a hearth and its wood"),
        ActionCommand<&Hearths::Add>(this, "hearth.add", "Lay a log from the woodpile"),
        ActionCommand<&Hearths::Take>(this, "hearth.take", "Take a log back that is not alight"),
        ActionCommand<&Hearths::Light>(this, "hearth.light", "Light the wood in a hearth"),
        ActionCommand<&Hearths::PutOut>(this, "hearth.put_out", "Put a fire out by hand"),
    };
    return module;
}

} // namespace Luminumbra::world
