#include "audio/SoundMixer.h"

#include "audio/DopplerShift.h"
#include "audio/LoudnessMeter.h"
#include "audio/MasterChain.h"
#include "audio/SoundSynth.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Audio {
namespace {

constexpr std::uint32_t kNoClip = std::numeric_limits<std::uint32_t>::max();
constexpr float kInaudibleLufs = -70.0f;
constexpr float kKeepPlaceDb = 3.0f;
constexpr float kMaxReverbCompensation = 4.0f;
constexpr float kSustainGraceSeconds = 0.25f;
constexpr double kLeadFrames = 4'800.0; // A delayed layer takes its slot this early.
constexpr std::size_t kRememberedIds = 1'024;
constexpr float kDuckDownDbPerSecond = 1.5f;
constexpr float kDuckUpDbPerSecond = 1.2f;
constexpr float kMaxNormaliseDb = 40.0f;

// What the mixer adds to a preset's bus balance (the list is luminumbra_common/core/MixPresets.h).
// Targets are integrated LUFS. The demo the owner accepted measures -25.5, inside the plan's -24
// +/-2. The cinematic preset sits four decibels under it (its mix policy: -18 against -14 dBFS).
//
// The output gain must also take back what the cinematic bus trims add. On the six equal
// reference stems of the mix policy (VoiceMixPolicy.h) the trims {+2, +2, -2, +1, -4, 0} dB give
//   10 log10( (10^0.2 + 10^0.2 + 10^-0.2 + 10^0.1 + 10^-0.4 + 10^0) / 6 )
//   = 10 log10( (1.5849 + 1.5849 + 0.6310 + 1.2589 + 0.3981 + 1.0) / 6 ) = +0.32 dB,
// so output_gain_db = -4.00 - 0.32 = -4.32. The policy's master trim differs by the same 4.32 dB
// (-6.10 against -1.78). The three buses of the demo scene are not weighted equally, so the
// scene's own offset lies between -2 and +2 dB; default_mix_test prints the measured value.
// Target 5 s window: -21 - 4 = -25. True peak: the limiter ceiling of the policy preset.
struct PresetLevels {
    float output_gain_db;
    float target_lufs;
    float max_5s_lufs;
    float true_peak_db;
};
constexpr std::array<PresetLevels, kSoundPresetCount> kLevels{{
    {0.0f, -25.5f, -21.0f, -1.3f},   // stylised_readable
    {-4.32f, -29.5f, -25.0f, -1.5f}, // cinematic
}};

constexpr std::array<SoundPresetMix, kSoundPresetCount> kPresets = [] {
    std::array<SoundPresetMix, kSoundPresetCount> out{};
    for (std::size_t i = 0; i < kSoundPresetCount; ++i) {
        const auto& entry = luminumbra::core::mix_presets::kList[i];
        out[i] = {entry.name,
                  entry.bus_trim_db,
                  kLevels[i].output_gain_db,
                  kLevels[i].target_lufs,
                  kLevels[i].max_5s_lufs,
                  kLevels[i].true_peak_db};
    }
    return out;
}();

// Everything the audio thread needs for one layer.
struct VoiceTarget {
    std::uint64_t sound = 0; // 0: empty slot.
    const SoundClip* clip = nullptr;
    const SynthSpec* synth = nullptr;
    double cursor = 0.0; // Used only when the voice starts. Negative: frames still to wait.
    double loop_crossfade = 0.0;
    glm::vec3 position{0.0f};
    float radius_m = 0.0f;
    float reverb_send = 0.0f;
    float gain = 0.0f;
    float pitch = 1.0f;
    float lowpass_hz = kOpenLowpassHz;
    float density = 1.0f;
    std::uint32_t seed = 1;
    std::uint8_t bus = 0;
    bool loop = false;
    bool spatial = true;
    bool snap = false; // Start at full level, to keep the attack.
};

struct MixTarget {
    std::array<VoiceTarget, kMaxRenderedVoices> voices{};
    ListenerPose listener{};
    bool headphones = true;
    float output_gain = 1.0f;
    float max_lufs = -21.0f;
    float ceiling = 0.86f;
};

// Newest value from one writer to one reader. Neither side ever waits.
template<typename T>
class LatestValue {
public:
    T& Writer() noexcept {
        return m_values[m_write];
    }
    void Publish() noexcept {
        m_write = m_shared.exchange(m_write | kFresh, std::memory_order_acq_rel) & kIndex;
    }
    const T& Read() noexcept {
        if (m_shared.load(std::memory_order_relaxed) & kFresh)
            m_read = m_shared.exchange(m_read, std::memory_order_acq_rel) & kIndex;
        return m_values[m_read];
    }

private:
    static constexpr std::uint8_t kFresh = 4;
    static constexpr std::uint8_t kIndex = 3;
    std::array<T, 3> m_values{};
    std::atomic<std::uint8_t> m_shared{1};
    std::uint8_t m_write = 0;
    std::uint8_t m_read = 2;
};

static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<float>::is_always_lock_free);

using Block = std::array<float, kMixBlockFrames>;

// Audio-thread state of one slot.
class Voice {
public:
    [[nodiscard]] std::uint64_t Sound() const noexcept {
        return m_now.sound;
    }
    [[nodiscard]] bool Ended() const noexcept {
        return m_ended;
    }
    // Frames of the recording played so far; zero while it still waits to start.
    [[nodiscard]] double Played() const noexcept {
        return std::max(0.0, m_cursor);
    }
    [[nodiscard]] const VoiceTarget& Now() const noexcept {
        return m_now;
    }

    void Start(const VoiceTarget& target) noexcept {
        m_now = target;
        m_cursor = target.cursor;
        m_gain = target.snap ? target.gain : 0.0f;
        m_pitch = target.pitch;
        m_lowpass = OnePoleStep(target.lowpass_hz);
        m_filter = {};
        m_filtering = target.lowpass_hz < kOpenLowpassHz;
        m_ended = false;
        if (target.synth)
            m_synth.Start(*target.synth,
                          target.seed,
                          target.pitch,
                          std::max(target.cursor, 0.0) / (kMixSampleRate * target.pitch));
    }
    void Follow(const VoiceTarget& target) noexcept {
        m_now = target;
    }
    void Clear() noexcept {
        m_now = {};
        m_ended = false;
    }

