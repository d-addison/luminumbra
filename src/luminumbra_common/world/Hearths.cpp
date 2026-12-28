#include "Hearths.h"

#include "../game/CookingTable.h"
#include "../game/ItemCatalogue.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/WeatherSystem.h"
#include "../systems/WindFieldSystem.h"
#include "GameSession.h"
#include "LooseProps.h"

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
// Body ids stay whole numbers in the float of a command line.
constexpr float kMaxBodyId = 16'777'216.0f;
constexpr std::uint32_t kMaxWindCmS = 100'000;
constexpr std::size_t kRecordBytes =
    3 * 4 + 3 * 4                   // site and weather
    + Components::kFuelBedSlots * 9 // logs in the bed
    + 4 + 1 + 8                     // embers, ash, changes
    + kWoodpileLogs * 8 +
    luminumbra::game::kCookPlaces * (1 + 4 + luminumbra::game::kCookInputs * (4 + 8));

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
    for (const auto& place : hearth.cook) {
        Put(bytes, place.count, 1);
        Put(bytes, place.progress, 4);
        for (const auto& item : place.items) {
            Put(bytes, item.type, 4);
            Put(bytes, item.made_tick, 8);
        }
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
    for (auto& place : hearth.cook) {
        place.count = static_cast<std::uint8_t>(Get(bytes, at, 1));
        place.progress = Get32(bytes, at);
        for (auto& item : place.items) {
            item.type = Get32(bytes, at);
            item.made_tick = Get(bytes, at, 8);
        }
        if (place.count > luminumbra::game::kCookInputs ||
            place.progress > luminumbra::game::kMaxCookProgress ||
            (place.count == 0 && place.progress != 0))
            return "impossible food on a hearth";
        for (std::size_t i = 0; i < place.items.size(); ++i) {
            const auto& item = place.items[i];
            const bool filled = i < place.count;
            if (filled ? item.type == 0 || item.made_tick >= WorldClock::kTickLimit
                       : item.type != 0 || item.made_tick != 0)
                return "impossible food on a hearth";
        }
    }
    return nullptr;
}

std::array<std::uint32_t, luminumbra::game::kCookInputs> TypesOf(const CookPlace& place) {
    std::array<std::uint32_t, luminumbra::game::kCookInputs> types{};
    for (std::size_t i = 0; i < place.count; ++i)
        types[i] = place.items[i].type;
    return types;
}

// The heat that the places get from a bed in this state, per tick. 1000 is a full flame.
std::uint32_t HeatOf(FuelBedState state, luminumbra::game::CookHeat wants) {
    if (state == FuelBedState::Burning)
        return 1000;
    return state == FuelBedState::Embers && wants == luminumbra::game::CookHeat::Any
               ? Hearths::Rules().Tuning().ember_heat_milli
               : 0;
}

