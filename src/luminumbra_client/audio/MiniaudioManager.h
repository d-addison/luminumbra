#pragma once

#include "audio/AcousticEnvironmentEstimator.h"
#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticOcclusion.h"
#include "audio/AudioAcceptance.h"
#include "audio/AudioOutput.h"
#include "audio/DiffuseReverb.h"
#include "audio/IAudioManager.h"
#include "audio/MixerModel.h"
#include "audio/SoundMixer.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <miniaudio.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <unordered_map>
#include <vector>

// Forward declaration for spatial clustering
namespace Luminumbra::Client {
class AudioSpatialCluster;
}
namespace Luminumbra::Systems {
class PhysicsSystem;
class SHIELD_WorldSystem;
} // namespace Luminumbra::Systems

namespace Luminumbra::Client {

// --- Forward Declarations and Internal Structs ---
struct AudioLayer {
    std::vector<std::string> files;
    float volume = 1.0f;
    float pitch = 1.0f;
    float pitch_variation = 0.0f;
    float delay = 0.0f;
    float fade_in = 0.0f;
    float fade_out = 0.0f;
    bool sync_to_master = false;
    std::string trigger_condition = "always"; // always, random, parameter, distance
    float trigger_value = 0.0f;
    std::string filter_type = "none"; // none, lowpass, highpass, bandpass
    float filter_frequency = 1000.0f;
    float filter_resonance = 1.0f;
};

struct AudioEventDefinition {
    // Basic properties
    std::vector<std::string> files;
    std::vector<AudioLayer> layers; // For complex layered sounds
    float volume = 1.0f;
    float pitch_variation = 0.0f;
    bool is_2d = false;
    bool is_looping = false;
    bool is_streaming = false;
    std::string strategy = "random"; // random, sequential, simultaneous, layered, procedural

    // 3D Audio Properties
    float min_distance = 1.0f;
    float max_distance = 100.0f;
    float rolloff_factor = 1.0f;
    std::string attenuation_model = "inverse";
    float doppler_factor = 1.0f;

    // Complex Sound Features
    bool enable_procedural = false;
    std::string procedural_type = "none"; // wind, fire, water, creature_vocal, machinery
    std::unordered_map<std::string, float> procedural_params;

    // Adaptive Properties
    bool adaptive_volume = false;
    bool adaptive_pitch = false;
    bool adaptive_filter = false;
    float adaptation_speed = 1.0f;

    // Interaction with other sounds
    std::vector<std::string> interrupt_events; // Events that stop this sound
    std::vector<std::string> triggered_events; // Events triggered when this plays
    float crossfade_time = 0.0f;

    // Variation system
    int max_simultaneous_instances = 1;
    float instance_spacing_ms = 100.0f;
    bool enable_chorus_effect = false;
    float chorus_voices = 2.0f;
    float chorus_spread = 0.1f;
};

// Environmental Audio Zones
enum class AudioEnvironmentType {
    Outdoor,
    Cave,
    Forest,
    Underground,
    Water,
    Canyon,
    Building
};

struct AudioEnvironment {
    AudioEnvironmentType type;
    float reverb_decay = 1.0f;
    float reverb_wet = 0.3f;
    float reverb_dry = 0.7f;
    float echo_delay = 0.15f;
    float echo_decay = 0.6f;
    float ambient_volume = 1.0f;
    glm::vec3 wind_direction = {1.0f, 0.0f, 0.0f};
    float wind_strength = 0.0f;
};

class MiniaudioManager final : public IAudioManager {
public:
    MiniaudioManager(const std::string& root_path);
    ~MiniaudioManager();

    // --- IAudioManager Interface ---
    bool Init() override;
    using EngineInitializer = ma_result (*)(const ma_engine_config*, ma_engine*);
    // The engine owns its device as `initialize_engine` sets it up: no recovery.
    bool Init(EngineInitializer initialize_engine);
    // As Init(), playing through `device`. Its render function must be RenderOutput
    // with this manager as user data.
    bool Init(std::unique_ptr<Audio::IAudioOutputDevice> device);
    static void RenderOutput(void* manager, float* output, ma_uint32 frames);