    // Overwrites both sides; a mono source fills only `left`. `leaving` fades to silence
    // within the block.
    void Render(bool leaving, Block& left, Block& right) noexcept {
        left.fill(0.0f);
        right.fill(0.0f);
        // The game may update slower than blocks run, so targets are approached, not jumped to.
        const float wanted = leaving ? 0.0f : m_gain + (m_now.gain - m_gain) * kApproach;
        const float pitch_to = m_pitch + (m_now.pitch - m_pitch) * kApproach;
        std::size_t begin = 0;
        if (m_cursor < 0.0) {
            const auto wait = std::max<std::int64_t>(0, std::llround(-m_cursor));
            begin = std::min(kMixBlockFrames, static_cast<std::size_t>(wait));
            m_cursor = begin == static_cast<std::size_t>(wait)
                           ? 0.0
                           : std::min(0.0, m_cursor + static_cast<double>(begin));
        }
        const bool stereo = Stereo();
        if (begin < kMixBlockFrames) {
            if (m_now.synth)
                m_ended = !m_synth.Render(
                    *m_now.synth, std::span(left).subspan(begin), pitch_to, m_now.density);
            else if (m_now.clip)
                ReadClip(begin, pitch_to, left, right);
        }
        m_pitch = pitch_to;

        m_lowpass += (OnePoleStep(m_now.lowpass_hz) - m_lowpass) * kApproach;
        // Once on, the filter stays on: switching it out would click.
        if (!m_filtering && m_now.lowpass_hz < kOpenLowpassHz) {
            m_filtering = true;
            m_filter = {left[0], right[0]};
        }
        if (m_filtering) {
            Filter(left, m_filter[0]);
            if (stereo)
                Filter(right, m_filter[1]);
        }
        const float step = (wanted - m_gain) / static_cast<float>(kMixBlockFrames);
        for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
            m_gain += step;
            left[i] *= m_gain;
            right[i] *= m_gain;
        }
        m_gain = wanted;
    }

    [[nodiscard]] bool Stereo() const noexcept {
        return m_now.clip && m_now.clip->channels == 2;
    }

private:
    static constexpr float kApproach = 0.4f;

    [[nodiscard]] float Sample(std::ptrdiff_t frame, std::size_t channel) const noexcept {
        const auto frames = static_cast<std::ptrdiff_t>(m_now.clip->Frames());
        if (m_now.loop && m_now.loop_crossfade < 1.0)
            frame = (frame + frames) % frames;
        if (frame < 0 || frame >= frames)
            return 0.0f;
        return m_now.clip->Sample(static_cast<std::size_t>(frame) * m_now.clip->channels + channel);
    }

    // Cubic interpolation between frames.
    [[nodiscard]] float At(double cursor, std::size_t channel) const noexcept {
        const double whole = std::floor(cursor);
        const auto frame = static_cast<std::ptrdiff_t>(whole);
        const auto t = static_cast<float>(cursor - whole);
        const float b = Sample(frame, channel);
        if (t == 0.0f)
            return b;
        const float a = Sample(frame - 1, channel);
        const float c = Sample(frame + 1, channel);
        const float d = Sample(frame + 2, channel);
        return b + 0.5f * t *
                       (c - a +
                        t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
    }

    void ReadClip(std::size_t begin, float pitch_to, Block& left, Block& right) noexcept {
        const auto frames = static_cast<double>(m_now.clip->Frames());
        const double overlap = m_now.loop ? m_now.loop_crossfade : 0.0;
        const double seam = frames - overlap;
        const bool stereo = Stereo();
        double pitch = m_pitch;
        const double pitch_step =
            (static_cast<double>(pitch_to) - pitch) / static_cast<double>(kMixBlockFrames);
        for (std::size_t i = begin; i < kMixBlockFrames; ++i) {
            if (m_cursor >= frames) {
                if (!m_now.loop) {
                    m_ended = true;
                    return;
                }
                m_cursor -= seam;
            }
            float out_gain = 1.0f;
            float in_gain = 0.0f;
            if (overlap >= 1.0 && m_cursor > seam) {
                const auto t = static_cast<float>((m_cursor - seam) / overlap);
                out_gain = std::sqrt(1.0f - t);
                in_gain = std::sqrt(t);
            }
            left[i] = At(m_cursor, 0) * out_gain;
            if (stereo)
                right[i] = At(m_cursor, 1) * out_gain;
            if (in_gain > 0.0f) {
                left[i] += At(m_cursor - seam, 0) * in_gain;
                if (stereo)
                    right[i] += At(m_cursor - seam, 1) * in_gain;
            }
            m_cursor += pitch;
            pitch += pitch_step;
        }
    }

    void Filter(Block& samples, float& state) noexcept {
        for (float& sample : samples) {
            state += (sample - state) * m_lowpass;
            sample = state;
        }
        if (std::abs(state) < 1e-15f)
            state = 0.0f;
    }

    VoiceTarget m_now{};
    SynthVoice m_synth{};
    double m_cursor = 0.0;
    float m_gain = 0.0f;
    float m_pitch = 1.0f;
    float m_lowpass = 1.0f;
    std::array<float, 2> m_filter{};
    bool m_filtering = false;
    bool m_ended = false;
};

struct Layer {
    bool present = false;
    bool heard = false; // Rendered at least once.
    bool displaced = false;
    bool settled = false; // Waited for its first scene.
    std::uint32_t clip = kNoClip;
    std::uint32_t seed = 1;
    double cursor = 0.0;
    float gain_db = 0.0f;
    float pitch = 1.0f;
    int slot = -1;
    std::uint64_t scene = 0; // The last scene that listed it.
};

struct Instance {
    bool live = false;
    bool echo = false;  // A reflection: it does not count against its event's own limit.
    bool fresh = false; // Started since the last update.
    bool stopping = false;
    bool sustained = false;
    std::uint64_t generation = 0;
    std::uint64_t key = 0;
    std::uint64_t event_id = 0;
    std::uint32_t event = 0;
    SoundState state{};
    // Where the sound stood at the last update, and the pitch ratio its motion gives.
    glm::vec3 last_position{0.0f};
    bool last_position_known = false;
    float doppler = 1.0f;
    float fade = 1.0f;
    float fade_per_second = 0.0f;
    float unrefreshed_s = 0.0f;
    std::array<Layer, kMaxSoundLayers> layers{};
};

struct Candidate {
    std::uint32_t instance;
    std::uint32_t layer;
    std::uint8_t priority;
    float audibility;
    float rank;
    float gain;
    float pitch;
    float lowpass_hz;
};

bool Finite(const SoundState& state) {
    const auto ok = [](float v) {
        return std::isfinite(v);
    };
    return ok(state.position.x) && ok(state.position.y) && ok(state.position.z) &&
           ok(state.gain_db) && ok(state.pitch) && ok(state.lowpass_hz) &&
           std::ranges::all_of(state.parameters, ok);
}

bool BelongsToPlace(const SoundEvent& event) {
    return event.bus != MixBus::Ui && event.bus != MixBus::Music && event.bus != MixBus::Dialogue;
}

} // namespace

const SoundPresetMix& PresetMix(SoundPreset preset) noexcept {
    return kPresets[std::min(static_cast<std::size_t>(preset), kSoundPresetCount - 1)];
}