// The food on the places over `ticks` of one state of the fire.
void Cook(Hearth& hearth,
          const luminumbra::game::CookingTable* table,
          FuelBedState state,
          std::uint64_t ticks) {
    if (!table || ticks == 0)
        return;
    const auto holders = table->Holders();
    for (std::size_t i = 0; i < hearth.cook.size() && i < holders.size(); ++i) {
        auto& place = hearth.cook[i];
        const std::uint32_t rate = HeatOf(state, holders[i].heat);
        if (place.count == 0 || rate == 0)
            continue;
        const auto types = TypesOf(place);
        const auto* recipe = table->Complete(i, std::span(types.data(), place.count));
        if (!recipe)
            continue;
        const std::uint32_t most = recipe->cook_units + recipe->burn_units;
        const std::uint64_t room = most - (std::min)(place.progress, most);
        place.progress += static_cast<std::uint32_t>((std::min)(room, ticks * rate));
    }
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

// The body named by a command: the avatar of that id, or else nobody.
std::optional<::luminumbra::body::BodyKey> AvatarOf(const GameSession* session, float body) {
    if (!session || body != std::floor(body))
        return std::nullopt;
    for (const auto& participant : session->BodyParticipants())
        if (participant.key.kind == ::luminumbra::body::BodyKind::Avatar &&
            static_cast<float>(participant.key.id) == body)
            return participant.key;
    return std::nullopt;
}

Commands::Result GiveExecute(void* state, const Commands::Invocation& invocation) {
    auto& own = *static_cast<Hearths*>(state);
    const auto number = [&](std::size_t i) {
        return std::get<float>(invocation.arguments[i]);
    };
    const float id = number(0);
    const float place = number(1);
    if (id != std::floor(id) || place != std::floor(place))
        return {Commands::Status::InvalidInput, "The hearth id and the place are whole numbers"};
    return Report(own,
                  own.GiveFromAvatar(number(5),
                                     static_cast<std::uint32_t>(id),
                                     glm::vec3(number(2), number(3), number(4)) * 0.001f,
                                     static_cast<std::uint8_t>(place)));
}

Commands::Result CollectExecute(void* state, const Commands::Invocation& invocation) {
    auto& own = *static_cast<Hearths*>(state);
    const auto number = [&](std::size_t i) {
        return std::get<float>(invocation.arguments[i]);
    };
    const float id = number(0);
    if (id != std::floor(id))
        return {Commands::Status::InvalidInput, "The hearth id is a whole number"};
    return Report(own,
                  own.CollectForAvatar(number(4),
                                       static_cast<std::uint32_t>(id),
                                       glm::vec3(number(1), number(2), number(3)) * 0.001f));
}

Commands::Definition ItemCommand(Hearths* hearths, bool give) {
    using Commands::ArgumentType;
    Commands::Definition command;
    command.name = give ? "hearth.give" : "hearth.collect";
    command.description = give ? "Put what an avatar holds onto the fire at a place, in millimetres"
                               : "Take the dish of a hearth into the hand of an avatar";
    command.arguments = {{.name = "id",
                          .type = ArgumentType::Float,
                          .minimum = 1.0f,
                          .maximum = static_cast<float>(Hearths::kMaxHearths)}};
    if (give)
        command.arguments.push_back({.name = "place",
                                     .type = ArgumentType::Float,
                                     .minimum = 0.0f,
                                     .maximum = static_cast<float>(luminumbra::game::kCookPlaces)});
    for (const char* axis : {"x_mm", "y_mm", "z_mm"})
        command.arguments.push_back({.name = axis,
                                     .type = ArgumentType::Float,
                                     .minimum = -static_cast<float>(kMaxCoordinateMm),
                                     .maximum = static_cast<float>(kMaxCoordinateMm)});
    // Who acts: the id of the avatar's body. With several in the world a command must say.
    command.arguments.push_back(
        {.name = "body", .type = ArgumentType::Float, .minimum = 1.0f, .maximum = kMaxBodyId});
    command.authority = Commands::Authority::Authoritative;
    command.state = hearths;
    command.execute = give ? &GiveExecute : &CollectExecute;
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
    const auto index = static_cast<std::size_t>(action);
    if (index >= kActionNames.size())
        return {};
    std::string line = "hearth.tend " + std::to_string(id) + ' ' + kActionNames[index];
    for (const auto mm : at_mm)
        line += ' ' + std::to_string(mm);
    return line;
}

std::string HearthGiveCommand(std::uint32_t id,
                              std::uint8_t place,
                              const std::array<std::int32_t, 3>& at_mm,
                              std::uint64_t body) {
    std::string line = "hearth.give " + std::to_string(id) + ' ' + std::to_string(place);
    for (const auto mm : at_mm)
        line += ' ' + std::to_string(mm);
    return line + ' ' + std::to_string(body);
}

std::string HearthCollectCommand(std::uint32_t id,
                                 const std::array<std::int32_t, 3>& at_mm,
                                 std::uint64_t body) {
    std::string line = "hearth.collect " + std::to_string(id);
    for (const auto mm : at_mm)
        line += ' ' + std::to_string(mm);
    return line + ' ' + std::to_string(body);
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
        case HearthRefusal::NeedsItem:
            return "That needs something in the hand";
        case HearthRefusal::NotForTheFire:
            return "That does not belong on the fire";
        case HearthRefusal::NoPlace:
            return "There is no place for that on this fire";
        case HearthRefusal::PlaceBusy:
            return "That place is taken";
        case HearthRefusal::GoneOff:
            return "That has gone off";
        case HearthRefusal::NothingCooking:
            return "Nothing is cooking";
        case HearthRefusal::HandsFull:
            return "Your hands are full";
        case HearthRefusal::FoodOnFire:
            return "Take the food off the fire first";
        case HearthRefusal::NoPlayer:
            return "Nobody is here to do that";
        case HearthRefusal::NoCookingTable:
            return "This world does not cook";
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
    const auto* const hearth = Find(id);
    if (!hearth)
        return {HearthRefusal::NoHearth};
    if (std::ranges::any_of(hearth->cook, [](const CookPlace& place) { return place.count != 0; }))
        return {HearthRefusal::FoodOnFire, {}, id};
    std::erase_if(m_hearths, [&](const Hearth& other) { return other.id == id; });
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
        case HearthAction::Give:
        case HearthAction::Collect:
            return {HearthRefusal::NeedsItem};
    }
    return {HearthRefusal::NothingToTake};
}

