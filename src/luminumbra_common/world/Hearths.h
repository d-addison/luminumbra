#pragma once

// The hearths of a session: where each fire is, its fuel bed and the wood beside it.
//
// A session module. It saves, hashes, checkpoints and replicates the hearths as one
// required component, burns them once per tick under the weather above them, and takes the
// player's actions as authoritative commands. Rules live in systems/FuelBedSystem.h.
//
// A world without a hearth keeps the bytes and the hash it had without this module. A world
// with one is refused by a build that does not know kComponentVersion.

#include "../components/FuelBedComponent.h"
#include "../systems/FuelBedSystem.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Systems {
class WeatherSystem;
}

namespace Luminumbra::world {

inline constexpr std::size_t kWoodpileLogs = 8;

struct Hearth {
    std::uint32_t id = 0; // 1..Hearths::kMaxHearths
    std::array<std::int32_t, 3> position_mm{};
    // The weather of the last tick, with the host's sky openness.
    luminumbra::sim::FuelBedEnvironment weather{};
    Components::FuelBedComponent bed{};
    // Wood kept dry beside the hearth. Zero fuel is an empty place; filled ones come first.
    std::array<Components::FuelLog, kWoodpileLogs> pile{};

    [[nodiscard]] glm::vec3 Position() const;
    [[nodiscard]] std::size_t PileLogs() const;
};

// The rain a fire feels, 0..1000. Only sustained rain can be heavy enough to put a fire out.
// Storm cells add to it, but over lighter rain their sum stays just below that.
[[nodiscard]] std::uint32_t HearthRain(const Systems::WeatherSystem& weather, const glm::vec3& at);

// Weather that held for a number of ticks.
struct HearthWeatherSpan {
    std::uint32_t rain_milli = 0;
    std::uint32_t wind_cm_s = 0;
    std::uint64_t ticks = 1;
};

enum class HearthAction : std::uint8_t {
    Add,  // the driest log of the pile onto the bed
    Take, // the last log that is not alight back to the pile
    Light,
    PutOut,
};

enum class HearthRefusal : std::uint8_t {
    None = 0,
    NoHearth, // no hearth has that id
    InvalidSite,
    TooMany,   // kMaxHearths exist
    PileEmpty, // add
    PileFull,  // take: no place for the log
    NothingToTake,
    Bed, // the fuel bed refused; see HearthResult::bed
};

struct HearthResult {
    HearthRefusal refusal = HearthRefusal::None;
    luminumbra::sim::FuelBedRefusal bed = luminumbra::sim::FuelBedRefusal::None;
    std::uint32_t id = 0;

    [[nodiscard]] bool ok() const {
        return refusal == HearthRefusal::None;
    }
};

// The command line for Hearths::Tend.
[[nodiscard]] std::string
HearthTendCommand(std::uint32_t id, HearthAction action, const std::array<std::int32_t, 3>& at_mm);

// Short text for a player, such as "The wood is soaked".
[[nodiscard]] std::string_view HearthRefusalText(const HearthResult& result);
[[nodiscard]] std::string_view FuelBedStateText(Components::FuelBedState state);

class Hearths {
public:
    static constexpr std::size_t kMaxHearths = 64;
    static constexpr std::string_view kModule = "hearths";
    static constexpr std::string_view kComponent = "engine.hearth";
    // The scoped revision of everything a hearth does. Raise it when the record or any rule
    // or tuning number changes, so that saves and peers with a fire refuse the other build.
    static constexpr std::uint32_t kComponentVersion = 2;

    // Reserves all storage, so restoring never allocates.
    Hearths();
    Hearths(const Hearths&) = delete;
    Hearths& operator=(const Hearths&) = delete;

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    // Registers the module, or fills `error`.
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // Ascending by id.
    [[nodiscard]] std::span<const Hearth> All() const {
        return m_hearths;
    }
    [[nodiscard]] const Hearth* Find(std::uint32_t id) const;
    [[nodiscard]] static const luminumbra::sim::FuelBedRules& Rules();

    // --- Actions, between ticks. A refusal changes nothing. ---

    // Takes the lowest free id. `sky_open_milli` is the host's measure of the open sky above
    // the bed, 0..1000. `logs` dry logs start beside it.
    HearthResult Place(const glm::vec3& position, std::uint32_t sky_open_milli, std::size_t logs);
    // The same, but the end of the running tick measures the sky from the loaded collision.
    // For a command or a task before "hearths.burn".
    HearthResult PlaceMeasured(const glm::vec3& position, std::size_t logs);
    HearthResult Remove(std::uint32_t id);
    HearthResult Apply(std::uint32_t id, HearthAction action);
    // The same on a loose hearth, so that a copy answers whether an action is possible.
    static HearthResult Apply(Hearth& hearth, HearthAction action);
    HearthResult Add(std::uint32_t id) {
        return Apply(id, HearthAction::Add);
    }
    HearthResult Take(std::uint32_t id) {
        return Apply(id, HearthAction::Take);
    }
    HearthResult Light(std::uint32_t id) {
        return Apply(id, HearthAction::Light);
    }
    // The same for somebody that says where the hearth is. Refused when it is not there, so an
    // id that now belongs to another hearth does nothing.
    HearthResult Tend(std::uint32_t id, HearthAction action, const glm::vec3& at);
    HearthResult PutOut(std::uint32_t id) {
        return Apply(id, HearthAction::PutOut);
    }

    // --- Time ---

    // Burns one hearth through every span in order. The result depends only on the weather
    // of each tick, not on how the ticks are divided into spans or calls.
    static void Advance(Hearth& hearth, std::span<const HearthWeatherSpan> spans);

    using Sampler = std::function<HearthWeatherSpan(const glm::vec3&)>;
    // Completes `tick`. If ticks were skipped since the last call, they pass first under
    // the weather each hearth last had, and only `tick` itself uses the new sample.
    void AdvanceTo(std::uint64_t tick, const Sampler& sample);

private:
    [[nodiscard]] Hearth* Mutable(std::uint32_t id);
    [[nodiscard]] ComponentCodec Codec();
    void MeasureSky(const std::function<std::uint32_t(const glm::vec3&)>& sky_open_milli);

    std::vector<Hearth> m_hearths;
    // From PlaceMeasured. Empty between ticks.
    std::vector<std::uint32_t> m_unmeasured;
    // Not state: a restored world continues at its own tick.
    std::optional<std::uint64_t> m_tick;
};

} // namespace Luminumbra::world