std::optional<SoundPreset> FindSoundPreset(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kSoundPresetCount; ++i)
        if (kPresets[i].name == name)
            return static_cast<SoundPreset>(i);
    return std::nullopt;
}

struct SoundMixer::Impl {
    explicit Impl(SoundMixerConfig config)
        : library(std::move(config.library))
        , clips(library.ClipPaths(), std::move(config.decoder))
        , spatializer(std::move(config.spatializer))
        , effects(std::move(config.bus_effects))
        , random(config.seed)
        , budget(std::min(config.voice_budget, kMaxRenderedVoices))
        , bus_caps(config.bus_caps)
        , telemetry(config.telemetry)
        , instances(kMaxSoundSources)
        , starts(library.Events().size()) {
        if (!spatializer || !spatializer->Prepare()) {
            spatializer = std::make_unique<PanSpatializer>();
            (void)spatializer->Prepare();
        }
        bus_gain.fill(1.0f);
        candidates.reserve(kMaxSoundSources * kMaxSoundLayers);
        scene.reserve(kMaxSoundSources);
        for (std::size_t e = 0; e < library.Events().size(); ++e) {
            for (std::size_t l = 0; l < library.Events()[e].layers.size(); ++l) {
                const SynthSpec& synth = library.Events()[e].layers[l].synth;
                if (synth.kind != SynthKind::None)
                    starts[e].synth_lufs[l] = MeasureSynth(synth);
            }
        }
        for (auto& finished_sound : finished)
            finished_sound.store(0, std::memory_order_relaxed);
        for (auto& played : position)
            played.store(0, std::memory_order_relaxed);
    }

    struct EventState {
        double last_start_s = -1e9;
        std::uint32_t live = 0;
        std::array<float, kMaxSoundLayers> synth_lufs{};
        std::array<std::vector<std::uint32_t>, kMaxSoundLayers> recent; // Newest last.
    };

    static float MeasureSynth(const SynthSpec& spec) {
        const bool impact = spec.kind == SynthKind::Impact;
        const double seconds =
            impact ? std::clamp(SynthVoice::LengthSeconds(spec, 1.0f), 0.05, 1.0) : 6.0;
        std::vector<float> samples(static_cast<std::size_t>(seconds * kMixSampleRate));
        SynthVoice voice;
        voice.Start(spec, 1, 1.0f, 0.0);
        (void)voice.Render(spec, samples, 1.0f, 1.0f);
        const auto windows = impact ? WindowLoudness(samples, 1, 19'200, 4'800)
                                    : WindowLoudness(samples, 1, samples.size(), samples.size());
        return static_cast<float>(*std::ranges::max_element(windows));
    }

    void Count(std::uint64_t SoundMixerCounters::*counter) {
        if (telemetry)
            ++(counters.*counter);
    }

    [[nodiscard]] const SoundEvent& EventOf(const Instance& instance) const {
        return library.Events()[instance.event];
    }
    [[nodiscard]] SoundHandle HandleOf(std::size_t index) const {
        return {(instances[index].generation << 10u) | index};
    }
    [[nodiscard]] Instance* Find(SoundHandle handle) {
        Instance& instance = instances[handle.value & (kMaxSoundSources - 1)];
        return handle && instance.live && instance.generation == handle.value >> 10u ? &instance
                                                                                     : nullptr;
    }

    // Level at the listener before the layer's own offsets.
    [[nodiscard]] float DistanceDb(const SoundEvent& event,
                                   const glm::vec3& source_position) const {
        if (!event.spatial)
            return 0.0f;
        const float distance = glm::length(source_position - listener.position);
        if (!(distance < event.max_distance_m))
            return -200.0f;
        // Falls with distance, then eases to nothing over the last fifth of the range.
        const float edge =
            std::min(1.0f, (event.max_distance_m - distance) / (0.2f * event.max_distance_m));
        return GainToDb(event.min_distance_m / std::max(distance, event.min_distance_m) * edge);
    }
    [[nodiscard]] float Loudness(const SoundEvent& event, const SoundState& state) const {
        return event.level_lufs + state.gain_db + DistanceDb(event, state.position);
    }

    // The clip's own loudness at gain 1, or nothing while it is still decoding.
    [[nodiscard]] std::optional<float> SourceLufs(const Instance& instance, std::size_t l) const {
        const SoundLayer& layer = EventOf(instance).layers[l];
        if (layer.synth.kind != SynthKind::None)
            return starts[instance.event].synth_lufs[l];
        const SoundClip* clip = clips.Get(instance.layers[l].clip);
        if (!clip)
            return std::nullopt;
        return layer.loop ? clip->mean_lufs : clip->peak_lufs;
    }

    static double Overlap(const SoundLayer& layer, const SoundClip& clip) {
        return std::floor(std::min(static_cast<double>(layer.loop_crossfade_s) * kMixSampleRate,
                                   static_cast<double>(clip.Frames()) * 0.5));
    }

    void Free(Instance& instance) {
        instance.live = false;
        if (!instance.echo)
            --starts[instance.event].live;
        if (instance.sustained)
            Forget(instance);
        instance.sustained = false;
    }
    void Forget(const Instance& instance) {
        const auto it = sustained.find(instance.key);
        if (it != sustained.end() &&
            it->second == HandleOf(static_cast<std::size_t>(&instance - instances.data())))
            sustained.erase(it);
    }

    static void Release(Instance& instance, float fade_s) {
        const float rate = -1.0f / std::max(fade_s, 0.001f);
        // Never slow down a fade that is already running.
        instance.fade_per_second =
            instance.stopping ? std::min(instance.fade_per_second, rate) : rate;
        instance.stopping = true;
    }

    // A recording that was not used lately; kNoClip when none can play.
    std::uint32_t PickClip(std::uint32_t event, std::size_t l) {
        const SoundLayer& layer = library.Events()[event].layers[l];
        auto& recent = starts[event].recent[l];
        pick.clear();
        for (const std::uint32_t clip : layer.clips) {
            const auto state = clips.StateOf(clip);
            if (state == SoundClipStore::State::Ready ||
                (layer.loop && state == SoundClipStore::State::Pending))
                pick.push_back(clip);
        }
        if (pick.empty())
            return kNoClip;
        const std::size_t avoid = pick.size() / 2; // At least the last one, given two.
        if (recent.size() > avoid)
            recent.erase(recent.begin(), recent.end() - static_cast<std::ptrdiff_t>(avoid));
        std::erase_if(pick, [&](std::uint32_t clip) {
            return std::ranges::find(recent, clip) != recent.end();
        });
        const std::uint32_t clip = pick[random.Next() % pick.size()];
        recent.push_back(clip);
        return clip;
    }