HearthResult Hearths::Apply(std::uint32_t id, HearthAction action) {
    Hearth* hearth = Mutable(id);
    return hearth ? Apply(*hearth, action) : HearthResult{HearthRefusal::NoHearth};
}

void Hearths::SetItems(std::shared_ptr<const luminumbra::game::ItemCatalogue> items) {
    m_items = std::move(items);
}

const luminumbra::game::CookingTable* Hearths::Table() const {
    return m_items ? m_items->Cooking().get() : nullptr;
}

namespace {

using luminumbra::game::CookingTable;
using luminumbra::game::FoodState;
using luminumbra::game::ItemKind;

bool Ready(const CookingTable& table, const Hearth& hearth, std::size_t place) {
    const auto& cook = hearth.cook[place];
    if (cook.count == 0 || place >= table.Holders().size())
        return false;
    const auto types = TypesOf(cook);
    const auto* recipe = table.Complete(place, std::span(types.data(), cook.count));
    return recipe && cook.progress >= recipe->cook_units;
}

// Whether `type` can join what lies on the place, and if it cannot, whether it is only busy.
enum class Joins : std::uint8_t {
    Yes,
    Never,
    Busy
};

Joins CanJoin(const CookingTable& table,
              const Hearth& hearth,
              std::size_t place,
              std::uint32_t type) {
    if (place >= table.Holders().size())
        return Joins::Never;
    const auto& cook = hearth.cook[place];
    std::array<std::uint32_t, luminumbra::game::kCookInputs + 1> all{};
    for (std::size_t i = 0; i < cook.count; ++i)
        all[i] = cook.items[i].type;
    all[cook.count] = type;
    const std::size_t count = static_cast<std::size_t>(cook.count) + 1;
    if (count <= luminumbra::game::kCookInputs && table.Fits(place, std::span(all.data(), count)))
        return Ready(table, hearth, place) ? Joins::Busy : Joins::Yes;
    // It belongs here but something else lies there, or the place is full.
    return cook.count != 0 && table.Fits(place, std::span(&type, 1)) ? Joins::Busy : Joins::Never;
}

} // namespace

HearthResult Hearths::Give(Hearth& hearth,
                           const luminumbra::game::ItemCatalogue& items,
                           std::uint32_t type,
                           Containers::ItemState state,
                           std::uint64_t tick,
                           std::uint8_t place) {
    const auto* table = items.Cooking().get();
    const auto* item = items.FindByType(type);
    if (!table || !item)
        return {
            table ? HearthRefusal::NotForTheFire : HearthRefusal::NoCookingTable, {}, hearth.id};
    if (const std::uint32_t fuel = table->FuelOf(type)) {
        // A carried log is dry: rain only wets what lies in the open.
        return FromBed(Rules().AddLog(hearth.bed, {fuel, 0}), hearth.id);
    }
    if (item->kind != ItemKind::Food || item->food_state != FoodState::Raw || item->payload != 0 ||
        !item->Accepts(state, 0))
        return {HearthRefusal::NotForTheFire, {}, hearth.id};
    if (state.made_tick > tick || item->Spoiled(state, tick))
        return {HearthRefusal::GoneOff, {}, hearth.id};
    std::size_t chosen = hearth.cook.size();
    Joins worst = Joins::Never;
    if (place != kAnyPlace) {
        if (place > hearth.cook.size())
            return {HearthRefusal::NoPlace, {}, hearth.id};
        const auto joins = CanJoin(*table, hearth, place - 1u, type);
        if (joins == Joins::Yes)
            chosen = place - 1u;
        worst = joins;
    } else {
        // A dish that is being put together comes first, then an empty place.
        for (const bool begun : {true, false}) {
            for (std::size_t i = 0; i < hearth.cook.size() && chosen == hearth.cook.size(); ++i) {
                if ((hearth.cook[i].count != 0) != begun)
                    continue;
                const auto joins = CanJoin(*table, hearth, i, type);
                if (joins == Joins::Yes)
                    chosen = i;
                else if (joins == Joins::Busy)
                    worst = joins;
            }
        }
    }
    if (chosen == hearth.cook.size())
        return {worst == Joins::Busy ? HearthRefusal::PlaceBusy : HearthRefusal::NoPlace,
                {},
                hearth.id};
    auto& cook = hearth.cook[chosen];
    cook.items[cook.count++] = {type, state.made_tick};
    cook.progress = 0; // a new thing starts the dish again
    return {.id = hearth.id};
}

