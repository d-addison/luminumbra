#pragma once

// What the world asks the sound engine for. Every function here turns a snapshot
// of real state into requests: which event or material, where, and how strong.
// Nothing plays by timer and nothing is written back to the world.
// docs/audio-sound-engine.md lists the event names.

#include "audio/SoundMixer.h"
#include "audio/ThunderPropagation.h"
#include "luminumbra/core/Types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace luminumbra::body {
struct BodyState;
struct BodySoundEvent;
struct BodySoundId;
} // namespace luminumbra::body
namespace Luminumbra::Materials {
class PhysicalMaterialRegistry;
}

namespace Luminumbra::Client::Audio {

// Which of a physical material's sounds is meant.
enum class SurfaceContact : std::uint8_t {
    None, // The request names an event itself.
    Footstep,
    Impact,
    Scrape,
};

struct WorldSound {
    std::string event;    // When contact is None.
    std::string material; // Otherwise: the physical material that names the event.
    SurfaceContact contact = SurfaceContact::None;
    SoundState state{};
    std::uint64_t event_id = 0; // One happening; see SoundRequest.
    std::uint64_t sustain = 0;  // Nonzero: lasts while it is requested every frame.
    float delay_s = 0.0f;       // Starts this long after it is requested; see SoundRequest.
    bool echo = false;          // A reflection of a sound already sent; see SoundRequest.
};

// The physical material ID of a terrain surface. It may be missing from
// physical_materials.json, which SendWorldSound reports. Empty: no solid surface.
[[nodiscard]] std::string_view GroundMaterialId(MaterialType support) noexcept;

struct GroundSurface {
    std::string_view material; // See GroundMaterialId.
    float wetness = 0.0f;
    bool structure = false;
};

// Names nothing could play for. Each name is reported once.
class SoundGaps {
public:
    void UnknownMaterial(const std::string& id);
    // While no event is approved yet every name is missing, which is not worth a log line.
    void MissingEvent(const std::string& name, bool log);
    void AwaitingRecording(const std::string& event);
    [[nodiscard]] const std::set<std::string>& UnknownMaterials() const noexcept {
        return m_materials;
    }
    [[nodiscard]] const std::set<std::string>& MissingEvents() const noexcept {
        return m_events;
    }
    [[nodiscard]] const std::set<std::string>& AwaitedRecordings() const noexcept {
        return m_awaited;
    }
    // Names added since the last call, as sentences for the log.
    [[nodiscard]] std::vector<std::string> TakeNew();

private:
    std::set<std::string> m_materials;
    std::set<std::string> m_events;
    std::set<std::string> m_awaited;
    std::vector<std::string> m_new;
};

// True when the sound engine has the event and now decides about it. An older recording
// of the same thing must then stay silent, also while the event awaits its recording.
// The engine may still decline a known event (too soon after the last one, a repeated id, out
// of range): `started`, when given, receives the handle of the sound that began, or an empty
// handle when none did.
bool SendWorldSound(SoundMixer* sounds,
                    const Materials::PhysicalMaterialRegistry* materials,
                    const WorldSound& sound,
                    SoundGaps& gaps,
                    SoundHandle* started = nullptr);

[[nodiscard]] bool HasEvents(const SoundMixer* sounds,
                             std::initializer_list<std::string_view> names);

// --- Bodies -----------------------------------------------------------------

// The ground under a foot or landing, and the action's own cue (gear, cloth, water).
// Wading replaces the ground. `at` is the contact in metres.
[[nodiscard]] std::vector<WorldSound> BodyEventSounds(const luminumbra::body::BodySoundEvent& event,
                                                      const GroundSurface& ground,
                                                      const glm::vec3& at,
                                                      float load_kg = 0.0f);
// A correction took the event back.
void RejectBodyEvent(SoundMixer& sounds, const luminumbra::body::BodySoundId& id);

// Sounds that last as long as the body's state: sliding, moving on a ladder or
// wall, air rushing past in fast flight or a long fall, and breathing when tired.
// Request them every frame, for any number of bodies.
class BodyMotionSounds {
public:
    [[nodiscard]] std::vector<WorldSound> Frame(const luminumbra::body::BodyState& state,
                                                const GroundSurface& ground,
                                                const glm::vec3& at);

private:
    std::set<std::uint64_t> m_uses_stamina; // Bodies without stamina report zero forever.
};

// An animal's foot on the ground, or in water deeper than its paws.
[[nodiscard]] WorldSound AnimalStep(const GroundSurface& ground, bool wading, const glm::vec3& at);

// --- Weather ----------------------------------------------------------------

struct WeatherHeard {
    glm::vec2 wind_mps{0.0f};
    float precipitation = 0.0f;
    bool snow = false;
    float storm = 0.0f;
};

// One intact solid in world metres. Bounds are those of the stamped collision, even
// when a kit changes the material or the renderer switches detail.
struct StructureSurface {
    std::uint64_t key = 0;
    glm::vec3 low{}, high{};
    std::string material;
};

// A supporting top for a foot, or any face for a weapon or prop.
[[nodiscard]] const StructureSurface*
StructureAt(std::span<const StructureSurface> surfaces, const glm::vec3& at, bool floor);

class StructureSounds {
public:
    [[nodiscard]] std::vector<WorldSound> Wind(std::span<const StructureSurface> surfaces,
                                               const glm::vec3& listener,
                                               const WeatherHeard& weather,
                                               std::uint64_t tick);
    [[nodiscard]] static WorldSound Load(const WorldSound& contact);

private:
    std::map<std::uint64_t, std::uint64_t> m_next;
};

struct ListenerPlace {
    glm::vec3 position{0.0f};
    float openness = 1.0f; // 0 enclosed, 1 open sky; measured around the listener.
    bool underwater = false;
    // Towards the open side of a sheltered place; shorter the more evenly it is open.
    glm::vec3 opening{0.0f};
};

struct TreeHeard {
    glm::vec3 position{0.0f};
    float precipitation = 0.0f;
};

// Smooths how sheltered the listener is, so that a cave mouth is heard over several metres
// and not at one step. Snaps when the listener is somewhere else altogether.
class ShelterGlide {
public:
    [[nodiscard]] ListenerPlace Follow(ListenerPlace place, float dt);

private:
    glm::vec3 m_position{0.0f};
    glm::vec3 m_opening{0.0f};
    float m_openness = 1.0f;
    bool m_started = false;
};

// Wind and rain in the open and as heard from cover, leaves and the shore moving
// with them, and the air of an enclosed or flooded place. Request every frame.
[[nodiscard]] std::vector<WorldSound> SurroundingSounds(const ListenerPlace& place,
                                                        const WeatherHeard& weather,
                                                        const std::optional<TreeHeard>& tree,
                                                        const std::optional<glm::vec3>& shore);

struct StrikeHeard {
    std::uint64_t tick = 0;
    glm::vec3 position{0.0f};
    float magnitude = 0.0f;
    float distance_m = 0.0f;
};
[[nodiscard]] WorldSound ThunderSound(const StrikeHeard& strike);
// Every arrival of a strike (see ArrivalsOf): the clap itself and each reflection, each with its
// own delay since the flash, level and muffling. The mixer already attenuates by distance from
// the strike's place, so only what the strike's surroundings add is carried in the gain.
[[nodiscard]] std::vector<WorldSound> ThunderSounds(const StrikeHeard& strike,
                                                    const ThunderArrivals& arrivals);

// --- Fire -------------------------------------------------------------------

enum class FirePhase : std::uint8_t {
    Unburnt,
    Burning,
    Burnt
};

struct FireSource {
    std::uint64_t key = 0; // Stable while the object exists, never zero.
    glm::vec3 position{0.0f};
    FirePhase phase = FirePhase::Unburnt;
    float fuel = 0.0f; // Fractions in [0, 1].
    float moisture = 0.0f;
    float embers = 0.0f;
    float heat = 0.0f;     // Of the flame, or of an object that has not caught yet.
    float wind_mps = 0.0f; // At the fire, independent of shelter around the listener.
    // The reporter measured rain, shelter and wind at this fire: `moisture` and `wind_mps`
    // already hold them and nobody samples the weather for it again.
    bool weathered = false;
};

// Follows objects that can burn. An object first seen burning is heard burning,
// but not catching fire: nobody saw that happen.
class FireSounds {
public:
    static constexpr float kRangeM = 60.0f;
    static constexpr std::size_t kMaxFires = 12;
    // Whether a source burns, glows or is hot enough to be heard at all.
    [[nodiscard]] static bool Lit(const FireSource& source);
    // The indices of the sources Frame would sound: the nearest lit ones in range, nearest first.
    // Callers that need weather for each fire ask for it of these only.
    [[nodiscard]] static std::vector<std::size_t> Nearest(std::span<const FireSource> sources,
                                                          const glm::vec3& listener);
    // The indices of the sources in range whose phase differs from the last Frame: the ones
    // that give a one-shot (catch, douse, collapse) this frame, lit or not. Call before Frame.
    [[nodiscard]] std::vector<std::size_t> Changing(std::span<const FireSource> sources,
                                                    const glm::vec3& listener) const;
    // All sources in range this frame; keeps the nearest fires.
    [[nodiscard]] std::vector<WorldSound>
    Frame(std::span<const FireSource> sources, const glm::vec3& listener, float precipitation);
    // The same, with single crackles and pops at uneven moments of the time that passes.
    [[nodiscard]] std::vector<WorldSound> Frame(std::span<const FireSource> sources,
                                                const glm::vec3& listener,
                                                float precipitation,
                                                float dt);

private:
    void Crackle(std::span<const std::pair<float, const FireSource*>> lit,
                 float dt,
                 std::vector<WorldSound>& out);