    // Room for one more, or -1 when everything already there matters more.
    int FindPlace(const SoundEvent& event, std::uint32_t event_index, float loudness, bool echo) {
        const bool own_limit = !echo && starts[event_index].live >= event.max_instances;
        int victim = -1;
        float victim_loudness = 0.0f;
        int victim_priority = 0;
        for (std::size_t i = 0; i < instances.size(); ++i) {
            const Instance& other = instances[i];
            if (!other.live) {
                if (!own_limit)
                    return static_cast<int>(i);
                continue;
            }
            if (own_limit && other.event != event_index)
                continue;
            const SoundEvent& other_event = EventOf(other);
            const float other_loudness =
                other.stopping ? -300.0f : Loudness(other_event, other.state);
            if (victim < 0 || other_event.priority < victim_priority ||
                (other_event.priority == victim_priority && other_loudness < victim_loudness)) {
                victim = static_cast<int>(i);
                victim_priority = other_event.priority;
                victim_loudness = other_loudness;
            }
        }
        const float margin = event.Loops() ? kKeepPlaceDb : 0.0f;
        if (victim < 0 || victim_priority > event.priority ||
            (victim_priority == event.priority && victim_loudness + margin > loudness))
            return -1;
        return victim;
    }

    [[nodiscard]] static float StartDelay(const SoundRequest& request) {
        return std::isfinite(request.delay_s) ? std::clamp(request.delay_s, 0.0f, kMaxStartDelayS)
                                              : 0.0f;
    }

    SoundHandle Start(const SoundRequest& request) {
        const SoundEvent& event = library.Events()[request.event];
        EventState& history = starts[request.event];
        const float delay = StartDelay(request);
        const float loudness = Loudness(event, request.state);
        const int place = FindPlace(event, request.event, loudness, request.echo);
        if (place < 0) {
            Count(&SoundMixerCounters::refused);
            return {};
        }
        std::array<Layer, kMaxSoundLayers> layers{};
        bool any = false;
        for (std::size_t l = 0; l < event.layers.size(); ++l) {
            const SoundLayer& layer = event.layers[l];
            Layer& out = layers[l];
            if (layer.synth.kind == SynthKind::None) {
                out.clip = PickClip(request.event, l);
                if (out.clip == kNoClip)
                    continue;
            }
            out.present = any = true;
            out.seed = random.Next();
            out.gain_db = layer.gain_db + random.Between(-1.0f, 1.0f) * layer.gain_jitter_db;
            out.pitch = std::exp2(random.Between(-1.0f, 1.0f) * layer.pitch_jitter / 12.0f);
            out.cursor = -std::floor(
                (static_cast<double>(random.Between(layer.delay_min_s, layer.delay_max_s)) +
                 static_cast<double>(delay)) *
                kMixSampleRate);
            const SoundClip* clip = clips.Get(out.clip);
            // Two beds from one recording must not run in step.
            if (layer.loop && clip && out.cursor == 0.0)
                out.cursor =
                    std::floor(static_cast<double>(random.Unit()) *
                               (static_cast<double>(clip->Frames()) - Overlap(layer, *clip)));
        }
        if (!any) {
            Count(&SoundMixerCounters::not_loaded);
            return {};
        }
        Instance& instance = instances[static_cast<std::size_t>(place)];
        if (instance.live)
            Free(instance);
        instance = {};
        instance.live = instance.fresh = true;
        instance.echo = request.echo;
        instance.generation = ++generation;
        instance.event = request.event;
        instance.event_id = request.event_id;
        instance.state = request.state;
        instance.layers = layers;
        if (event.fade_in_s > 0.0f) {
            instance.fade = 0.0f;
            instance.fade_per_second = 1.0f / event.fade_in_s;
        }
        if (!request.echo) {
            ++history.live;
            history.last_start_s = now_s + delay;
        }
        Count(&SoundMixerCounters::started);
        return HandleOf(static_cast<std::size_t>(place));
    }

    [[nodiscard]] bool Remembered(std::uint64_t event_id) const {
        return std::ranges::find(ids, event_id) != ids.end();
    }
    void Remember(std::uint64_t event_id) {
        ids[next_id] = event_id;
        next_id = (next_id + 1) % ids.size();
    }

    // Once per update, before the sounds advance: each moving spatial sound's pitch ratio.
    // A sound that has no earlier position, a listener that has none, or a jump gives 1.
    // No time passed: nothing was measured, so the pitch and the remembered positions stay.
    void TrackMotion(float dt) {
        if (!(dt > 0.0f))
            return;
        const bool listener_known = last_listener_known;
        for (Instance& instance : instances) {
            if (!instance.live)
                continue;
            float ratio = 1.0f;
            if (doppler_on && listener_known && instance.last_position_known &&
                EventOf(instance).spatial)
                ratio = DopplerRatio(last_listener,
                                     listener.position,
                                     instance.last_position,
                                     instance.state.position,
                                     dt);
            instance.doppler = ratio;
            instance.last_position = instance.state.position;
            instance.last_position_known = true;
        }
        last_listener = listener.position;
        last_listener_known = true;
    }

    void Advance(Instance& instance, float dt) {
        const SoundEvent& event = EventOf(instance);
        if (!instance.fresh) {
            instance.fade = std::clamp(instance.fade + instance.fade_per_second * dt, 0.0f, 1.0f);
            if (instance.sustained && instance.unrefreshed_s > kSustainGraceSeconds &&
                !instance.stopping)
                Release(instance, event.fade_out_s);
            instance.unrefreshed_s += dt;
        }
        bool any = false;
        for (std::size_t l = 0; l < event.layers.size(); ++l) {
            Layer& layer = instance.layers[l];
            if (!layer.present)
                continue;
            const SoundLayer& spec = event.layers[l];
            // A new sound loses nothing while the spatializer first looks at it.
            const bool held =
                !layer.heard && layer.scene != 0 && layer.scene == scene_number && !layer.settled;
            layer.settled = layer.settled || held;
            double frames = instance.fresh || held ? 0.0 : static_cast<double>(dt) * kMixSampleRate;
            if (layer.cursor < 0.0) {
                const double wait = std::min(frames, -layer.cursor);
                layer.cursor += wait;
                frames -= wait;
            }
            const float pitch = PitchOf(instance, l);
            layer.cursor += frames * pitch;
            const std::uint64_t sound = SoundOf(instance, l);
            if (layer.slot >= 0 && finished[static_cast<std::size_t>(layer.slot)].load(
                                       std::memory_order_acquire) == sound)
                layer.present = false;
            // Rendered layers end when the audio thread says so; the clock is the fallback
            // for unheard ones, and for a device that has stopped.
            const double grace = layer.slot >= 0 ? 0.5 * kMixSampleRate : 0.0;
            if (spec.synth.kind == SynthKind::Impact) {
                if (layer.cursor >
                    SynthVoice::LengthSeconds(spec.synth, 1.0f) * kMixSampleRate + grace)
                    layer.present = false;
            } else if (spec.synth.kind == SynthKind::None) {
                const SoundClip* clip = clips.Get(layer.clip);
                if (!clip) {
                    if (clips.StateOf(layer.clip) == SoundClipStore::State::Failed)
                        layer.present = false;
                } else if (spec.loop) {
                    const double period =
                        static_cast<double>(clip->Frames()) - Overlap(spec, *clip);
                    if (layer.cursor >= static_cast<double>(clip->Frames()))
                        layer.cursor = std::fmod(layer.cursor, period);
                } else if (layer.cursor > static_cast<double>(clip->Frames()) + grace) {
                    layer.present = false;
                }
            }
            any = any || layer.present;
        }
        instance.fresh = false;
        if (!any || (instance.stopping && instance.fade <= 0.0f))
            Free(instance);
    }