    using SpatializerFactory = std::function<std::unique_ptr<Audio::ISpatializer>()>;
    using WorldFollower =
        std::function<void(const std::weak_ptr<const ::Luminumbra::Systems::SHIELD_WorldSystem>&)>;
    // Call before Init. Each opened engine gets a new one; without it, sounds are panned.
    // `follow_world` hears which world the player is in, and an empty one when it ends.
    void UseSpatializer(SpatializerFactory factory, WorldFollower follow_world = {}) {
        m_makeSpatializer = std::move(factory);
        m_followWorld = std::move(follow_world);
    }
    [[nodiscard]] bool FollowsWorld() const {
        return static_cast<bool>(m_followWorld);
    }
    // Every in-game frame, like SetPhysicsSystem. DetachPhysicsSystem ends it.
    void
    SetAcousticWorld(const std::weak_ptr<const ::Luminumbra::Systems::SHIELD_WorldSystem>& world) {
        if (m_followWorld)
            m_followWorld(world);
    }
    void Update() override;
    void Shutdown() override;
    void PlayPropVoices(std::span<const PropVoice> voices) override;
    void ClearPropVoices() override;
    bool IsPlaybackEnabled() const override {
        return m_engine != nullptr;
    }
    std::string OutputUnavailableReason() const override;
    const Materials::PhysicalMaterialRegistry* PhysicalMaterials() const override {
        return m_physicalMaterials ? &*m_physicalMaterials : nullptr;
    }
    Audio::SoundMixer* Sounds() override {
        return m_sounds.get();
    }
    bool SetSoundPreset(const std::string& name) override;
    void SetHeadphones(bool headphones) override;
    void SetDoppler(bool on) override {
        m_doppler = on;
        ApplySoundLevels();
    }
    bool SetListening(const std::string& choice) override;
    bool HasHeadphoneMode() const override {
        return m_sounds && m_sounds->HasHeadphoneMode();
    }
    // Device state and applied levels; inactive with a reason before Init.
    [[nodiscard]] Audio::EffectiveAudioState OutputState() const {
        return m_output ? m_output->State() : Audio::EffectiveAudioState{};
    }

    // Const diagnostic reads the live engine/device and routing nodes, not launch flags.
    AudioBackendState AcceptanceState() const {
        auto* device = m_engine ? ma_engine_get_device(m_engine.get()) : nullptr;
        return {.mode = "device",
                .playback_enabled = OutputUnavailableReason().empty(),
                .engine_initialized = m_engine != nullptr,
                .device_started = m_output ? m_output->State().output_active
                                           : device && ma_device_is_started(device) == MA_TRUE,
                .sfx_routed = m_sfxGroup != nullptr,
                .ambient_routed = m_ambientGroup != nullptr,
                .events_routed = m_eventsGroup != nullptr,
                .ui_routed = m_uiGroup != nullptr,
                .playback_volumes =
                    m_engine && m_sfxGroup
                        ? std::optional<AudioVolumes>({ma_engine_get_volume(m_engine.get()),
                                                       // Music-bus setting as applied; voice gain
                                                       // also folds bank volume and ducking.
                                                       m_musicVolume,
                                                       ma_sound_group_get_volume(m_sfxGroup.get())})
                        : std::nullopt,
                .telemetry_enabled = false,
                .retained_requests = 0};
    }

    bool LoadBank(const std::string& bankPath) override;
    void UnloadBank(const std::string& bankPath) override;
    [[nodiscard]] bool HasSpatialOneShot(const AudioEventID& event) const {
        const auto found = m_eventDefinitions.find(event);
        return found != m_eventDefinitions.end() && !found->second.is_2d &&
               !found->second.is_looping && !found->second.files.empty();
    }

    void SetListenerTransform(const glm::vec3& position,
                              const glm::vec3& forward,
                              const glm::vec3& up) override;

    bool PlayEvent(const AudioEventID& eventID, AudioEventHandle& outHandle) override;
    AudioEventHandle PlayPart(const App::PartSound& binding,
                              std::uint64_t site,
                              std::size_t lod,
                              const glm::vec3& position,
                              float wetness) override;

