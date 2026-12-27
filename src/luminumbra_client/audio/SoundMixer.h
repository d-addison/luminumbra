#pragma once

// The sound engine's mixer. The game says what sounds and where; the mixer picks
// recordings, decides which 64 layers are worth rendering, and produces 48 kHz
// stereo. It only reads what it is given and never reports back to simulation.
//
//   control thread  everything except MixInto
//   audio thread    MixInto: no allocation, no lock, no file, no waiting
//
// Nothing here knows about a device, so a test can call MixInto itself (see
// OfflineSoundRender.h). Stop calling MixInto before destroying the mixer.
// See docs/audio-sound-engine.md.

#include "audio/SoundClips.h"
#include "audio/SoundEvents.h"
#include "audio/Spatializer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace Luminumbra::Client::Audio {

// Extension point for effects on a whole bus, such as those a mod supplies.
// Audio thread: the same rules as ISpatializer::RenderVoice.
class IBusEffect {
public:
    IBusEffect() = default;
    virtual ~IBusEffect() = default;
    IBusEffect(const IBusEffect&) = delete;
    IBusEffect& operator=(const IBusEffect&) = delete;
    virtual void Process(StereoMix mix) noexcept = 0;
};

// The presets are the list in luminumbra_common/core/MixPresets.h.
using SoundPreset = MixPresetId;
inline constexpr std::size_t kSoundPresetCount = luminumbra::core::mix_presets::kCount;

struct SoundPresetMix {
    std::string_view name;
    std::array<float, kMixBusCount> bus_trim_db;
    float output_gain_db;
    float target_lufs;  // Average of a varied scene, which the offline mix test checks.
    float max_5s_lufs;  // The loudness guard turns the mix down above this.
    float true_peak_db; // Limiter ceiling.
};

[[nodiscard]] const SoundPresetMix& PresetMix(SoundPreset preset) noexcept;
[[nodiscard]] std::optional<SoundPreset> FindSoundPreset(std::string_view name) noexcept;

inline constexpr float kMaxStartDelayS = 0.5f;

struct SoundHandle {
    std::uint64_t value = 0;
    [[nodiscard]] explicit operator bool() const noexcept {
        return value != 0;
    }
    friend bool operator==(SoundHandle, SoundHandle) = default;
};

// What the world says about a sound right now.
struct SoundState {
    glm::vec3 position{0.0f};
    SoundParameters parameters{1.0f, 0.0f, 0.0f, 0.0f}; // See SoundParameter.
    float gain_db = 0.0f;
    float pitch = 1.0f;
    // Muffling the world itself puts on this sound, such as the walls and air a thunder clap
    // passed through. Added to what the event's own curves and the spatializer do.
    float lowpass_hz = kOpenLowpassHz;
};

struct SoundRequest {
    std::uint32_t event = 0; // Index from SoundLibrary::Find or Resolve.
    SoundState state{};
    // Nonzero: identifies one world happening. A second request with the same id
    // (a server confirmation, a replayed prediction) stays silent.
    std::uint64_t event_id = 0;
    // Seconds until the sound starts, at most kMaxStartDelayS. Exact to the sample, which a
    // request made on a game update is not.
    float delay_s = 0.0f;
    // A reflection of a sound that already started. It does not count against the event's
    // instance limit or its minimum interval; the voice budget and bus caps still hold.
    bool echo = false;
};

struct SoundMixerConfig {
    SoundLibrary library;
    SoundClipDecoder decoder;
    std::unique_ptr<ISpatializer> spatializer; // Null: pan only.
    std::array<std::unique_ptr<IBusEffect>, kMixBusCount> bus_effects{};
    std::uint32_t seed = 1;
    std::size_t voice_budget = kMaxRenderedVoices;
    // Music, ambient, sfx, events, ui, dialogue.
    std::array<std::size_t, kMixBusCount> bus_caps{4, 40, 32, 12, 8, 8};
    bool telemetry = false; // Counts only; never timings.
};

struct SoundMixerCounters {
    std::uint64_t started = 0;
    std::uint64_t duplicate = 0; // Same event_id again.
    std::uint64_t too_soon = 0;  // Inside min_interval_s.
    std::uint64_t out_of_range = 0;
    std::uint64_t not_loaded = 0; // No recording was decoded yet.
    std::uint64_t refused = 0;    // Everything playing mattered more.
    std::uint64_t displaced = 0;  // Rendered layers that lost their place to others.
};