    [[nodiscard]] float PitchOf(const Instance& instance, std::size_t l) const {
        const SoundLayer& spec = EventOf(instance).layers[l];
        float pitch = instance.layers[l].pitch * instance.state.pitch * instance.doppler;
        for (std::size_t p = 0; p < kSoundParameterCount; ++p)
            pitch *= spec.modulation[p].pitch.At(instance.state.parameters[p], 1.0f);
        return std::clamp(pitch, 0.05f, 8.0f);
    }
    [[nodiscard]] std::uint64_t SoundOf(const Instance& instance, std::size_t l) const {
        return (HandleOf(static_cast<std::size_t>(&instance - instances.data())).value << 2u) | l;
    }

    void UpdateDuck(float dt) {
        float wanted = 0.0f;
        for (const Instance& instance : instances) {
            if (!instance.live || instance.stopping)
                continue;
            const SoundEvent& event = EventOf(instance);
            if (event.duck_beds_db < wanted &&
                bus_gain[static_cast<std::size_t>(event.bus)] > 0.0f &&
                Loudness(event, instance.state) > event.level_lufs - 12.0f)
                wanted = event.duck_beds_db;
        }
        duck_db +=
            std::clamp(wanted - duck_db, -kDuckDownDbPerSecond * dt, kDuckUpDbPerSecond * dt);
    }

    [[nodiscard]] float BusDb(MixBus bus) const {
        const auto index = static_cast<std::size_t>(bus);
        const float gain = bus_gain[index];
        if (gain <= 0.0f)
            return -300.0f;
        const bool bed = bus == MixBus::Ambient || bus == MixBus::Music;
        return GainToDb(gain) + PresetMix(preset).bus_trim_db[index] + (bed ? duck_db : 0.0f);
    }

    [[nodiscard]] static bool NeedsPath(const SoundEvent& event) {
        return event.spatial && !event.surrounds;
    }

    void CollectCandidates() {
        candidates.clear();
        for (std::uint32_t i = 0; i < instances.size(); ++i) {
            const Instance& instance = instances[i];
            if (!instance.live)
                continue;
            const SoundEvent& event = EventOf(instance);
            const float shared_db = instance.state.gain_db +
                                    DistanceDb(event, instance.state.position) + BusDb(event.bus);
            for (std::uint32_t l = 0; l < event.layers.size(); ++l) {
                const Layer& layer = instance.layers[l];
                if (!layer.present || layer.cursor < -kLeadFrames)
                    continue;
                const auto source_lufs = SourceLufs(instance, l);
                if (!source_lufs)
                    continue;
                const SoundLayer& spec = event.layers[l];
                float db = shared_db + layer.gain_db;
                float lowpass = std::min(kOpenLowpassHz, instance.state.lowpass_hz);
                for (std::size_t p = 0; p < kSoundParameterCount; ++p) {
                    const float value = instance.state.parameters[p];
                    db += spec.modulation[p].gain_db.At(value, 0.0f);
                    lowpass =
                        std::min(lowpass, spec.modulation[p].lowpass_hz.At(value, kOpenLowpassHz));
                }
                const float normalise =
                    std::clamp(event.level_lufs - *source_lufs, -kMaxNormaliseDb, kMaxNormaliseDb);
                const float audibility = event.level_lufs + db;
                // A fade that has not begun to rise still needs its slot.
                const float faded = audibility + GainToDb(std::max(instance.fade, 0.05f));
                if (faded < kInaudibleLufs)
                    continue;
                candidates.push_back({i,
                                      l,
                                      event.priority,
                                      faded,
                                      faded + (layer.slot >= 0 ? kKeepPlaceDb : 0.0f),
                                      DbToGain(db + normalise) * instance.fade,
                                      PitchOf(instance, l),
                                      lowpass});
            }
        }
        std::ranges::sort(candidates, [&](const Candidate& a, const Candidate& b) {
            if (a.priority != b.priority)
                return a.priority > b.priority;
            if (a.rank != b.rank)
                return a.rank > b.rank;
            return SoundOf(instances[a.instance], a.layer) <
                   SoundOf(instances[b.instance], b.layer);
        });
    }

    void AssignSlots() {
        std::array<std::size_t, kMixBusCount> per_bus{};
        std::array<const Candidate*, kMaxRenderedVoices> chosen{};
        std::size_t count = 0;
        std::array<bool, kMaxRenderedVoices> taken{};
        for (const Candidate& candidate : candidates) {
            Instance& instance = instances[candidate.instance];
            Layer& layer = instance.layers[candidate.layer];
            // The spatializer needs one update to find how a sound reaches the listener.
            if (NeedsPath(EventOf(instance)) && (layer.scene == 0 || layer.scene != scene_number))
                continue;
            std::size_t& used = per_bus[static_cast<std::size_t>(EventOf(instance).bus)];
            if (count < budget &&
                used < bus_caps[static_cast<std::size_t>(EventOf(instance).bus)]) {
                ++used;
                chosen[count++] = &candidate;
                if (layer.slot >= 0)
                    taken[static_cast<std::size_t>(layer.slot)] = true;
            } else {
                layer.displaced = layer.slot >= 0;
            }
        }
        // Whoever was not chosen gives its slot up.
        for (Instance& instance : instances) {
            for (Layer& layer : instance.layers) {
                if (layer.slot >= 0 &&
                    !(instance.live && layer.present && Chosen(chosen, count, instance, layer))) {
                    if (layer.displaced)
                        Count(&SoundMixerCounters::displaced);
                    layer.slot = -1;
                }
                layer.displaced = false;
            }
        }
        std::size_t next = 0;
        MixTarget& target = shared.Writer();
        target.voices.fill({});
        rendered.fill({});
        for (std::size_t c = 0; c < count; ++c) {
            const Candidate& candidate = *chosen[c];
            Instance& instance = instances[candidate.instance];
            Layer& layer = instance.layers[candidate.layer];
            const SoundEvent& event = EventOf(instance);
            const SoundLayer& spec = event.layers[candidate.layer];
            if (layer.slot < 0) {
                while (taken[next])
                    ++next;
                taken[next] = true;
                layer.slot = static_cast<int>(next);
                snap[next] = !layer.heard && !spec.loop && event.fade_in_s <= 0.0f;
                layer.heard = true;
            }
            const auto slot = static_cast<std::size_t>(layer.slot);
            const bool synth = spec.synth.kind != SynthKind::None;
            VoiceTarget& voice = target.voices[slot];
            voice.sound = SoundOf(instance, candidate.layer);
            voice.clip = synth ? nullptr : clips.Get(layer.clip);
            voice.synth = synth ? &spec.synth : nullptr;
            voice.cursor = layer.cursor;
            voice.loop = spec.loop;
            voice.loop_crossfade = voice.clip && spec.loop ? Overlap(spec, *voice.clip) : 0.0;
            voice.position = instance.state.position;
            voice.radius_m = event.radius_m;
            // A room's reverb hardly falls with distance, so undo part of the distance gain.
            voice.reverb_send =
                event.spatial
                    ? event.reverb_send * std::min(DbToGain(-DistanceDb(event, voice.position)),
                                                   kMaxReverbCompensation)
                    : 0.0f;
            voice.gain = candidate.gain;
            voice.pitch = candidate.pitch;
            voice.lowpass_hz = candidate.lowpass_hz;
            voice.density = instance.state.parameters[0];
            voice.seed = layer.seed;
            voice.bus = static_cast<std::uint8_t>(event.bus);
            voice.spatial = event.spatial;
            voice.snap = snap[slot];
            rendered[slot] = {HandleOf(candidate.instance),
                              instance.event,
                              candidate.layer,
                              synth ? 0 : layer.clip,
                              candidate.audibility};
        }
    }

