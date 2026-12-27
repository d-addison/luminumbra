#pragma once

// Sound events as data. An event names what happened ("footstep_stone"); its
// layers say which recordings or synthesis make the sound and how surface
// wetness, wear and intensity change it. See docs/audio-sound-engine.md.
//
// Which event a material plays comes from data/common/physical_materials.json
// (footstep, impact, scrape). Nothing here repeats that mapping.

#include "audio/VoiceMixPolicy.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::Audio {

inline constexpr std::string_view kSoundEventsSchema = "luminumbra.sound_events.v1";
inline constexpr std::size_t kMaxSoundEvents = 4'096;
inline constexpr std::size_t kMaxSoundLayers = 4;
inline constexpr std::size_t kMaxLayerClips = 64;
inline constexpr std::size_t kMaxSoundEventBytes = 4u * 1024u * 1024u;

// World state that shapes a playing sound, each in [0, 1].
enum class SoundParameter : std::uint8_t {
    Intensity = 0,
    Wetness,
    Wear,
    Cover, // 0 under open sky, 1 deep inside: how much is between it and the listener.
    Count
};
inline constexpr std::size_t kSoundParameterCount = static_cast<std::size_t>(SoundParameter::Count);
using SoundParameters = std::array<float, kSoundParameterCount>;

// What a sound is in the scene. The role sets the default level, bus and
// priority, so one table holds the balance of the whole game.
enum class SoundRole : std::uint8_t {
    Wind = 0,
    Foliage,
    Rain,
    RainDrops,
    Thunder,
    Insects,
    Birds,
    Creature,
    Footstep,
    Impact,
    Strain, // Scrape, creak, rope and wood under load.
    Debris,
    Fire,
    Drip,
    Water,
    RoomAir,
    Magic,
    Interface,
    Voice,
    Music,
    Count,
};
inline constexpr std::size_t kSoundRoleCount = static_cast<std::size_t>(SoundRole::Count);

struct RoleMix {
    std::string_view name;
    MixBus bus;
    std::uint8_t priority;
    // Loudness at the listener with the source at its reference distance.
    // Beds: typical level. Short sounds: loudest 400 ms.
    float level_lufs;
    bool measured; // False: not in the accepted demo, chosen to sit with it.
};

[[nodiscard]] const RoleMix& DefaultRoleMix(SoundRole role) noexcept;

struct SoundCurve {
    static constexpr std::size_t kMaxPoints = 8;
    struct Point {
        float x = 0.0f;
        float y = 0.0f;
    };
    std::array<Point, kMaxPoints> points{};
    std::size_t count = 0;

    // `neutral` when the curve is absent; held flat outside its points.
    [[nodiscard]] float At(float x, float neutral) const noexcept;
};

struct SoundModulation {
    SoundCurve gain_db;
    SoundCurve pitch; // Ratio.
    SoundCurve lowpass_hz;
};

inline constexpr float kOpenLowpassHz = 20'000.0f;

enum class SynthKind : std::uint8_t {
    None = 0,
    Noise,
    Impact,
    Drops
};

struct SynthMode {
    float hz = 0.0f;
    float decay_s = 0.0f;
    float gain = 0.0f;
};

struct SynthSpec {
    static constexpr std::size_t kMaxModes = 12;
    SynthKind kind = SynthKind::None;
    float low_hz = 100.0f;
    float high_hz = 4'000.0f;
    // Noise: how far gusts move the level, and how often they come.
    float gust_depth = 0.0f;
    float gust_hz = 0.2f;
    // Impact: struck resonances and the share of contact noise.
    std::array<SynthMode, kMaxModes> modes{};
    std::size_t mode_count = 0;
    float noise = 0.0f;
    float noise_decay_s = 0.01f;
    // Drops: mean count per second at full intensity, and the ring of one drop.
    float rate_hz = 0.0f;
    float decay_s = 0.02f;
};