HearthResult Hearths::Collect(Hearth& hearth,
                              const luminumbra::game::ItemCatalogue& items,
                              std::uint64_t tick,
                              CookOutput& out,
                              bool apply) {
    const auto* table = items.Cooking().get();
    if (!table)
        return {HearthRefusal::NoCookingTable, {}, hearth.id};
    std::size_t chosen = hearth.cook.size();
    for (std::size_t i = 0; i < hearth.cook.size() && chosen == hearth.cook.size(); ++i)
        if (Ready(*table, hearth, i))
            chosen = i;
    for (std::size_t i = 0; i < hearth.cook.size() && chosen == hearth.cook.size(); ++i)
        if (hearth.cook[i].count != 0)
            chosen = i;
    if (chosen == hearth.cook.size())
        return {HearthRefusal::NothingCooking, {}, hearth.id};
    auto& cook = hearth.cook[chosen];
    CookOutput taken;
    if (Ready(*table, hearth, chosen)) {
        const auto types = TypesOf(cook);
        const auto* recipe = table->Complete(chosen, std::span(types.data(), cook.count));
        const bool burnt =
            CookingTable::StageOf(*recipe, cook.progress) == luminumbra::game::CookStage::Burnt;
        const auto* dish = items.FindByType(burnt ? recipe->burnt : recipe->output);
        if (!dish)
            return {HearthRefusal::NotForTheFire, {}, hearth.id};
        taken = {dish->type, dish->NewState(tick), true};
        if (apply)
            cook = {};
    } else {
        const auto& last = cook.items[cook.count - 1u];
        taken = {last.type, Containers::ItemState{.made_tick = last.made_tick}, false};
        if (apply) {
            cook.items[--cook.count] = {};
            cook.progress = 0;
        }
    }
    out = taken;
    return {.id = hearth.id};
}

HearthResult Hearths::Give(std::uint32_t id,
                           const glm::vec3& at,
                           std::uint32_t type,
                           Containers::ItemState state,
                           std::uint64_t tick,
                           std::uint8_t place) {
    constexpr float kSamePlace = 0.5f; // metres, as Tend
    Hearth* const hearth = Mutable(id);
    if (!hearth || !(glm::distance(hearth->Position(), at) <= kSamePlace))
        return {HearthRefusal::NoHearth};
    return m_items ? Give(*hearth, *m_items, type, state, tick, place)
                   : HearthResult{HearthRefusal::NoCookingTable, {}, id};
}

HearthResult
Hearths::Peek(std::uint32_t id, const glm::vec3& at, std::uint64_t tick, CookOutput& out) {
    constexpr float kSamePlace = 0.5f;
    Hearth* const hearth = Mutable(id);
    if (!hearth || !(glm::distance(hearth->Position(), at) <= kSamePlace))
        return {HearthRefusal::NoHearth};
    return m_items ? Collect(*hearth, *m_items, tick, out, false)
                   : HearthResult{HearthRefusal::NoCookingTable, {}, id};
}