    [[nodiscard]] bool Chosen(const std::array<const Candidate*, kMaxRenderedVoices>& chosen,
                              std::size_t count,
                              const Instance& instance,
                              const Layer& layer) const {
        for (std::size_t c = 0; c < count; ++c)
            if (&instances[chosen[c]->instance] == &instance &&
                &instance.layers[chosen[c]->layer] == &layer)
                return true;
        return false;
    }

    void Publish() {
        MixTarget& target = shared.Writer();
        const SoundPresetMix& mix = PresetMix(preset);
        target.listener = listener;
        target.headphones = headphones;
        target.output_gain = DbToGain(mix.output_gain_db) * master_gain;
        // The guard listens before the preset's output gain.
        target.max_lufs = mix.max_5s_lufs - mix.output_gain_db;
        target.ceiling = DbToGain(mix.true_peak_db);
        shared.Publish();

        scene.clear();
        ++scene_number;
        for (const Candidate& candidate : candidates) {
            Instance& instance = instances[candidate.instance];
            const SoundEvent& event = EventOf(instance);
            if (NeedsPath(event) && scene.size() < kMaxSoundSources) {
                scene.push_back(
                    {SoundOf(instance, candidate.layer), instance.state.position, event.radius_m});
                instance.layers[candidate.layer].scene = scene_number;
            }
        }
        spatializer->UpdateScene(listener, scene);
    }

    // Audio thread from here on.

    void RenderBlock() noexcept {
        const MixTarget& target = shared.Read();
        for (std::size_t b = 0; b < kMixBusCount; ++b) {
            bus_left[b].fill(0.0f);
            bus_right[b].fill(0.0f);
        }
        block_left.fill(0.0f);
        block_right.fill(0.0f);
        spatializer->BeginBlock({target.listener, target.headphones});
        for (std::size_t slot = 0; slot < kMaxRenderedVoices; ++slot) {
            Voice& voice = voices[slot];
            const VoiceTarget& wanted = target.voices[slot];
            bool leaving = false;
            if (voice.Sound() != 0 && voice.Sound() != wanted.sound) {
                leaving = !voice.Ended();
                if (!leaving)
                    voice.Clear();
            }
            if (voice.Sound() == 0 && wanted.sound != 0) {
                voice.Start(wanted);
                if (wanted.spatial)
                    spatializer->StartVoice(slot);
            } else if (voice.Sound() == wanted.sound) {
                voice.Follow(wanted);
            }
            if (voice.Sound() == 0 || voice.Ended())
                continue;
            RenderVoice(voice, slot, leaving);
            if (voice.Ended())
                finished[slot].store(voice.Sound(), std::memory_order_release);
            position[slot].store(PackPosition(voice.Sound(), voice.Played()),
                                 std::memory_order_release);
            if (leaving)
                voice.Clear(); // The newcomer starts with the next block.
        }
        for (std::size_t b = 0; b < kMixBusCount; ++b) {
            if (effects[b])
                effects[b]->Process({bus_left[b], bus_right[b]});
            for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
                block_left[i] += bus_left[b][i];
                block_right[i] += bus_right[b][i];
            }
        }
        spatializer->EndBlock({block_left, block_right});