    static constexpr ma_uint32 kSampleRate = 48000;
    static constexpr ma_uint32 kPeriodFrames = 480;
    static constexpr std::size_t kLogicalLimit = 1024;
    static constexpr std::size_t kRenderLimit = 64;
    struct SpatialState {
        std::size_t logical = 0;
        std::size_t rendered = 0;
        std::array<std::uint64_t, kRenderLimit> ids{};
    };
    [[nodiscard]] SpatialState SpatialSources() const;
    [[nodiscard]] ma_uint64 VoiceFrames(AudioEventHandle handle) const;

    // NOTE: the re-stated defaults MUST match IAudioManager's (callers holding a
    // concrete MiniaudioManager* — e.g. EnvironmentalAudioSystem — bind these).
    bool PlayOneShot(const AudioEventID& eventID,
                     const glm::vec3& position,
                     BusId bus = BusId::Sfx) override;
    bool
    PlayOneShot2D(const AudioEventID& eventID, BusId bus = BusId::Sfx, float gain = 1.0f) override;
    bool ScheduleThunder(const Systems::StrikeEvent& strike,
                         float ground_y,
                         const glm::vec3& listener,
                         double elapsed_seconds) override;
    [[nodiscard]] std::optional<Audio::ThunderCue>
    PlanThunder(const Systems::StrikeEvent& strike,
                float ground_y,
                const glm::vec3& listener) const override;
    void PlayMusic(const AudioEventID& musicEventID) override;
    void StopMusic() override;

    void SetMasterVolume(float volume) override;
    void SetMusicVolume(float volume) override;
    void SetSfxVolume(float volume) override;
    void SetBusVolume(BusId bus, float volume) override;

    //  sidechain-duck tuning (ambient floor / attack / release; music
    // floor 1.0 = music duck disabled). Safe to call any time; render-only.
    void SetDuckParams(const Audio::DuckParams& params) {
        m_ducker.SetParams(params);
    }

    bool StopEvent(AudioEventHandle handle, bool immediate = true) override;
    bool SetEventPosition(AudioEventHandle handle, const glm::vec3& position) override;
    bool SetEventVolume(AudioEventHandle handle, float volume) override;
    bool
    SetEventParameter(AudioEventHandle handle, const AudioParamID& paramID, float value) override;

    // Environment effects
    void SetEnvironment(const AudioEnvironment& environment);
    void SetWindParameters(const glm::vec3& direction, float strength);
    void UpdateAudioOcclusion(AudioEventHandle handle, float occlusion_factor);
    void SetGlobalReverb(float wet, float dry, float decay);
    void SetGlobalReverb(const Audio::DiffuseReverbParams& params);
    void SetGlobalReverb(const Audio::AcousticReverbParameters& params);
    [[nodiscard]] const Audio::AcousticReverbParameters& CurrentReverbParameters() const {
        return m_reverbParameters;
    }

    // Environmental Audio
    void
    PlayAmbientLoop(const AudioEventID& eventID, const glm::vec3& position, float radius) override;
    void StopAmbientLoop(const AudioEventID& eventID) override;
    void SetAmbientVolume(const AudioEventID& eventID, float scale) override;
    AudioEventHandle UpdateBiomeLoop(const AudioEventID& eventID,
                                     AudioEventHandle handle,
                                     const glm::vec3& position,
                                     float scale) override;

    // Non-positional beds share the ambient bus, independently of spatial loops with
    // the same bank key. Zero fades out. Release forces a fresh start after silence
    // even when the next world requests the same key before the fade finishes.
    void SetAmbientBedTarget(const AudioEventID& event, float gain);
    void ReleaseAmbientBed(const AudioEventID& event);
    [[nodiscard]] std::size_t AmbientBedCount() const {
        return m_ambientBeds.size();
    }
    [[nodiscard]] std::uint64_t PlaybackRevision() const {
        return m_playbackRevision;
    }