// How far a sound has played. `from_audio`: the number is where the audio thread is in the
// recording, which is what the ear hears (up to the output delay, see docs); otherwise it
// is the control thread's estimate, used while the sound is not rendered or waits to start.
struct SoundClock {
    double seconds = 0.0;
    bool from_audio = false;
};

class SoundMixer {
public:
    explicit SoundMixer(SoundMixerConfig config);
    ~SoundMixer();
    SoundMixer(const SoundMixer&) = delete;
    SoundMixer& operator=(const SoundMixer&) = delete;

    [[nodiscard]] const SoundLibrary& Library() const noexcept;
    [[nodiscard]] SoundClipStore& Clips() noexcept;

    // An empty handle means nothing plays.
    SoundHandle Play(const SoundRequest& request);
    // The world took it back: fade the sound out and ignore the id from now on.
    void Reject(std::uint64_t event_id);

    // For looping events. Call every update while the world state holds; the sound
    // fades out when the calls stop, and a return before then picks it up again.
    // Another event under the same key crossfades. start_above and stop_below
    // apply to the intensity. A one-shot event is refused.
    SoundHandle Sustain(std::uint64_t key, const SoundRequest& request);

    void Set(SoundHandle handle, const SoundState& state);
    void Stop(SoundHandle handle, float fade_s = 0.05f);
    [[nodiscard]] bool IsPlaying(SoundHandle handle) const noexcept;
    // Teleport or new world: end every sound that belongs to the old place.
    // Interface, music and speech carry on.
    void ResetWorld(float fade_s = 0.15f);
    // New world: its event ids start over, so they may repeat old ones.
    void ForgetEventIds();

    void SetListener(const ListenerPose& listener);
    void SetMasterGain(float gain);
    void SetBusGain(MixBus bus, float gain);
    void SetPreset(SoundPreset preset);
    void SetHeadphones(bool headphones);
    // Pitch change of moving sources and a moving listener (see DopplerShift.h). Off by
    // default. Moving without a jump only: a teleport, ResetWorld or a new world adds none.
    void SetDoppler(bool on);
    [[nodiscard]] bool Doppler() const noexcept;
    [[nodiscard]] bool HasHeadphoneMode() const noexcept;

    // Once per game update, after the calls above.
    void Update(float dt_s);

    // Adds the mix to interleaved stereo, then limits the sum. Any frame count.
    // Output is TruePeakLimiter::kLatencyFrames late.
    void MixInto(std::span<float> interleaved_stereo) noexcept;

    struct VoiceInfo {
        SoundHandle handle;
        std::uint32_t event = 0;
        std::uint32_t layer = 0;
        std::uint32_t clip = 0; // Index into SoundLibrary::ClipPaths(); 0 for synthesis.
        float audibility_lufs = 0.0f;
    };
    // Layers rendered since the last update, by slot. Valid until the next one.
    [[nodiscard]] std::span<const VoiceInfo> Rendered() const noexcept;
    [[nodiscard]] std::size_t PlayingCount() const noexcept;
    // Control thread. Empty once the handle no longer names a sound. Looks at the first layer.
    [[nodiscard]] std::optional<SoundClock> PlayClock(SoundHandle handle) const noexcept;

    // Lent recordings (see SoundClipStore::Lend), kept alive until the audio thread cannot
    // read them. The audio thread keeps a plain pointer to a clip until it has taken a newer
    // target in which the sound is gone, and renders one more block with the old one. So
    // RecallClip does not free: the recording goes to a list that Update empties once
    // the audio thread has rendered kRetireBlocks blocks past an update that no longer names
    // it, counted in blocks the audio thread really rendered, never in time. A stalled or
    // stopped device keeps them until the mixer is destroyed. Control thread.
    static constexpr std::uint64_t kRetireBlocks = 3;
    void LendClip(std::size_t index, std::shared_ptr<const SoundClip> clip);
    void RecallClip(std::size_t index);
    // Recalled recordings the audio thread may still read.
    [[nodiscard]] std::size_t RetiredClips() const noexcept;
    // Blocks the audio thread has rendered, from the start of the mixer.
    [[nodiscard]] std::uint64_t AudioBlocks() const noexcept;
    [[nodiscard]] const SoundMixerCounters& Counters() const noexcept;
    [[nodiscard]] float DuckDb() const noexcept;
    // Lowest gain the limiter used in the last block, and the guard's reduction.
    [[nodiscard]] float LimiterGain() const noexcept;
    [[nodiscard]] float GuardReductionDb() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace Luminumbra::Client::Audio
