#pragma once

// The hearths of a session: where each fire is, its fuel bed and the wood beside it.
//
// A session module. It saves, hashes, checkpoints and replicates the hearths as one
// required component, burns them once per tick under the weather above them, and takes the
// player's actions as authoritative commands. Rules live in systems/FuelBedSystem.h.
//
// A world without a hearth keeps the bytes and the hash it had without this module. A world
// with one is refused by a build that does not know kComponentVersion.

#include "../body/BodyState.h"
#include "../components/FuelBedComponent.h"
#include "../containers/ItemState.h"
#include "../game/CookingTable.h"
#include "../systems/FuelBedSystem.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Systems {
class WeatherSystem;
}

namespace luminumbra::game {
class ItemCatalogue;
}

namespace Luminumbra::world {

class GameSession;

inline constexpr std::size_t kWoodpileLogs = 8;

// What lies on one place of a hearth: raw food that heat turns into a dish.
struct CookItem {
    std::uint32_t type = 0;
    std::uint64_t made_tick = 0; // when the food was made, as an item state has it

    bool operator==(const CookItem&) const = default;
};

// A place over the heat. Place `i` of a hearth is holder `i` of the cooking table. The items
// make one dish together; `progress` is the heat they have had, in heat units.
struct CookPlace {
    std::uint8_t count = 0; // 0..luminumbra::game::kCookInputs
    std::uint32_t progress = 0;
    std::array<CookItem, luminumbra::game::kCookInputs> items{};

    bool operator==(const CookPlace&) const = default;
};

struct Hearth {
    std::uint32_t id = 0; // 1..Hearths::kMaxHearths
    std::array<std::int32_t, 3> position_mm{};
    // The weather of the last tick, with the host's sky openness.
    luminumbra::sim::FuelBedEnvironment weather{};
    Components::FuelBedComponent bed{};
    // Wood kept dry beside the hearth. Zero fuel is an empty place; filled ones come first.
    std::array<Components::FuelLog, kWoodpileLogs> pile{};
    // The food over the heat. Empty in a world without a cooking table.
    std::array<CookPlace, luminumbra::game::kCookPlaces> cook{};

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
    // These two move an item. The hearth alone cannot do them: see Hearths::Give and Collect.
    Give,
    Collect,
};

enum class HearthRefusal : std::uint8_t {
    None = 0,
    NoHearth, // no hearth has that id
    InvalidSite,
    TooMany,   // kMaxHearths exist
    PileEmpty, // add
    PileFull,  // take: no place for the log
    NothingToTake,
    NeedsItem,      // give and collect move an item, so Apply cannot do them
    NotForTheFire,  // give: the item is neither fuel nor food for a place
    NoPlace,        // give: no place takes it, or the one asked for does not
    PlaceBusy,      // give: the dish there is done or its place is full
    GoneOff,        // give: the food is spoiled or from the future
    NothingCooking, // collect
    HandsFull,      // collect: the hand holds something
    NoPlayer,       // give and collect by body id: no avatar of that id is in the world
    NoCookingTable, // the world has no cooking table
    FoodOnFire,     // remove: food still lies on a place, and removing would lose it
    Bed,            // the fuel bed refused; see HearthResult::bed
};

struct HearthResult {
    HearthRefusal refusal = HearthRefusal::None;
    luminumbra::sim::FuelBedRefusal bed = luminumbra::sim::FuelBedRefusal::None;
    std::uint32_t id = 0;

    [[nodiscard]] bool ok() const {
        return refusal == HearthRefusal::None;
    }
};

// What a place gives back.
struct CookOutput {
    std::uint32_t type = 0;
    Containers::ItemState state{};
    // The dish was cooked (or burnt) and not just taken back from the heat.
    bool dish = false;
};

// The command lines for a world's own player, as for Tend. They name the body that acts, so
// they work with any number of avatars in the world. A world that has players of its own
// (SessionPlayers) uses the session action, which knows who asks.
[[nodiscard]] std::string HearthGiveCommand(std::uint32_t id,
                                            std::uint8_t place,
                                            const std::array<std::int32_t, 3>& at_mm,
                                            std::uint64_t body);
[[nodiscard]] std::string HearthCollectCommand(std::uint32_t id,
                                               const std::array<std::int32_t, 3>& at_mm,
                                               std::uint64_t body);

// The command line for Hearths::Tend. Only the four actions the hearth itself does have one;
// Give and Collect move an item and have their own lines (see above), so this returns "" for them.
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
    static constexpr std::uint32_t kComponentVersion = 3; // 3: the food over the heat