        const float step = (target.output_gain - output_gain) / static_cast<float>(kMixBlockFrames);
        for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
            // A broken effect must not silence the game for good through the filters below.
            if (!std::isfinite(block_left[i]) || !std::isfinite(block_right[i]))
                block_left[i] = block_right[i] = 0.0f;
            output_gain += step;
            const float gain =
                guard.Process(block_left[i], block_right[i], target.max_lufs) * output_gain;
            block_left[i] *= gain;
            block_right[i] *= gain;
        }
        output_gain = target.output_gain;
        ceiling = target.ceiling;
        guard_db.store(guard.ReductionDb(), std::memory_order_relaxed);
        limiter_gain.store(lowest_gain, std::memory_order_relaxed);
        lowest_gain = 1.0f;
        // After the last read of a clip: the control thread frees recordings by this count.
        blocks.fetch_add(1, std::memory_order_release);
    }

    void RenderVoice(Voice& voice, std::size_t slot, bool leaving) noexcept {
        const bool stereo = voice.Stereo();
        voice.Render(leaving, voice_left, voice_right);
        const VoiceTarget& now = voice.Now();
        const StereoMix mix{bus_left[now.bus], bus_right[now.bus]};
        if (now.spatial) {
            if (stereo)
                for (std::size_t i = 0; i < kMixBlockFrames; ++i)
                    voice_left[i] = 0.5f * (voice_left[i] + voice_right[i]);
            spatializer->RenderVoice(
                {now.sound, slot, now.position, now.radius_m, now.reverb_send}, voice_left, mix);
            return;
        }
        constexpr float half_power = 0.70710678f;
        for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
            mix.left[i] += stereo ? voice_left[i] : voice_left[i] * half_power;
            mix.right[i] += stereo ? voice_right[i] : voice_left[i] * half_power;
        }
    }

    // Control thread.
    // Recordings lent to the store, and recalled ones the audio thread may still read.
    // `free_at` is set by the first update after the recall, once its target no longer names them.
    struct Retired {
        std::shared_ptr<const SoundClip> clip;
        bool stamped = false;
        std::uint64_t free_at = 0;
    };
    std::unordered_map<std::size_t, std::shared_ptr<const SoundClip>> lent;
    std::vector<Retired> retired;
    void ReleaseRetired() {
        const std::uint64_t now = blocks.load(std::memory_order_acquire);
        std::erase_if(retired, [now](const Retired& r) { return r.stamped && r.free_at <= now; });
    }
    void StampRetired() {
        const std::uint64_t now = blocks.load(std::memory_order_acquire);
        for (Retired& r : retired) {
            if (!r.stamped) {
                r.stamped = true;
                r.free_at = now + SoundMixer::kRetireBlocks;
            }
        }
    }

    SoundLibrary library;
    SoundClipStore clips;
    std::unique_ptr<ISpatializer> spatializer;
    std::array<std::unique_ptr<IBusEffect>, kMixBusCount> effects;
    SoundRandom random;
    std::size_t budget;
    std::array<std::size_t, kMixBusCount> bus_caps;
    bool telemetry;
    SoundMixerCounters counters{};
    std::vector<Instance> instances;
    std::vector<EventState> starts; // By event index.
    std::unordered_map<std::uint64_t, SoundHandle> sustained;
    std::array<std::uint64_t, kRememberedIds> ids{};
    std::size_t next_id = 0;
    std::uint64_t generation = 0;
    double now_s = 0.0;
    ListenerPose listener{};
    std::array<float, kMixBusCount> bus_gain{};
    float master_gain = 1.0f;
    SoundPreset preset = luminumbra::core::mix_presets::kDefault;
    bool headphones = true;
    bool doppler_on = false;
    glm::vec3 last_listener{0.0f};
    bool last_listener_known = false;
    float duck_db = 0.0f;
    std::vector<std::uint32_t> pick;
    std::vector<Candidate> candidates;
    std::vector<SpatialSceneSource> scene;
    std::uint64_t scene_number = 0;
    std::array<VoiceInfo, kMaxRenderedVoices> rendered{};
    std::array<bool, kMaxRenderedVoices> snap{};

    // Shared.
    LatestValue<MixTarget> shared;
    std::array<std::atomic<std::uint64_t>, kMaxRenderedVoices> finished;
    // Where the audio thread is in the recording of each slot: the sound in the high 40 bits,
    // the frames played in the low 24.
    std::array<std::atomic<std::uint64_t>, kMaxRenderedVoices> position;
    static constexpr std::uint64_t kPositionFrames = (std::uint64_t{1} << 24u) - 1u;
    [[nodiscard]] static std::uint64_t PackPosition(std::uint64_t sound, double frames) noexcept {
        return (sound << 24u) | std::min(static_cast<std::uint64_t>(frames), kPositionFrames);
    }
    // Blocks the audio thread has finished: the only thing the control thread may use to
    // tell how far the audio thread has really come.
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<float> guard_db{0.0f};
    std::atomic<float> limiter_gain{1.0f};

    // Audio thread.
    std::array<Voice, kMaxRenderedVoices> voices{};
    std::array<Block, kMixBusCount> bus_left{};
    std::array<Block, kMixBusCount> bus_right{};
    Block voice_left{};
    Block voice_right{};
    Block block_left{};
    Block block_right{};
    std::size_t block_used = kMixBlockFrames;
    LoudnessGuard guard;
    TruePeakLimiter limiter;
    float output_gain = 1.0f;
    float ceiling = 0.86f;
    float lowest_gain = 1.0f;
};

SoundMixer::SoundMixer(SoundMixerConfig config)
    : m_impl(std::make_unique<Impl>(std::move(config))) {}
SoundMixer::~SoundMixer() = default;

const SoundLibrary& SoundMixer::Library() const noexcept {
    return m_impl->library;
}
SoundClipStore& SoundMixer::Clips() noexcept {
    return m_impl->clips;
}

SoundHandle SoundMixer::Play(const SoundRequest& request) {
    Impl& impl = *m_impl;
    if (request.event >= impl.library.Events().size() || !Finite(request.state) ||
        impl.library.Events()[request.event].awaits_recording)
        return {};
    if (request.event_id != 0) {
        if (impl.Remembered(request.event_id)) {
            impl.Count(&SoundMixerCounters::duplicate);
            return {};
        }
        impl.Remember(request.event_id);
    }
    const SoundEvent& event = impl.library.Events()[request.event];
    if (!request.echo &&
        impl.now_s + Impl::StartDelay(request) - impl.starts[request.event].last_start_s <
            event.min_interval_s) {
        impl.Count(&SoundMixerCounters::too_soon);
        return {};
    }
    // A short sound is over before the listener could walk into range.
    if (!event.Loops() && impl.DistanceDb(event, request.state.position) <= -200.0f) {
        impl.Count(&SoundMixerCounters::out_of_range);
        return {};
    }
    return impl.Start(request);
}

void SoundMixer::Reject(std::uint64_t event_id) {
    if (event_id == 0)
        return;
    if (!m_impl->Remembered(event_id))
        m_impl->Remember(event_id);
    for (Instance& instance : m_impl->instances)
        if (instance.live && instance.event_id == event_id)
            Impl::Release(instance, 0.08f);
}

SoundHandle SoundMixer::Sustain(std::uint64_t key, const SoundRequest& request) {
    Impl& impl = *m_impl;
    if (request.event >= impl.library.Events().size() || !Finite(request.state))
        return {};
    const SoundEvent& event = impl.library.Events()[request.event];
    if (!event.Loops())
        return {};
    const float intensity = request.state.parameters[0];
    const auto found = impl.sustained.find(key);
    if (found != impl.sustained.end()) {
        const SoundHandle handle = found->second;
        Instance* instance = impl.Find(handle);
        if (instance && instance->event == request.event) {
            instance->state = request.state;
            instance->unrefreshed_s = 0.0f;
            if (intensity < event.stop_below || intensity <= 0.0f) {
                if (!instance->stopping)
                    Impl::Release(*instance, event.fade_out_s);
            } else if (instance->stopping && intensity >= event.start_above) {
                instance->stopping = false;
                instance->fade_per_second = 1.0f / std::max(event.fade_in_s, 0.05f);
            }
            return handle;
        }
        if (instance) {
            instance->sustained = false;
            Impl::Release(*instance, impl.EventOf(*instance).fade_out_s);
        }
        impl.sustained.erase(found);
    }
    if (intensity <= 0.0f || intensity < event.start_above)
        return {};
    const SoundHandle handle = impl.Start(request);
    if (Instance* instance = impl.Find(handle)) {
        instance->sustained = true;
        instance->key = key;
        impl.sustained[key] = handle;
    }
    return handle;
}