HearthResult
Hearths::Collect(std::uint32_t id, const glm::vec3& at, std::uint64_t tick, CookOutput& out) {
    constexpr float kSamePlace = 0.5f;
    Hearth* const hearth = Mutable(id);
    if (!hearth || !(glm::distance(hearth->Position(), at) <= kSamePlace))
        return {HearthRefusal::NoHearth};
    return m_items ? Collect(*hearth, *m_items, tick, out, true)
                   : HearthResult{HearthRefusal::NoCookingTable, {}, id};
}

HearthResult Hearths::GiveFromHand(GameSession& session,
                                   const ::luminumbra::body::BodyKey& owner,
                                   std::uint32_t id,
                                   const glm::vec3& at,
                                   std::uint8_t place) {
    const auto* held = session.HeldItemOf(owner);
    if (!held)
        return {HearthRefusal::NeedsItem};
    // Ask a copy first, so that the player hears now what the fire will say in the body step.
    const std::uint64_t tick = session.GetSimulationTickCount();
    const Hearth* const found = Find(id);
    if (!found || !(glm::distance(found->Position(), at) <= 0.5f))
        return {HearthRefusal::NoHearth};
    if (!m_items)
        return {HearthRefusal::NoCookingTable, {}, id};
    Hearth copy = *found;
    if (const auto asked = Give(copy, *m_items, held->type, held->state, tick, place); !asked.ok())
        return asked;
    const auto into = [this, &session, id, at, place](const GroundObject& spent) {
        return Give(id, at, spent.type, spent.state, session.GetSimulationTickCount(), place).ok();
    };
    if (!session.TransferHeldItem(owner, into))
        return {HearthRefusal::NeedsItem, {}, id};
    return {.id = id};
}

HearthResult Hearths::CollectToHand(GameSession& session,
                                    const ::luminumbra::body::BodyKey& owner,
                                    std::uint32_t id,
                                    const glm::vec3& at) {
    const std::uint64_t tick = session.GetSimulationTickCount();
    CookOutput out;
    if (const auto peeked = Peek(id, at, tick, out); !peeked.ok())
        return peeked;
    // Held things and dragged props need the hand.
    const auto* props = session.Props();
    if (session.HeldItemOf(owner) || (props && props->HeldBy(owner.id)))
        return {HearthRefusal::HandsFull, {}, id};
    const auto* item = m_items->FindByType(out.type);
    const Hearth* const hearth = Find(id);
    if (!item || !hearth)
        return {HearthRefusal::NotForTheFire, {}, id};
    // The dish exists in the world before the fire lets go of it.
    const auto object = session.SpawnGroundObject(item->type,
                                                  std::int64_t{hearth->position_mm[0]},
                                                  std::int64_t{hearth->position_mm[1]} + 500,
                                                  std::int64_t{hearth->position_mm[2]},
                                                  item->despawn_after,
                                                  item->payload,
                                                  out.state);
    if (object == 0)
        return {HearthRefusal::PlaceBusy, {}, id};
    // The hand takes one thing in a step, and only so many take things in one tick. If it
    // cannot take this dish now, the dish goes again and stays on the fire.
    if (!session.GiveGroundItem(owner, object)) {
        static_cast<void>(session.TakeGroundObject(object));
        return {HearthRefusal::HandsFull, {}, id};
    }
    CookOutput again;
    if (!Collect(id, at, tick, again).ok() || again.type != out.type) {
        // Cannot happen between the two calls. The dish goes, so the hand finds nothing to take.
        static_cast<void>(session.TakeGroundObject(object));
        return {HearthRefusal::NothingCooking, {}, id};
    }
    return {.id = id};
}

HearthResult
Hearths::GiveFromAvatar(float body, std::uint32_t id, const glm::vec3& at, std::uint8_t place) {
    const auto owner = AvatarOf(m_session, body);
    return owner ? GiveFromHand(*m_session, *owner, id, at, place)
                 : HearthResult{HearthRefusal::NoPlayer};
}

HearthResult Hearths::CollectForAvatar(float body, std::uint32_t id, const glm::vec3& at) {
    const auto owner = AvatarOf(m_session, body);
    return owner ? CollectToHand(*m_session, *owner, id, at)
                 : HearthResult{HearthRefusal::NoPlayer};
}