    // Spatial Audio Clustering Integration
    void SetPhysicsSystem(::Luminumbra::Systems::PhysicsSystem* physics_system);
    // World-replacement boundary: unbind so Update() cannot touch a freed PhysicsSystem.
    void DetachPhysicsSystem() override {
        SetPhysicsSystem(nullptr);
        SetAcousticWorld({});
        ClearThunder();
        if (m_sounds) {
            m_sounds->ResetWorld();
            m_sounds->ForgetEventIds();
        }
    }
    // Number of times the spatial-cluster physics binding actually changed (the
    // per-frame re-issue is not a change). Diagnostic; used by the regression test.
    std::uint64_t physics_binding_changes() const {
        return m_cluster_physics_binding_changes;
    }
    void EnableSpatialClustering(bool enabled) {
        m_spatial_clustering_enabled = enabled;
    }
    bool IsSpatialClusteringEnabled() const {
        return m_spatial_clustering_enabled;
    }

    // Bounded library occlusion, transmission, and doorway diffraction controls.
    void SetAcousticOcclusionEnabled(bool enabled);
    [[nodiscard]] bool IsAcousticOcclusionEnabled() const;
    void SetAcousticOcclusionConfig(const Audio::AcousticOcclusionConfig& config);
    [[nodiscard]] Audio::AcousticOcclusionConfig AcousticOcclusionConfig() const;
    void SetAcousticMaterials(Audio::AcousticOcclusionMaterialTable materials);
    void SetAcousticRaycastOverride(Audio::AcousticRaycastFn raycast);
    [[nodiscard]] std::optional<Audio::AcousticOcclusionState>
    GetVoiceOcclusionState(AudioEventHandle handle) const;
    [[nodiscard]] std::uint32_t LastOcclusionRayCount() const;

    //  read-back ceiling: geometry occlusion never scales a voice below
    // this fraction of its base gain (0.7 => a FULLY blocked sound keeps 30% of
    // its loudness, so it stays localizable rather than vanishing). Matches the
    // legacy UpdateAudioOcclusion 0.7 factor so the two occlusion paths agree.
    static constexpr float kOcclusionMaxAttenuation = 0.7f;

    //  pure, device-free final-volume fold (the read-back of the spatial
    // cluster's computed occlusion onto a voice's linear volume):
    //   base               authored per-voice gain (def->volume, post env mult)
    //   busGain            extra per-voice gain NOT already on the bus group node
    //                      (1.0 in the live path — the sfx/ambient/events/ui group
    //                      already carries the user bus gain)
    //   spatialAttenuation distance/LOD attenuation scalar in [0,1] (1.0 in the
    //                      live path — miniaudio's spatializer already applies the
    //                      distance falloff at the voice; passing 1 avoids double
    //                      applying it)
    //   occlusion01        0..1 blockage from the physics raycast (0 = clear line
    //                      of sight, 1 = fully blocked)
    // Monotonic DECREASING in occlusion; at occlusion 0 the result is exactly
    // base*busGain*spatialAttenuation (i.e. unchanged from the pre-read-back
    // behaviour); the result is clamped to [0, base*busGain]. static + inlined in
    // the header so it unit-tests with no audio device and no link to miniaudio.
    static float
    ComputeFinalVolume(float base, float busGain, float spatialAttenuation, float occlusion01) {
        // Clamp inputs to sane ranges: gains are non-negative; the distance
        // attenuation and the occlusion fraction each live in [0,1].
        if (base < 0.0f)
            base = 0.0f;
        if (busGain < 0.0f)
            busGain = 0.0f;
        if (spatialAttenuation < 0.0f)
            spatialAttenuation = 0.0f;
        else if (spatialAttenuation > 1.0f)
            spatialAttenuation = 1.0f;
        if (occlusion01 < 0.0f)
            occlusion01 = 0.0f;
        else if (occlusion01 > 1.0f)
            occlusion01 = 1.0f;

        const float ceiling = base * busGain; // loudest achievable gain
        // occlusion 0 => factor 1.0 (unchanged); occlusion 1 => factor 1 - 0.7.
        const float occlusionFactor = 1.0f - occlusion01 * kOcclusionMaxAttenuation;
        float volume = ceiling * spatialAttenuation * occlusionFactor;

        // Belt-and-suspenders bound (already implied by the input clamps): a
        // voice is never louder than base*busGain, never below silence.
        if (volume < 0.0f)
            volume = 0.0f;
        else if (volume > ceiling)
            volume = ceiling;
        return volume;
    }

private:
    friend class HeadlessAudioHarness;
    // Bypass leaves out the sound mixer and its master limiter, whose look-ahead
    // delays everything: for measuring one bus of the graph sample by sample.
    enum class MasterStage {
        On,
        Bypass
    };
    bool InitEngine(EngineInitializer initialize_engine,
                    ma_engine_config capture_config,
                    MasterStage master = MasterStage::On);
    std::unique_ptr<Audio::SoundMixer> MakeSoundMixer(ma_vfs* vfs);
    void ApplySoundLevels();
    void UpdateGraph(std::optional<float> block_seconds);