    std::map<std::uint64_t, FirePhase> m_seen;
    std::map<std::uint64_t, double> m_next_snap; // By fire, on m_clock.
    double m_clock = 0.0;
};

// How much of the sky is open above each fire, measured by the host with a few world rays. A
// fire is measured again once a second and no more than kMeasuresPerFrame in one frame, so the
// rays of many fires spread over frames and a fire does not cost rays every frame.
class FireShelter {
public:
    static constexpr float kRefreshS = 1.0f;
    static constexpr std::size_t kMeasuresPerFrame = 4;
    // The frame's first call. Fires nobody asked about for a while are forgotten.
    void BeginFrame(float dt);
    // The shelter of a fire in 0..1. `measure` runs only when the fire has none or its value
    // is old, and the frame has a measure left; otherwise the last value, or `fallback` for a
    // fire never measured.
    [[nodiscard]] float
    At(std::uint64_t key, float fallback, const std::function<float()>& measure);

private:
    struct Entry {
        float shelter = 0.0f;
        float age_s = 0.0f;
    };
    static constexpr float kForgetS = 10.0f;
    std::map<std::uint64_t, Entry> m_fires;
    std::size_t m_measured = 0;
};

// --- Animals ----------------------------------------------------------------

enum class AnimalDoing : std::uint8_t {
    Quiet,
    Eating,
    Drinking,
    Sleeping,
    Fleeing,
    Hunting,
    Threatening, // a hunter that warns a player: always heard, before any other voice
};

// Where the sounds of an animal's movement come from. Exactly one source.
enum class AnimalMovement : std::uint8_t {
    DrawnFeet, // Contacts of its walk clip, reported elsewhere.
    Derived,   // No feet to follow: steps from speed and body size.
    Wings,     // A flier never steps.
};

struct AnimalHeard {
    std::uint64_t key = 0;
    std::string_view species{}; // Empty when the world does not know it.
    glm::vec3 position{0.0f};
    float hip_height_m = 0.5f;
    AnimalMovement movement = AnimalMovement::Derived;
    AnimalDoing doing = AnimalDoing::Quiet;
    std::optional<std::uint64_t> warning_tick{}; // Start tick of an active Warn stage.
    float voice = 1.0f;
};

// The distance between two beats of a trot, in which diagonal feet land together, from
// Alexander (1976): stride / hip height = 2.3 * (speed^2 / (g * hip height))^0.3.
[[nodiscard]] float AnimalStepLength(float hip_height_m, float speed_mps) noexcept;

struct AnimalFrame {
    std::vector<glm::vec3> steps;      // Derived steps only; the ground names the sound.
    std::vector<WorldSound> sounds;    // Voices and wingbeats.
    std::vector<std::string> silenced; // Ambient calls withheld throughout each warning.
};

// A voice when an animal starts to flee, hunt, eat, drink, sleep or threaten. First sight of an
// animal is not a change, unless it threatens.
class AnimalSounds {
public:
    static constexpr float kCallRangeM = 50.0f;
    static constexpr float kStepRangeM = 35.0f;
    static constexpr float kEatRangeM = 20.0f;
    static constexpr float kSleepRangeM = 18.0f;
    static constexpr std::size_t kMaxVoices = 3; // New voices of a frame: the nearest.
    // An animal that wavers between two actions does not repeat itself.
    static constexpr float kVoiceRestS = 4.0f;