struct SoundLayer {
    std::vector<std::uint32_t> clips; // Indices into SoundLibrary::ClipPaths().
    SynthSpec synth;
    float gain_db = 0.0f;
    float gain_jitter_db = 0.0f;
    float pitch_jitter = 0.0f; // Semitones either way.
    float delay_min_s = 0.0f;
    float delay_max_s = 0.0f;
    bool loop = false;
    float loop_crossfade_s = 0.0f;
    std::array<SoundModulation, kSoundParameterCount> modulation{};
};

struct SoundEvent {
    std::string name;
    SoundRole role = SoundRole::Impact;
    MixBus bus = MixBus::Sfx;
    std::uint8_t priority = VoicePriority::kNormal;
    float level_lufs = -24.0f;
    bool spatial = true;
    float min_distance_m = 1.0f; // Reference distance: full level at or inside it.
    float max_distance_m = 60.0f;
    float radius_m = 0.0f;
    float reverb_send = 1.0f;
    // Weather and distant life all around. It has no single place that could be hidden, so
    // no path is searched for it; its cover curves say what shelter does.
    bool surrounds = false;
    float fade_in_s = 0.0f;
    float fade_out_s = 0.1f;
    // A sustained sound starts above the first intensity and ends below the second.
    float start_above = 0.0f;
    float stop_below = 0.0f;
    std::uint32_t max_instances = 8;
    float min_interval_s = 0.0f;
    float duck_beds_db = 0.0f; // Zero or negative: how far ambience and music step back.
    // Declared, but no recording is approved yet: silent and reported, never replaced by
    // something else. Such an event has no layers.
    bool awaits_recording = false;
    std::vector<SoundLayer> layers;

    [[nodiscard]] bool Loops() const noexcept;
};

} // namespace Luminumbra::Client::Audio

namespace Luminumbra::Materials {
struct SoundBinding;
class PhysicalMaterialRegistry;
} // namespace Luminumbra::Materials

namespace Luminumbra::Client::Audio {

// Immutable once parsed.
class SoundLibrary {
public:
    // Throws std::invalid_argument naming the event and field at fault.
    [[nodiscard]] static SoundLibrary Parse(std::string_view json);

    // This library with more events, built in code instead of read from a file. Clip numbers in
    // the layers of `events` count into `paths`, which follow the clips already listed.
    // Event numbers of the old events change: look them up again with Find. Throws
    // std::invalid_argument for a name that is empty or already taken, a clip number out of
    // range, or too many events.
    [[nodiscard]] static SoundLibrary Extended(SoundLibrary base,
                                               std::vector<SoundEvent> events,
                                               const std::vector<std::string>& paths);

    [[nodiscard]] std::optional<std::uint32_t> Find(std::string_view name) const;
    [[nodiscard]] const std::vector<SoundEvent>& Events() const noexcept {
        return m_events;
    }
    [[nodiscard]] const std::vector<std::string>& ClipPaths() const noexcept {
        return m_clip_paths;
    }

    struct Resolved {
        std::uint32_t event = 0;
        float gain_db = 0.0f;
        float pitch = 1.0f;
    };
    // The material's own event, or its authored fallback, or nothing. An own event that
    // awaits its recording is still the answer: the fallback would hide that it is silent.
    [[nodiscard]] std::optional<Resolved> Resolve(const Materials::SoundBinding& binding) const;

    // "material.action" for each binding that would be silent. Empty means full coverage.
    [[nodiscard]] std::vector<std::string>
    UnmappedMaterials(const Materials::PhysicalMaterialRegistry& materials) const;

    // Events that are declared but silent until a recording is approved, ascending.
    [[nodiscard]] std::vector<std::string> AwaitingRecordings() const;

private:
    std::vector<SoundEvent> m_events; // Ascending by name.
    std::vector<std::string> m_clip_paths;
};

} // namespace Luminumbra::Client::Audio