    ma_result LoadSoundResource(const std::string& path, ma_sound* sound, uint32_t flags);
    const AudioEventDefinition* GetEventDefinition(const AudioEventID& eventID);
    void ApplyEnvironmentalEffects(ma_sound* sound);
    void UpdateWindEffect();
    float CalculateOcclusion(const glm::vec3& source, const glm::vec3& listener);
    void ApplySpatialOcclusionAndTransmission(const glm::vec3& listener_pos);
    void TryLoadAcousticMaterialsFromDisk();

    // / bus plumbing. GroupFor maps a BusId to the ma_sound_group
    // playback attaches to (nullptr => engine endpoint, the pre-bus behaviour —
    // also the graceful fallback if group init ever failed). ApplyAmbientBusGain
    // composes the user ambient volume with the ducker's sidechain gain.
    ma_sound_group* GroupFor(BusId bus) const;
    void ApplyAmbientBusGain();

    std::string m_rootPath;
    // Configured only for capture; callbacks outlive all engine decoder jobs.
    ma_vfs_callbacks m_captureVfs{};
    // Mixes on top of the engine's graph and limits the sum, on the audio thread.
    // Lives from before the engine opens until after it has closed.
    std::unique_ptr<Audio::SoundMixer> m_sounds;
    std::unique_ptr<ma_engine> m_engine;
    // Pulls the engine. Null when the engine owns its device or has none.
    std::unique_ptr<Audio::AudioOutput> m_output;
    SpatializerFactory m_makeSpatializer;
    WorldFollower m_followWorld;
    void FollowOutputDevice();
    Audio::SoundPreset m_soundPreset = luminumbra::core::mix_presets::kDefault;
    bool m_headphones = false;
    bool m_doppler = false;
    bool m_headphonesFollowDevice = false;
    std::unordered_map<AudioEventID, AudioEventDefinition> m_eventDefinitions;

    // For controllable, active sounds
    std::unordered_map<AudioEventHandle, std::unique_ptr<ma_sound>> m_activeSounds;
    AudioEventHandle m_nextHandle = 1;

    struct SpatialVoice;
    std::unordered_map<AudioEventHandle, std::unique_ptr<SpatialVoice>> m_spatialVoices;
    std::unordered_map<std::uint64_t, AudioEventHandle> m_partSites;
    void SelectSpatialVoices();
    void RemoveSpatialVoice(AudioEventHandle handle);
    bool StartVoice(const AudioEventID& eventID,
                    AudioEventHandle& outHandle,
                    const glm::vec3& position,
                    BusId bus,
                    float radius = 0.0f,
                    const App::PartSound* part = nullptr,
                    std::uint64_t site = 0,
                    float gain = 1.0f);

    // Fire-and-forget 2D one-shots. Spatial one-shots share the handle budget.
    struct OneShotVoice {
        std::unique_ptr<ma_sound> sound;
        BusId bus = BusId::Sfx;
    };
    std::vector<OneShotVoice> m_oneShotSounds;