bool Hearths::Admit(const ComponentRecord& record,
                    const luminumbra::game::ItemCatalogue* items,
                    std::uint64_t tick,
                    std::string& error) {
    Hearth hearth;
    if (const char* refusal = Decode(record, hearth)) {
        error = refusal;
        return false;
    }
    const auto* table = items ? items->Cooking().get() : nullptr;
    for (std::size_t i = 0; i < hearth.cook.size(); ++i) {
        const auto& place = hearth.cook[i];
        if (place.count == 0)
            continue;
        bool sound =
            table && i < table->Holders().size() && place.count <= table->Holders()[i].slots;
        auto types = TypesOf(place);
        for (std::size_t at = 0; sound && at < place.count; ++at) {
            const auto* item = items->FindByType(place.items[at].type);
            sound = item && item->kind == ItemKind::Food && item->food_state == FoodState::Raw &&
                    item->payload == 0 && place.items[at].made_tick <= tick;
        }
        if (sound) {
            const std::span<const std::uint32_t> held(types.data(), place.count);
            const auto* recipe = table->Complete(i, held);
            // Heat only reaches a dish that is whole, and never more than the recipe takes.
            sound = table->Fits(i, held) &&
                    (place.progress == 0 ||
                     (recipe && place.progress <= recipe->cook_units + recipe->burn_units));
        }
        if (!sound) {
            error = "A hearth holds food that this world cannot cook.";
            return false;
        }
    }
    return true;
}

void Hearths::Advance(Hearth& hearth,
                      std::span<const HearthWeatherSpan> spans,
                      const luminumbra::game::CookingTable* table) {
    const auto warm = [](FuelBedState state) {
        return state == FuelBedState::Burning || state == FuelBedState::Embers;
    };
    for (const auto& span : spans) {
        if (span.ticks == 0)
            continue;
        hearth.weather.rain_milli = span.rain_milli;
        hearth.weather.wind_cm_s = span.wind_cm_s;
        FuelBedState state = Rules().StateOf(hearth.bed);
        const auto advance = Rules().Advance(hearth.bed, hearth.weather, span.ticks);
        // The pile is covered, so rain does not reach it, but the fire dries it faster while
        // it lasts. The food takes the heat of the state it is in. Divide the span where the
        // fire starts, ends or changes.
        std::uint64_t done = 0;
        const auto settle = [&](std::uint64_t until) {
            for (auto& log : hearth.pile)
                if (log.fuel != 0)
                    log.moisture =
                        Rules().AdvanceMoisture(log.moisture, 0, warm(state), until - done);
            Cook(hearth, table, state, until - done);
            done = until;
        };
        for (const auto& change : advance.changes) {
            settle(change.tick);
            state = change.after;
        }
        settle(span.ticks);
    }
}

void Hearths::AdvanceTo(std::uint64_t tick, const Sampler& sample) {
    const std::uint64_t skipped = m_tick && tick > *m_tick ? tick - *m_tick - 1 : 0;
    for (auto& hearth : m_hearths) {
        const std::array spans{
            HearthWeatherSpan{hearth.weather.rain_milli, hearth.weather.wind_cm_s, skipped},
            sample(hearth.Position())};
        Advance(hearth, spans, Table());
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
    module.start = [](void* state, GameSession& session, ModuleRegistry&) noexcept {
        static_cast<Hearths*>(state)->m_session = &session;
        return true;
    };
    module.stop = [](void* state, GameSession&) noexcept {
        static_cast<Hearths*>(state)->m_session = nullptr;
    };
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
        ItemCommand(this, true),
        ItemCommand(this, false),
        ActionCommand<&Hearths::Remove>(this, "hearth.remove", "Remove a hearth and its wood"),
        ActionCommand<&Hearths::Add>(this, "hearth.add", "Lay a log from the woodpile"),
        ActionCommand<&Hearths::Take>(this, "hearth.take", "Take a log back that is not alight"),
        ActionCommand<&Hearths::Light>(this, "hearth.light", "Light the wood in a hearth"),
        ActionCommand<&Hearths::PutOut>(this, "hearth.put_out", "Put a fire out by hand"),
    };
    return module;
}

} // namespace Luminumbra::world