    // A place for the food: any of them, or the nth from 1.
    static constexpr std::uint8_t kAnyPlace = 0;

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
    // The hearth and the wood beside it go. Refused with FoodOnFire while any place holds
    // food, so that no food is lost: collect it or take it back first.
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

    // --- Things on the fire. Without a catalogue that has a cooking table there are none. ---

    // The items that the fires know. Set it as often as the session's catalogue changes.
    void SetItems(std::shared_ptr<const luminumbra::game::ItemCatalogue> items);
    // Whether a saved record only holds things that this catalogue can cook. For loading,
    // after the record itself has decoded.
    [[nodiscard]] static bool Admit(const ComponentRecord& record,
                                    const luminumbra::game::ItemCatalogue* items,
                                    std::uint64_t tick,
                                    std::string& error);
    // Fuel goes onto the bed. Raw food goes onto a place: `place` is kAnyPlace, or the nth from
    // 1. A refusal changes nothing, and the caller keeps the item.
    static HearthResult Give(Hearth& hearth,
                             const luminumbra::game::ItemCatalogue& items,
                             std::uint32_t type,
                             Containers::ItemState state,
                             std::uint64_t tick,
                             std::uint8_t place);
    // What the place that is ready, or else the first one with food, gives back. `apply`: take
    // it off the fire as well. A refusal changes nothing.
    static HearthResult Collect(Hearth& hearth,
                                const luminumbra::game::ItemCatalogue& items,
                                std::uint64_t tick,
                                CookOutput& out,
                                bool apply);
    // As above for the hearth of this id that stands at `at`, like Tend.
    HearthResult Give(std::uint32_t id,
                      const glm::vec3& at,
                      std::uint32_t type,
                      Containers::ItemState state,
                      std::uint64_t tick,
                      std::uint8_t place);
    HearthResult Peek(std::uint32_t id, const glm::vec3& at, std::uint64_t tick, CookOutput& out);
    HearthResult
    Collect(std::uint32_t id, const glm::vec3& at, std::uint64_t tick, CookOutput& out);

    // The item in the hand of `owner` onto the fire, in this tick's body step. The hand keeps
    // it unless the fire takes it then. Done here means the hand was found and the fire
    // would take it now; that the item went is seen in the hand.
    HearthResult GiveFromHand(GameSession& session,
                              const ::luminumbra::body::BodyKey& owner,
                              std::uint32_t id,
                              const glm::vec3& at,
                              std::uint8_t place);
    // What a place gives back, into the free hand of `owner`. The dish exists in the world and is
    // promised to the hand before the fire lets go of it. If the hand cannot take it in this
    // step (HandsFull), nothing changes and the dish stays on the fire.
    HearthResult CollectToHand(GameSession& session,
                               const ::luminumbra::body::BodyKey& owner,
                               std::uint32_t id,
                               const glm::vec3& at);

    // The same for the avatar whose body has this id, whoever else is in the world. These are
    // what the commands hearth.give and hearth.collect run. NoPlayer when no avatar has it.
    HearthResult
    GiveFromAvatar(float body, std::uint32_t id, const glm::vec3& at, std::uint8_t place);
    HearthResult CollectForAvatar(float body, std::uint32_t id, const glm::vec3& at);

    // --- Time ---

    // Burns one hearth through every span in order. The result depends only on the weather
    // of each tick, not on how the ticks are divided into spans or calls. With a table, the
    // food on the places takes the heat too.
    static void Advance(Hearth& hearth,
                        std::span<const HearthWeatherSpan> spans,
                        const luminumbra::game::CookingTable* table = nullptr);

    using Sampler = std::function<HearthWeatherSpan(const glm::vec3&)>;
    // Completes `tick`. If ticks were skipped since the last call, they pass first under
    // the weather each hearth last had, and only `tick` itself uses the new sample.
    void AdvanceTo(std::uint64_t tick, const Sampler& sample);

private:
    [[nodiscard]] Hearth* Mutable(std::uint32_t id);
    [[nodiscard]] ComponentCodec Codec();
    void MeasureSky(const std::function<std::uint32_t(const glm::vec3&)>& sky_open_milli);

    [[nodiscard]] const luminumbra::game::CookingTable* Table() const;

    std::vector<Hearth> m_hearths;
    // While its world is open.
    GameSession* m_session = nullptr;
    std::shared_ptr<const luminumbra::game::ItemCatalogue> m_items;
    // From PlaceMeasured. Empty between ticks.
    std::vector<std::uint32_t> m_unmeasured;
    // Not state: a restored world continues at its own tick.
    std::optional<std::uint64_t> m_tick;
};

} // namespace Luminumbra::world