    void ClearThunder();
    struct ThunderSound;
    std::vector<std::unique_ptr<ThunderSound>> m_thunderSounds;
    Audio::AcousticMaterialTable m_thunderMaterials;

    struct PropSound {
        ma_audio_buffer buffer{};
        ma_sound sound{};
        bool buffered = false;
        bool initialized = false;
        ~PropSound();
    };
    std::vector<std::unique_ptr<PropSound>> m_propSounds;
    std::uint64_t m_propSample = 0, m_propFrame = 0;

    // the mix-bus groups. sfx hangs off the engine endpoint;
    // ambient/events/ui are CHILDREN of sfx (so user.audio_sfx scales them all).
    // Music keeps its existing per-sound volume path (untouched). ma_sound_group
    // nodes live in the mixing graph: heap-owned so their addresses are stable,
    // uninited in Shutdown AFTER all attached sounds, BEFORE the engine.
    std::unique_ptr<ma_sound_group> m_sfxGroup;
    std::unique_ptr<ma_sound_group> m_ambientGroup;
    std::unique_ptr<ma_sound_group> m_eventsGroup;
    std::unique_ptr<ma_sound_group> m_uiGroup;
    float m_masterVolume = 1.0f;
    float m_sfxVolume = 1.0f;     // user.audio_sfx
    float m_ambientVolume = 1.0f; // authored ambient-bus gain (pre-duck)
    float m_eventsVolume = 1.0f;
    float m_uiVolume = 1.0f;

    //  sidechain ducker (pure math, audio/MixerModel.h) — advanced with
    // WALL-CLOCK dt in Update; client-side presentation only, never sim.
    Audio::MixerDucker m_ducker;
    std::chrono::steady_clock::time_point m_lastUpdateTime{};
    bool m_hasLastUpdateTime = false;
    float m_lastAppliedAmbientGain = -1.0f; // dedupe ma_sound_group_set_volume calls
    float m_lastAppliedMusicDuckGain = -1.0f;

    // For music
    std::unique_ptr<ma_sound> m_currentMusic;
    AudioEventID m_currentMusicID;
    float m_musicVolume = 1.0f; // music-bus gain (user.audio.music); multiplies the bank volume

    // Environmental Audio
    AudioEnvironment m_currentEnvironment{};
    std::unordered_map<AudioEventID, AudioEventHandle> m_ambientSounds;

    struct AmbientBedVoice;
    std::unique_ptr<AmbientBedVoice> StartAmbientBed(const AudioEventID& event, float gain);
    void ReapAmbientBeds();
    std::unordered_map<AudioEventID, std::unique_ptr<AmbientBedVoice>> m_ambientBeds;
    std::uint64_t m_playbackRevision = 0;

    // Wind system
    glm::vec3 m_windDirection = {1.0f, 0.0f, 0.0f};
    float m_windStrength = 0.0f;

    // Echo and ambient reverb
    ma_delay m_echoDelay{};
    bool m_echoInitialized = false;

    struct ReverbNode;
    std::unique_ptr<ReverbNode> m_reverbNode;
    Audio::AcousticReverbParameters m_reverbParameters{};

    // For random selection in banks
    std::mt19937 m_rng;

    // Spatial audio clustering system
    std::unique_ptr<AudioSpatialCluster> m_spatial_cluster;
    std::unique_ptr<Audio::AcousticOcclusionMaterialTable> m_acousticMaterials;
    std::optional<Materials::PhysicalMaterialRegistry> m_physicalMaterials;
    std::unique_ptr<Audio::AcousticOcclusionSolver> m_occlusionSolver;
    Audio::AcousticRaycastFn m_acousticRaycastOverride;
    bool m_spatial_clustering_enabled = true;
    // Last physics system handed to the spatial cluster. SetPhysicsSystem is re-issued
    // every in-game frame so a world (re)load rebinds automatically; the binding is
    // logged only when this pointer actually changes, never per frame.
    ::Luminumbra::Systems::PhysicsSystem* m_cluster_physics_system = nullptr;
    std::uint64_t m_cluster_physics_binding_changes = 0;
};

} // namespace Luminumbra::Client