    // Every living animal within kCallRangeM.
    [[nodiscard]] AnimalFrame
    Frame(std::span<const AnimalHeard> animals, const glm::vec3& listener, float dt);

private:
    struct Seen {
        glm::vec3 position{0.0f};
        float speed_mps = 0.0f;
        float phase = 0.0f; // Of the current step or wingbeat.
        float rest_s = 0.0f;
        AnimalDoing doing = AnimalDoing::Quiet;
        std::optional<std::uint64_t> warning_tick{};
        bool walking = false;
        bool flying = false;
    };
    std::map<std::uint64_t, Seen> m_seen;
};

// One frame of the living world. Even a paused or scripted frame clears yesterday's
// suppression. Leaving the world also forgets which animals have already called.
class AnimalSoundFrame {
public:
    AnimalSoundFrame(AnimalSounds& animals, std::vector<std::string>& silenced, bool in_game)
        : m_animals(animals)
        , m_silenced(silenced) {
        m_silenced.clear();
        if (!in_game)
            m_animals = {};
    }

    [[nodiscard]] AnimalFrame Update(std::span<const AnimalHeard> heard,
                                     const glm::vec3& listener,
                                     float dt,
                                     const auto& select_ambient) {
        auto frame = m_animals.Frame(heard, listener, dt);
        m_silenced = std::move(frame.silenced);
        select_ambient();
        return frame;
    }

private:
    AnimalSounds& m_animals;
    std::vector<std::string>& m_silenced;
};

// A colony is heard when food reaches the nest.
struct NestHeard {
    std::uint64_t key = 0;
    glm::vec3 position{0.0f};
    std::uint64_t deliveries = 0; // By every forager of the nest.
    std::size_t foragers = 0;
};

// An animal of a kind that the sound library has no call for speaks with the shared
// "unknown" one. Without a library nothing changes.
void UseKnownVoices(const SoundLibrary* library, std::span<AnimalHeard> animals);

class ColonySounds {
public:
    static constexpr float kRangeM = 25.0f;
    static constexpr float kRestS = 1.0f; // Deliveries closer together are one sound.