void SoundMixer::Set(SoundHandle handle, const SoundState& state) {
    if (Instance* instance = m_impl->Find(handle); instance && Finite(state))
        instance->state = state;
}

void SoundMixer::Stop(SoundHandle handle, float fade_s) {
    if (Instance* instance = m_impl->Find(handle))
        Impl::Release(*instance, fade_s);
}

bool SoundMixer::IsPlaying(SoundHandle handle) const noexcept {
    const Instance* instance = m_impl->Find(handle);
    return instance && !instance->stopping;
}

void SoundMixer::ResetWorld(float fade_s) {
    // The listener may stand somewhere else now, so the next update measures no motion.
    m_impl->last_listener_known = false;
    for (Instance& instance : m_impl->instances) {
        instance.last_position_known = false;
        instance.doppler = 1.0f;
        if (!instance.live || !BelongsToPlace(m_impl->EventOf(instance)))
            continue;
        if (instance.sustained)
            m_impl->Forget(instance);
        instance.sustained = false;
        Impl::Release(instance, fade_s);
    }
}

void SoundMixer::ForgetEventIds() {
    m_impl->ids.fill(0);
    m_impl->last_listener_known = false; // A new world: no motion from the old one.
}

void SoundMixer::SetListener(const ListenerPose& listener) {
    m_impl->listener = listener;
}
void SoundMixer::SetMasterGain(float gain) {
    m_impl->master_gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0.0f;
}
void SoundMixer::SetBusGain(MixBus bus, float gain) {
    if (bus < MixBus::Count)
        m_impl->bus_gain[static_cast<std::size_t>(bus)] =
            std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0.0f;
}
void SoundMixer::SetPreset(SoundPreset preset) {
    if (preset < SoundPreset::Count)
        m_impl->preset = preset;
}
void SoundMixer::SetHeadphones(bool headphones) {
    m_impl->headphones = headphones;
}
void SoundMixer::SetDoppler(bool on) {
    if (m_impl->doppler_on == on)
        return;
    m_impl->doppler_on = on;
    // Switching starts from rest: the next update compares positions from then on.
    m_impl->last_listener_known = false;
    for (Instance& instance : m_impl->instances) {
        instance.last_position_known = false;
        instance.doppler = 1.0f;
    }
}
bool SoundMixer::Doppler() const noexcept {
    return m_impl->doppler_on;
}

bool SoundMixer::HasHeadphoneMode() const noexcept {
    return m_impl->spatializer->HasHeadphoneMode();
}

void SoundMixer::Update(float dt_s) {
    Impl& impl = *m_impl;
    const float dt = std::isfinite(dt_s) ? std::max(dt_s, 0.0f) : 0.0f;
    impl.ReleaseRetired();
    impl.now_s += dt;
    impl.TrackMotion(dt);
    for (Instance& instance : impl.instances)
        if (instance.live)
            impl.Advance(instance, dt);
    impl.UpdateDuck(dt);
    impl.CollectCandidates();
    impl.AssignSlots();
    impl.Publish();
    // This target has no sound of a clip recalled before this update (its slot is failed, so
    // the sound ended above); the audio thread is behind it by the blocks it has yet to render.
    impl.StampRetired();
}

void SoundMixer::MixInto(std::span<float> interleaved_stereo) noexcept {
    Impl& impl = *m_impl;
    for (std::size_t i = 0; i + 1 < interleaved_stereo.size(); i += 2) {
        if (impl.block_used == kMixBlockFrames) {
            impl.RenderBlock();
            impl.block_used = 0;
        }
        float left = interleaved_stereo[i] + impl.block_left[impl.block_used];
        float right = interleaved_stereo[i + 1] + impl.block_right[impl.block_used];
        ++impl.block_used;
        impl.limiter.Process(left, right, impl.ceiling);
        impl.lowest_gain = std::min(impl.lowest_gain, impl.limiter.Gain());
        interleaved_stereo[i] = left;
        interleaved_stereo[i + 1] = right;
    }
}

std::span<const SoundMixer::VoiceInfo> SoundMixer::Rendered() const noexcept {
    return m_impl->rendered;
}
std::size_t SoundMixer::PlayingCount() const noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(
        m_impl->instances, [](const Instance& instance) { return instance.live; }));
}
const SoundMixerCounters& SoundMixer::Counters() const noexcept {
    return m_impl->counters;
}
float SoundMixer::DuckDb() const noexcept {
    return m_impl->duck_db;
}
float SoundMixer::LimiterGain() const noexcept {
    return m_impl->limiter_gain.load(std::memory_order_relaxed);
}
float SoundMixer::GuardReductionDb() const noexcept {
    return m_impl->guard_db.load(std::memory_order_relaxed);
}

void SoundMixer::LendClip(std::size_t index, std::shared_ptr<const SoundClip> clip) {
    Impl& impl = *m_impl;
    if (!clip || !SoundClipStore::IsLentPath(index < impl.library.ClipPaths().size()
                                                 ? impl.library.ClipPaths()[index]
                                                 : std::string_view{}))
        return;
    auto& held = impl.lent[index];
    if (held) // Replaced while lent: the old one may be playing.
        impl.retired.push_back({std::move(held), false, 0});
    held = std::move(clip);
    impl.clips.Lend(index, held.get());
}

void SoundMixer::RecallClip(std::size_t index) {
    Impl& impl = *m_impl;
    impl.clips.Recall(index);
    const auto found = impl.lent.find(index);
    if (found == impl.lent.end())
        return;
    impl.retired.push_back({std::move(found->second), false, 0});
    impl.lent.erase(found);
}

std::size_t SoundMixer::RetiredClips() const noexcept {
    return m_impl->retired.size();
}

std::uint64_t SoundMixer::AudioBlocks() const noexcept {
    return m_impl->blocks.load(std::memory_order_acquire);
}

std::optional<SoundClock> SoundMixer::PlayClock(SoundHandle handle) const noexcept {
    const Instance* instance = m_impl->Find(handle);
    if (!instance)
        return std::nullopt;
    const Layer& layer = instance->layers[0];
    if (layer.slot >= 0) {
        const std::uint64_t packed =
            m_impl->position[static_cast<std::size_t>(layer.slot)].load(std::memory_order_acquire);
        const std::uint64_t sound =
            m_impl->SoundOf(*instance, 0) & ((std::uint64_t{1} << 40u) - 1u);
        if ((packed >> 24u) == sound && sound != 0)
            return SoundClock{static_cast<double>(packed & Impl::kPositionFrames) / kMixSampleRate,
                              true};
    }
    return SoundClock{std::max(0.0, layer.cursor) / kMixSampleRate, false};
}

} // namespace Luminumbra::Client::Audio