    [[nodiscard]] std::vector<WorldSound> Frame(std::span<const NestHeard> nests, float dt);

private:
    struct Seen {
        std::uint64_t deliveries = 0;
        std::size_t foragers = 0;
        float rest_s = 0.0f;
    };
    std::map<std::uint64_t, Seen> m_seen;
};

// Events of the player's own work on the world. A dig is an impact on its ground instead.
namespace VerbEvent {
inline constexpr const char* kPlant = "farm_plant";
inline constexpr const char* kWater = "farm_water";
inline constexpr const char* kFertilize = "farm_fertilize";
inline constexpr const char* kHarvest = "farm_harvest";
inline constexpr const char* kPlaceTerrain = "terraform_place";
inline constexpr const char* kPourWater = "water_rush";
inline constexpr std::array kAll{kPlant, kWater, kFertilize, kHarvest, kPlaceTerrain, kPourWater};
} // namespace VerbEvent

// One world's history. Never saved or hashed.
struct WorldSoundState {
    SoundGaps gaps;
    BodyMotionSounds motion;
    ShelterGlide shelter;
    FireSounds fire;
    FireShelter fireShelter;
    StructureSounds structures;
    AnimalSounds animals;
    ColonySounds colonies;
    WeatherHeard weather;
    bool danger = false;
    std::optional<TreeHeard> tree;
    std::optional<glm::vec3> shore;
    // Fires that are not burning objects of the registry, such as a camp fire. Hand in
    // all of them every frame; whoever owns the fire fills this before the frame's audio.
    std::vector<FireSource> fires;
    // Handed in by other parts of the client before the frame's audio. Dropped if it is silent.
    std::vector<WorldSound> handed;
};

} // namespace Luminumbra::Client::Audio
