#include "audio/MiniaudioManager.h"
#include "../../luminumbra_common/systems/PhysicsSystem.h"
#include "AudioSpatialCluster.h"
#include "app/WorldContentKit.h"
#include "audio/DiffuseReverb.h"
#include "audio/MiniaudioOutputDevice.h"
#include "audio/PropAudio.h"
#include "audio/SampleRamp.h"
#include "audio/SoundFileDecoder.h"
#include "audio/ThunderPropagation.h"
#include "core/Log.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <random>
#include <stdexcept>
#include <type_traits>

namespace Luminumbra::Client {
namespace {
// Capture's VFS owns encoded bytes read through the common verified handle.
// Streaming decoders retain this memory file until onClose; later jobs and
// resource-manager cache hits never reopen a previously checked source path.
struct CaptureAudioFile {
    std::string bytes;
    std::size_t position = 0;
};
template<typename Character>
ma_result OpenCaptureAudio(const Character* path, ma_uint32 mode, ma_vfs_file* file) {
    *file = nullptr;
    if (mode != MA_OPEN_MODE_READ)
        return MA_ACCESS_DENIED;
    try {
        auto input = std::make_unique<CaptureAudioFile>();
        if (!Filesystem::capture_content_paths().read_file(
                std::filesystem::path(path),
                input->bytes,
                static_cast<std::size_t>(std::numeric_limits<ma_int64>::max()),
                Filesystem::MissingContent::Optional))
            return MA_IO_ERROR;
        *file = input.release();
        return MA_SUCCESS;
    } catch (...) {
        Filesystem::capture_content_paths().refuse();
        return MA_IO_ERROR;
    }
}
ma_vfs_callbacks CaptureAudioCallbacks() {
    return {.onOpen =
                [](ma_vfs*, const char* path, ma_uint32 mode, ma_vfs_file* file) {
                    return OpenCaptureAudio(path, mode, file);
                },
            .onOpenW =
                [](ma_vfs*, const wchar_t* path, ma_uint32 mode, ma_vfs_file* file) {
                    return OpenCaptureAudio(path, mode, file);
                },
            .onClose =
                [](ma_vfs*, ma_vfs_file file) {
                    delete static_cast<CaptureAudioFile*>(file);
                    return MA_SUCCESS;
                },
            .onRead =
                [](ma_vfs*, ma_vfs_file file, void* output, std::size_t size, std::size_t* count) {
                    auto& input = *static_cast<CaptureAudioFile*>(file);
                    const auto available = std::min(size, input.bytes.size() - input.position);
                    if (available != 0)
                        std::memcpy(output, input.bytes.data() + input.position, available);
                    input.position += available;
                    *count = available;
                    return available == 0 && size != 0 ? MA_AT_END : MA_SUCCESS;
                },
            .onWrite =
                [](ma_vfs*, ma_vfs_file, const void*, std::size_t, std::size_t* count) {
                    *count = 0;
                    return MA_ACCESS_DENIED;
                },
            .onSeek =
                [](ma_vfs*, ma_vfs_file file, ma_int64 offset, ma_seek_origin origin) {
                    auto& input = *static_cast<CaptureAudioFile*>(file);
                    if (origin != ma_seek_origin_start && origin != ma_seek_origin_current &&
                        origin != ma_seek_origin_end)
                        return MA_BAD_SEEK;
                    const auto base = origin == ma_seek_origin_start     ? 0
                                      : origin == ma_seek_origin_current ? input.position
                                                                         : input.bytes.size();
                    const auto distance = offset < 0 ? static_cast<ma_uint64>(-(offset + 1)) + 1
                                                     : static_cast<ma_uint64>(offset);
                    if ((offset < 0 && distance > base) ||
                        (offset >= 0 && distance > input.bytes.size() - base))
                        return MA_BAD_SEEK;
                    input.position = offset < 0 ? base - static_cast<std::size_t>(distance)
                                                : base + static_cast<std::size_t>(distance);
                    return MA_SUCCESS;
                },
            .onTell =
                [](ma_vfs*, ma_vfs_file file, ma_int64* cursor) {
                    *cursor = static_cast<ma_int64>(static_cast<CaptureAudioFile*>(file)->position);
                    return MA_SUCCESS;
                },
            .onInfo =
                [](ma_vfs*, ma_vfs_file file, ma_file_info* info) {
                    info->sizeInBytes = static_cast<CaptureAudioFile*>(file)->bytes.size();
                    return MA_SUCCESS;
                }};
}

ma_result InitSoundFromFile(ma_engine* engine,
                            const char* path,
                            ma_uint32 flags,
                            ma_sound_group* group,
                            ma_fence* fence,
                            ma_sound* sound) {
    const auto result = ma_sound_init_from_file(engine, path, flags, group, fence, sound);
    // miniaudio 0.11.22 leaves the source allocation on resource-init failure.
    // A stream's init notification precedes the worker's final source access;
    // uninit queues an ordered teardown and waits before we release its storage.
    // Buffered callers here decode synchronously and roll back before returning.
    // Later sound-node init failures free and zero the source inside miniaudio.
    if (result != MA_SUCCESS && sound->pResourceManagerDataSource) {
        auto* source = sound->pResourceManagerDataSource;
        if ((flags & MA_SOUND_FLAG_STREAM) != 0) {
            auto& stream = source->backend.stream;
            if (ma_resource_manager_data_stream_result(&stream) == MA_BUSY) {
                // Synchronous init left BUSY only when it could not post the load job.
                // A failed post consumes an order number, so queued uninit would wait forever.
                ma_data_source_uninit(&stream.ds);
            } else {
                // On page-allocation failure 0.11.22 already uninitializes the decoder,
                // but leaves this flag set. Other stream-init failures never set it.
                stream.isDecoderInitialized = MA_FALSE;
                ma_resource_manager_data_source_uninit(source);
            }
        }
        ma_free(sound->pResourceManagerDataSource, &engine->allocationCallbacks);
        sound->pResourceManagerDataSource = nullptr;
    }
    return result;
}

// Keep invalid decoder output out of feedback histories and the final mix.
void SilenceNonFinite(float* samples, ma_uint64 count) {
    for (ma_uint64 i = 0; i < count; ++i) {
        if (!std::isfinite(samples[i]))
            samples[i] = 0.0f;
    }
}

template<ma_uint32 Flags = MA_NODE_FLAG_PASSTHROUGH, class Node>
bool InitStereoNode(ma_engine* engine, Node& node) {
    static_assert(std::is_standard_layout_v<Node> && offsetof(Node, node) == 0);
    static const ma_node_vtable table{Node::Process, nullptr, 1, 1, Flags};
    auto config = ma_node_config_init();
    const ma_uint32 channels = 2;
    config.vtable = &table;
    config.pInputChannels = &channels;
    config.pOutputChannels = &channels;
    return ma_engine_get_channels(engine) == channels &&
           ma_node_init(ma_engine_get_node_graph(engine),
                        &config,
                        &engine->allocationCallbacks,
                        &node.node) == MA_SUCCESS;
}
} // namespace

// The spatializer already supplies direction-dependent ear gains. Delay the far
// ear by the projected interaural travel time (up to 30 samples at 48 kHz).
// The audio thread alone owns the history. Detach the node before freeing sound.
struct MiniaudioManager::SpatialVoice {
    struct EarDelay {
        ma_node_base node{};
        ma_sound* sound = nullptr;
        static constexpr std::size_t kHistory = 32;
        std::array<std::array<float, 2>, kHistory> history{};
        std::size_t cursor = 0;
        std::atomic<float> low_pass_hz{Audio::kMaxLowPassHz};
        std::array<float, 2> lpf_stage1{};
        std::array<float, 2> lpf_stage2{};

        static void
        Process(ma_node* node, const float**, ma_uint32*, float** output, ma_uint32* frames) {
            auto& delay = *static_cast<EarDelay*>(node);
            SilenceNonFinite(output[0], 2ULL * *frames);
            const float side = ma_sound_get_direction_to_listener(delay.sound).x;
            if (std::isfinite(side)) {
                const std::size_t ear = side > 0 ? 1u : 0u;
                const auto lag =
                    static_cast<std::size_t>(std::min(std::abs(side), 1.0f) * 30.0f + 0.5f);
                // MA_NODE_FLAG_PASSTHROUGH presents the input in the output buffer.
                auto* samples = output[0];
                for (ma_uint32 i = 0; i < *frames; ++i, samples += 2) {
                    delay.history[delay.cursor] = {samples[0], samples[1]};
                    samples[ear] = delay.history[(delay.cursor + kHistory - lag) % kHistory][ear];
                    delay.cursor = (delay.cursor + 1) % kHistory;
                }
            }

            const float cutoff = delay.low_pass_hz.load(std::memory_order_relaxed);
            if (std::isfinite(cutoff) && cutoff < Audio::kLowPassBypassHz) {
                const float clamped =
                    std::clamp(cutoff, Audio::kMinLowPassHz, Audio::kLowPassBypassHz);
                constexpr float kTwoPiOverRate =
                    2.0f * 3.14159265358979323846f / static_cast<float>(kSampleRate);
                constexpr float kTwoStageScale = 1.553773974f; // 1 / sqrt(sqrt(2) - 1)
                const float alpha = 1.0f - std::exp(-kTwoPiOverRate * clamped * kTwoStageScale);
                auto* lpf_samples = output[0];
                for (ma_uint32 i = 0; i < *frames; ++i, lpf_samples += 2) {
                    for (std::size_t ch = 0; ch < 2; ++ch) {
                        delay.lpf_stage1[ch] += alpha * (lpf_samples[ch] - delay.lpf_stage1[ch]);
                        delay.lpf_stage2[ch] +=
                            alpha * (delay.lpf_stage1[ch] - delay.lpf_stage2[ch]);
                        lpf_samples[ch] = delay.lpf_stage2[ch];
                    }
                }
            } else {
                delay.lpf_stage1 = {0.0f, 0.0f};
                delay.lpf_stage2 = {0.0f, 0.0f};
            }
        }
    } delay;

    ma_node* target = nullptr;
    AudioEventHandle handle = 0;
    std::uint64_t id = 0;
    std::string soundId;
    AudioEventID event;
    BusId bus = BusId::Sfx;
    float base = 1.0f;
    bool cue = false;
    bool rendered = false;
    bool selected = false;

    bool Init(ma_engine* engine, ma_sound* sound) {
        if (!InitStereoNode(engine, delay))
            return false;
        delay.sound = sound;
        return ma_node_attach_output_bus(sound, 0, &delay.node, 0) == MA_SUCCESS;
    }

    ~SpatialVoice() {
        if (delay.sound)
            ma_node_uninit(&delay.node, &ma_sound_get_engine(delay.sound)->allocationCallbacks);
    }
};

void MiniaudioManager::SelectSpatialVoices() {
    // Control thread only. The mixer graph can reach just the selected nodes.
    const auto listener = ma_engine_listener_get_position(m_engine.get(), 0);
    std::array<SpatialVoice*, kLogicalLimit> candidates;
    std::size_t count = 0;
    for (auto& [handle, voice] : m_spatialVoices) {
        voice->selected = false;
        auto* sound = voice->delay.sound;
        const auto pos = ma_sound_get_position(sound);
        const glm::vec3 delta(pos.x - listener.x, pos.y - listener.y, pos.z - listener.z);
        if (voice->base > 0 && glm::length(delta) < ma_sound_get_max_distance(sound) &&
            ma_sound_is_playing(sound) && !ma_sound_at_end(sound))
            candidates[count++] = voice.get();
    }
    const auto winners = std::min(kRenderLimit, count);
    std::partial_sort(candidates.data(),
                      candidates.data() + winners,
                      candidates.data() + count,
                      [](const SpatialVoice* a, const SpatialVoice* b) {
                          if (a->cue != b->cue)
                              return a->cue;
                          if (a->id != b->id)
                              return a->id < b->id;
                          return a->handle < b->handle;
                      });
    for (std::size_t i = 0; i < winners; ++i)
        candidates[i]->selected = true;

    // Detach all losers first, including when a cue arrives mid-frame.
    for (auto& [handle, voice] : m_spatialVoices) {
        if (voice->rendered && !voice->selected) {
            ma_node_detach_output_bus(&voice->delay.node, 0);
            voice->rendered = false;
            voice->delay.low_pass_hz.store(Audio::kMaxLowPassHz, std::memory_order_relaxed);
            m_spatial_cluster->RemoveAudioSource(handle);
            if (m_occlusionSolver) {
                m_occlusionSolver->RemoveSource(handle);
            }
            if (voice->bus == BusId::Events)
                m_ducker.OnEventEnd();
        }
    }
    for (std::size_t i = 0; i < winners; ++i) {
        auto& voice = *candidates[i];
        if (!voice.rendered &&
            ma_node_attach_output_bus(&voice.delay.node, 0, voice.target, 0) == MA_SUCCESS) {
            voice.rendered = true;
            if (m_spatial_clustering_enabled) {
                auto* sound = voice.delay.sound;
                const auto pos = ma_sound_get_position(sound);
                m_spatial_cluster->AddAudioSource(voice.handle,
                                                  {pos.x, pos.y, pos.z},
                                                  voice.base,
                                                  ma_sound_get_min_distance(sound),
                                                  ma_sound_get_max_distance(sound));
                if (m_occlusionSolver) {
                    m_occlusionSolver->UpsertSource(voice.handle, {pos.x, pos.y, pos.z});
                }
            }
            if (voice.bus == BusId::Events)
                m_ducker.OnEventStart();
        }
    }
}

void MiniaudioManager::RemoveSpatialVoice(AudioEventHandle handle) {
    if (m_occlusionSolver) {
        m_occlusionSolver->RemoveSource(handle);
    }
    const auto it = m_spatialVoices.find(handle);
    if (it == m_spatialVoices.end())
        return;
    if (it->second->rendered && it->second->bus == BusId::Events)
        m_ducker.OnEventEnd();
    if (!it->second->soundId.empty())
        m_partSites.erase(it->second->id);
    m_spatialVoices.erase(it);
}

MiniaudioManager::SpatialState MiniaudioManager::SpatialSources() const {
    SpatialState state;
    state.logical = m_spatialVoices.size();
    for (const auto& [handle, voice] : m_spatialVoices)
        if (voice->rendered)
            state.ids[state.rendered++] = voice->id;
    std::sort(state.ids.data(), state.ids.data() + state.rendered);
    return state;
}

ma_uint64 MiniaudioManager::VoiceFrames(AudioEventHandle handle) const {
    const auto it = m_activeSounds.find(handle);
    return it == m_activeSounds.end() ? 0 : ma_sound_get_time_in_pcm_frames(it->second.get());
}

// The mixer owns the envelope. The control thread publishes normalized targets
// and reclaims the graph only after the mixer acknowledges silence.
struct MiniaudioManager::AmbientBedVoice {
    struct Envelope {
        ma_node_base node{};
        static_assert(std::atomic<float>::is_always_lock_free);
        static constexpr float kSilent = -1.0f;
        static constexpr ma_uint32 kFadeFrames = kSampleRate / 4;
        std::atomic<float> target{};
        AudioModel::SampleRamp<kFadeFrames> gain;
        float base = 1.f;

        static void
        Process(ma_node* node, const float**, ma_uint32*, float** output, ma_uint32* frames) {
            auto& ramp = *static_cast<Envelope*>(node);
            ramp.gain.Set(std::max(0.f, ramp.target.load(std::memory_order_relaxed)));
            auto* samples = output[0];
            for (ma_uint32 i = 0; i < *frames; ++i, samples += 2) {
                const float scale = ramp.base * ramp.gain.Next();
                samples[0] *= scale;
                samples[1] *= scale;
            }
            if (ramp.gain.Silent()) {
                // A reversal published during this block wins over the acknowledgement.
                float zero = 0;
                ramp.target.compare_exchange_strong(zero, kSilent, std::memory_order_relaxed);
            }
        }
    } envelope;

    ma_sound sound{};
    bool loaded = false;
    const ma_allocation_callbacks* hooks = nullptr;
    bool releasing = false;
    float queuedGain = 0;

    ~AmbientBedVoice() {
        if (hooks)
            ma_node_uninit(&envelope.node, hooks);
        if (loaded)
            ma_sound_uninit(&sound);
    }
};

std::unique_ptr<MiniaudioManager::AmbientBedVoice>
MiniaudioManager::StartAmbientBed(const AudioEventID& event, float gain) {
    const auto* def = GetEventDefinition(event);
    if (!def || def->files.empty())
        return {};

    auto voice = std::make_unique<AmbientBedVoice>();
    const auto path = m_rootPath + def->files.front();
    constexpr ma_uint32 flags = MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_PITCH |
                                MA_SOUND_FLAG_NO_SPATIALIZATION |
                                MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT;
    if (InitSoundFromFile(m_engine.get(), path.c_str(), flags, nullptr, nullptr, &voice->sound) !=
        MA_SUCCESS)
        return {};
    voice->loaded = true;
    if (!InitStereoNode(m_engine.get(), voice->envelope))
        return {};
    voice->hooks = &m_engine->allocationCallbacks;
    voice->envelope.target.store(gain, std::memory_order_relaxed);
    ma_sound_set_looping(&voice->sound, MA_TRUE);
    voice->envelope.base = def->volume * m_currentEnvironment.ambient_volume;
    auto* bus = GroupFor(BusId::Ambient);
    ma_node* downstream = bus ? static_cast<ma_node*>(bus) : ma_engine_get_endpoint(m_engine.get());
    if (ma_node_attach_output_bus(&voice->sound, 0, &voice->envelope.node, 0) != MA_SUCCESS ||
        ma_sound_start(&voice->sound) != MA_SUCCESS ||
        ma_node_attach_output_bus(&voice->envelope.node, 0, downstream, 0) != MA_SUCCESS)
        return {};
    return voice;
}

void MiniaudioManager::SetAmbientBedTarget(const AudioEventID& event, float gain) {
    if (!m_engine)
        return;
    gain = AudioModel::Clamp01(gain);
    const auto it = m_ambientBeds.find(event);
    if (it == m_ambientBeds.end()) {
        if (gain > 0 && m_ambientBeds.size() < kLogicalLimit) {
            if (auto voice = StartAmbientBed(event, gain))
                m_ambientBeds.emplace(event, std::move(voice));
        }
        return;
    }
    auto& voice = *it->second;
    if (voice.releasing)
        voice.queuedGain = gain;
    else
        voice.envelope.target.store(gain, std::memory_order_relaxed);
}

void MiniaudioManager::ReleaseAmbientBed(const AudioEventID& event) {
    const auto it = m_ambientBeds.find(event);
    if (it == m_ambientBeds.end())
        return;
    auto& voice = *it->second;
    voice.queuedGain = 0;
    if (!voice.releasing) {
        voice.releasing = true;
        voice.envelope.target.store(0, std::memory_order_relaxed);
    }
}

void MiniaudioManager::ReapAmbientBeds() {
    for (auto it = m_ambientBeds.begin(); it != m_ambientBeds.end();) {
        auto& voice = it->second;
        if (voice->envelope.target.load(std::memory_order_relaxed) < 0) {
            const float queued = voice->queuedGain;
            voice.reset();
            if (queued > 0)
                voice = StartAmbientBed(it->first, queued);
        }
        if (voice)
            ++it;
        else
            it = m_ambientBeds.erase(it);
    }
}

// Only the callback header needs to be pointer-interconvertible with ma_node_base.
struct MiniaudioManager::ReverbNode {
    struct Callback {
        ma_node_base node{};
        Audio::DiffuseReverb* stage = nullptr;

        static void Process(ma_node* node,
                            const float** input,
                            ma_uint32* available,
                            float** output,
                            ma_uint32* frames) {
            auto& callback = *static_cast<Callback*>(node);
            const auto consumed = std::min(*available, *frames);
            const std::size_t samples = 2u * static_cast<std::size_t>(*frames);
            const std::size_t copied = 2u * static_cast<std::size_t>(consumed);
            if (copied != 0)
                std::copy_n(input[0], copied, output[0]);
            std::fill(output[0] + copied, output[0] + samples, 0.0f);
            *available = consumed;
            callback.stage->process({output[0], samples});
        }
    };

    Audio::DiffuseReverb stage{kSampleRate, {.bypass = true}};
    Callback callback{{}, &stage};
    const ma_allocation_callbacks* hooks = nullptr;

    ~ReverbNode() {
        if (hooks)
            ma_node_uninit(&callback.node, hooks);
    }
};

// Keep graph nodes at stable addresses until the scheduled arrival finishes or the world ends.
struct MiniaudioManager::ThunderSound {
    ma_sound sound{};
    ma_lpf_node filter{};
    bool initialized = false;
    bool filtered = false;
    ma_uint64 start_frame = 0;
    bool ducking = false;

    ~ThunderSound() {
        if (initialized) {
            ma_sound_uninit(&sound);
        }
        if (filtered) {
            ma_lpf_node_uninit(&filter, nullptr);
        }
    }
};

MiniaudioManager::MiniaudioManager(const std::string& root_path)
    : m_rootPath(root_path)
    , m_engine(nullptr)
    , m_rng(std::random_device{}()) {
    // Initialize spatial clustering and bounded acoustic occlusion systems.
    // The bounded AcousticOcclusionSolver owns occlusion raycasts for live voices,
    // so disable unbudgeted cluster occlusion raycasts inside the manager.
    m_spatial_cluster = std::make_unique<AudioSpatialCluster>();
    m_spatial_cluster->SetOcclusionEnabled(false);
    m_acousticMaterials = std::make_unique<Audio::AcousticOcclusionMaterialTable>();
    m_occlusionSolver = std::make_unique<Audio::AcousticOcclusionSolver>();
}
MiniaudioManager::~MiniaudioManager() {
    Shutdown();
}

bool MiniaudioManager::Init() {
    return Init(std::make_unique<Audio::MiniaudioOutputDevice>(RenderOutput, this));
}

bool MiniaudioManager::Init(std::unique_ptr<Audio::IAudioOutputDevice> device) {
    auto config = ma_engine_config_init();
    config.noDevice = MA_TRUE;
    if (!InitEngine(ma_engine_init, config))
        return false;
    m_output = std::make_unique<Audio::AudioOutput>(
        std::move(device),
        [this](float* output, std::uint32_t frames) { RenderOutput(this, output, frames); },
        Audio::SavedAudioSettings{});
    ApplySoundLevels();
    // Opening is usually fast. A slow device keeps opening in the background.
    m_output->WaitForFirstAttempt(std::chrono::seconds(3));
    if (const auto reason = OutputUnavailableReason(); !reason.empty())
        LUMINUMBRA_CORE_WARN("No audio output yet: {}. Waiting for a device.", reason);
    return true;
}

void MiniaudioManager::RenderOutput(void* manager, float* output, ma_uint32 frames) {
    ma_engine_read_pcm_frames(
        static_cast<MiniaudioManager*>(manager)->m_engine.get(), output, frames, nullptr);
}

std::string MiniaudioManager::OutputUnavailableReason() const {
    if (!m_output)
        return IAudioManager::OutputUnavailableReason();
    return m_output->State().refusal_reason;
}

bool MiniaudioManager::SetSoundPreset(const std::string& name) {
    const auto preset = Audio::FindSoundPreset(name);
    if (!preset)
        return false;
    m_soundPreset = *preset;
    ApplySoundLevels();
    return true;
}

void MiniaudioManager::SetHeadphones(bool headphones) {
    m_headphonesFollowDevice = false;
    m_headphones = headphones;
    ApplySoundLevels();
}

bool MiniaudioManager::SetListening(const std::string& choice) {
    if (choice != "automatic") {
        if (choice != "speakers" && choice != "headphones")
            return false;
        SetHeadphones(choice == "headphones");
        return true;
    }
    m_headphonesFollowDevice = true;
    FollowOutputDevice();
    return true;
}

void MiniaudioManager::FollowOutputDevice() {
    if (!m_headphonesFollowDevice || !m_output)
        return;
    const auto state = m_output->State();
    // Between two devices the last answer stands.
    if (!state.output_active || state.active_device_id.empty())
        return;
    const bool headphones = Audio::LooksLikeHeadphones(state.active_device_id);
    if (headphones == m_headphones)
        return;
    m_headphones = headphones;
    ApplySoundLevels();
}

// Without a usable file the mixer still runs: it is also the master limiter.
std::unique_ptr<Audio::SoundMixer> MiniaudioManager::MakeSoundMixer(ma_vfs* vfs) {
    Audio::SoundMixerConfig config;
    const std::string path = m_rootPath + "data/audio/sound_events.json";
    if (Filesystem::ContentInput file(path); file.is_open()) {
        const std::string text((std::istreambuf_iterator<char>(file)), {});
        try {
            config.library = Audio::SoundLibrary::Parse(text);
            const auto& clips = config.library.ClipPaths();
            if (!clips.empty() && !Filesystem::ContentInput(m_rootPath + clips.front()).is_open())
                LUMINUMBRA_CORE_WARN("The sound pack is missing, so the world is silent. Run "
                                     "tools/assets/acquire.py.");
        } catch (const std::exception& error) {
            LUMINUMBRA_CORE_ERROR("No world sound will play: {} was refused. {}. "
                                  "Check it with tools/ci/check_sound_events.py.",
                                  path,
                                  error.what());
        }
    } else {
        LUMINUMBRA_CORE_WARN("No world sound will play: {} is missing.", path);
    }
    config.decoder = Audio::MakeSoundFileDecoder(m_rootPath, vfs);
    if (m_makeSpatializer)
        config.spatializer = m_makeSpatializer();
    config.seed = m_rng();
    return std::make_unique<Audio::SoundMixer>(std::move(config));
}

// The older graph applies its own levels; this repeats them for the mixer's sounds.
void MiniaudioManager::ApplySoundLevels() {
    if (m_sounds) {
        m_sounds->SetPreset(m_soundPreset);
        m_sounds->SetHeadphones(m_headphones);
        m_sounds->SetDoppler(m_doppler);
        m_sounds->SetMasterGain(m_masterVolume);
        m_sounds->SetBusGain(Audio::MixBus::Music, m_musicVolume);
        m_sounds->SetBusGain(Audio::MixBus::Ambient, m_sfxVolume * m_ambientVolume);
        m_sounds->SetBusGain(Audio::MixBus::Sfx, m_sfxVolume);
        m_sounds->SetBusGain(Audio::MixBus::Events, m_sfxVolume * m_eventsVolume);
        m_sounds->SetBusGain(Audio::MixBus::Ui, m_sfxVolume * m_uiVolume);
        m_sounds->SetBusGain(Audio::MixBus::Dialogue, m_sfxVolume);
    }
    if (m_output)
        m_output->ApplySettings({.master = m_masterVolume,
                                 .music = m_musicVolume,
                                 .sfx = m_sfxVolume,
                                 .ambient = m_ambientVolume,
                                 .spatial_mode = m_headphones && HasHeadphoneMode()
                                                     ? Audio::SpatialOutputMode::HeadphonesHrtf
                                                     : Audio::SpatialOutputMode::Speakers});
}

bool MiniaudioManager::Init(EngineInitializer initialize_engine) {
    return InitEngine(initialize_engine, ma_engine_config_init());
}

bool MiniaudioManager::InitEngine(EngineInitializer initialize_engine,
                                  ma_engine_config capture_config,
                                  MasterStage master) {
    m_engine = std::make_unique<ma_engine>();
    capture_config.channels = 2;
    capture_config.pProcessUserData = this;
    capture_config.onProcess = [](void* data, float* samples, ma_uint64 frames) {
        SilenceNonFinite(samples, frames * 2);
        if (auto* sounds = static_cast<MiniaudioManager*>(data)->m_sounds.get())
            sounds->MixInto({samples, static_cast<std::size_t>(frames) * 2});
    };
    capture_config.sampleRate = kSampleRate;
    capture_config.periodSizeInFrames = kPeriodFrames;
    const bool capture = Filesystem::capture_content_paths().active();
    if (capture) {
        m_captureVfs = CaptureAudioCallbacks();
        capture_config.pResourceManagerVFS = &m_captureVfs;
    }
    if (master == MasterStage::On)
        m_sounds = MakeSoundMixer(capture_config.pResourceManagerVFS);
    ma_result result = initialize_engine(&capture_config, m_engine.get());
    if (result != MA_SUCCESS) {
        LUMINUMBRA_CORE_ERROR("Failed to initialize miniaudio engine.");
        m_engine = nullptr;
        m_sounds.reset();
        return false;
    }

    // build the mix-bus group tree. sfx attaches to the engine
    // endpoint; ambient/events/ui attach UNDER sfx so user.audio_sfx scales every
    // non-music sound. All groups boot at volume 1.0 => the mix is byte-identical
    // to the pre-bus graph until a bus volume moves. A group-init failure is
    // non-fatal: GroupFor then returns nullptr and playback attaches straight
    // to the endpoint exactly as before.
    auto init_group =
        [this](std::unique_ptr<ma_sound_group>& group, ma_sound_group* parent, const char* name) {
            group = std::make_unique<ma_sound_group>();
            if (ma_sound_group_init(m_engine.get(), 0, parent, group.get()) != MA_SUCCESS) {
                LUMINUMBRA_CORE_WARN("Failed to init '{}' sound group; routing to endpoint.", name);
                group.reset();
            }
        };
    init_group(m_sfxGroup, nullptr, "sfx");
    init_group(m_ambientGroup, m_sfxGroup.get(), "ambient");
    init_group(m_eventsGroup, m_sfxGroup.get(), "events");
    init_group(m_uiGroup, m_sfxGroup.get(), "ui");
    // Prepare all room storage on the control thread before starting voices.
    // Keep user gain and ducking upstream of the response.
    if (m_ambientGroup) {
        auto room = std::make_unique<ReverbNode>();
        if (InitStereoNode<MA_NODE_FLAG_CONTINUOUS_PROCESSING>(m_engine.get(), room->callback)) {
            room->hooks = &m_engine->allocationCallbacks;
            ma_node* downstream = m_sfxGroup ? static_cast<ma_node*>(m_sfxGroup.get())
                                             : ma_engine_get_endpoint(m_engine.get());
            auto* node = &room->callback.node;
            if (ma_node_attach_output_bus(node, 0, downstream, 0) == MA_SUCCESS &&
                ma_node_attach_output_bus(m_ambientGroup.get(), 0, node, 0) == MA_SUCCESS)
                m_reverbNode = std::move(room);
        }
    }

    m_ducker.Reset();
    m_hasLastUpdateTime = false;
    m_lastAppliedAmbientGain = -1.0f;
    m_lastAppliedMusicDuckGain = -1.0f;
    TryLoadAcousticMaterialsFromDisk();

    // A reopened graph must respect the listener's mix before any bed resumes.
    SetMasterVolume(m_masterVolume);
    SetSfxVolume(m_sfxVolume);
    ApplyAmbientBusGain();
    ApplySoundLevels();
    ++m_playbackRevision;
    LUMINUMBRA_CORE_INFO("Miniaudio Manager Initialized.");
    return true;
}

ma_sound_group* MiniaudioManager::GroupFor(BusId bus) const {
    switch (bus) {
        case BusId::Sfx:
            return m_sfxGroup.get();
        case BusId::Ambient:
            return m_ambientGroup.get();
        case BusId::Events:
            return m_eventsGroup.get();
        case BusId::Ui:
            return m_uiGroup.get();
        // Master/Music playback never attaches to an sfx group; endpoint routing.
        case BusId::Master:
        case BusId::Music:
        default:
            return nullptr;
    }
}

void MiniaudioManager::ApplyAmbientBusGain() {
    if (!m_ambientGroup)
        return;
    const float gain = m_ambientVolume * m_ducker.AmbientGain();
    if (gain != m_lastAppliedAmbientGain) {
        ma_sound_group_set_volume(m_ambientGroup.get(), gain);
        m_lastAppliedAmbientGain = gain;
    }
}

void MiniaudioManager::Update() {
    UpdateGraph(std::nullopt);
}

void MiniaudioManager::UpdateGraph(std::optional<float> block_seconds) {
    if (!m_engine)
        return;

    FollowOutputDevice();
    ReapAmbientBeds();

    // Update spatial audio clustering system
    if (m_spatial_clustering_enabled && m_spatial_cluster) {
        // Get listener position from miniaudio engine
        ma_vec3f ma_listener_pos = ma_engine_listener_get_position(m_engine.get(), 0);
        glm::vec3 listener_pos(ma_listener_pos.x, ma_listener_pos.y, ma_listener_pos.z);

        // Update spatial clustering (this handles batched occlusion calculations)
        m_spatial_cluster->Update(listener_pos, block_seconds.value_or(1.0f / 60.0f));
    }

    for (auto it = m_activeSounds.begin(); it != m_activeSounds.end();) {
        const auto voice = m_spatialVoices.find(it->first);
        // A virtual loop can return. An out-ranked transient must never play late.
        const bool dropped = voice != m_spatialVoices.end() && !voice->second->rendered &&
                             !ma_sound_is_looping(it->second.get());
        if (dropped || !ma_sound_is_playing(it->second.get()) ||
            ma_sound_at_end(it->second.get())) {
            // Remove from spatial clustering system
            m_spatial_cluster->RemoveAudioSource(it->first);

            RemoveSpatialVoice(it->first);
            ma_sound_uninit(it->second.get());
            it = m_activeSounds.erase(it);
        } else {
            ++it;
        }
    }

    SelectSpatialVoices();

    // Feed bounded library occlusion, transmission, and doorway diffraction
    // into every active 3D voice (both linear level gain and DSP low-pass cutoff).
    if (m_spatial_clustering_enabled && !m_spatialVoices.empty()) {
        const ma_vec3f ma_listener = ma_engine_listener_get_position(m_engine.get(), 0);
        const glm::vec3 listener_pos(ma_listener.x, ma_listener.y, ma_listener.z);
        ApplySpatialOcclusionAndTransmission(listener_pos);
    }

    // A scheduled voice may not yet be playing. Reap only at the end.
    std::erase_if(m_propSounds, [](const auto& voice) { return ma_sound_at_end(&voice->sound); });

    // A future start is neither a finished sound nor a reason to duck the ambient bed.
    std::erase_if(m_thunderSounds, [this](const auto& voice) {
        if (ma_sound_at_end(&voice->sound)) {
            if (voice->ducking) {
                m_ducker.OnEventEnd();
            }
            return true;
        }
        if (!voice->ducking &&
            ma_engine_get_time_in_pcm_frames(m_engine.get()) >= voice->start_frame &&
            ma_sound_is_playing(&voice->sound)) {
            m_ducker.OnEventStart();
            voice->ducking = true;
        }
        return false;
    });

    // Reap fire-and-forget 2D one-shots that have finished
    // playing. An Events-bus voice ending releases the sidechain duck (ref-counted).
    for (auto it = m_oneShotSounds.begin(); it != m_oneShotSounds.end();) {
        if (!ma_sound_is_playing(it->sound.get())) {
            if (it->bus == BusId::Events) {
                m_ducker.OnEventEnd();
            }
            ma_sound_uninit(it->sound.get());
            it = m_oneShotSounds.erase(it);
        } else {
            ++it;
        }
    }

    // The client uses wall time and offline pulls use the exact block duration.
    float dt = block_seconds.value_or(0.0f);
    if (!block_seconds) {
        const auto now = std::chrono::steady_clock::now();
        if (m_hasLastUpdateTime) {
            dt = std::chrono::duration<float>(now - m_lastUpdateTime).count();
            dt = std::clamp(dt, 0.0f, 0.25f);
        }
        m_lastUpdateTime = now;
        m_hasLastUpdateTime = true;
    }
    m_ducker.Advance(dt);
    ApplyAmbientBusGain();

    // Optional music duck (DuckParams::music_floor_gain < 1). Off by default:
    // MusicGain is exactly 1.0 then, and the first pass through here caches
    // it, so the music path is never re-scaled unless ducking music is enabled.
    const float music_duck = m_ducker.MusicGain();
    if (music_duck != m_lastAppliedMusicDuckGain) {
        m_lastAppliedMusicDuckGain = music_duck;
        if (m_currentMusic && m_ducker.params().music_floor_gain < 1.0f) {
            const AudioEventDefinition* def = nullptr;
            auto dit = m_eventDefinitions.find(m_currentMusicID);
            if (dit != m_eventDefinitions.end())
                def = &dit->second;
            ma_sound_set_volume(m_currentMusic.get(),
                                (def ? def->volume : 1.0f) * m_musicVolume * music_duck);
        }
    }

    // Update wind effects on active sounds
    UpdateWindEffect();

    if (m_sounds)
        m_sounds->Update(dt);
}

MiniaudioManager::PropSound::~PropSound() {
    if (initialized)
        ma_sound_uninit(&sound);
    if (buffered)
        ma_audio_buffer_uninit(&buffer);
}

void MiniaudioManager::ClearPropVoices() {
    m_propSounds.clear();
    m_propSample = m_propFrame = 0;
}

void MiniaudioManager::PlayPropVoices(std::span<const PropVoice> voices) {
    if (!m_engine || voices.empty())
        return;
    constexpr unsigned rate = PropAudio::kRate;
    const auto now = ma_engine_get_time_in_pcm_frames(m_engine.get());
    const auto device_rate = ma_engine_get_sample_rate(m_engine.get());
    const auto first = std::ranges::min_element(voices, {}, &PropVoice::sample)->sample;
    const auto to_frames = [device_rate](std::uint64_t samples) {
        return (samples / rate) * device_rate + ((samples % rate) * device_rate + rate / 2) / rate;
    };
    // Rebase after a pause or a late batch, preserving intra-batch sample spacing.
    if (!m_propFrame || first < m_propSample ||
        m_propFrame + to_frames(first - m_propSample) < now) {
        m_propSample = first - first % PropAudio::kTick;
        m_propFrame = now + to_frames(480);
    }
    for (const auto& voice : voices) {
        if (m_propSounds.size() >= 64)
            break;
        auto node = std::make_unique<PropSound>();
        auto* sound = &node->sound;
        if (!voice.recording.empty()) {
            // Optional banks may be absent in an engine-only install.
            const auto found = m_eventDefinitions.find(voice.recording);
            if (found != m_eventDefinitions.end() && !found->second.files.empty() &&
                found->second.volume > 0) {
                const auto& def = found->second;
                const auto path = m_rootPath + def.files.front();
                node->initialized = InitSoundFromFile(m_engine.get(),
                                                      path.c_str(),
                                                      MA_SOUND_FLAG_DECODE,
                                                      GroupFor(BusId::Sfx),
                                                      nullptr,
                                                      sound) == MA_SUCCESS;
                if (node->initialized) {
                    ma_sound_set_volume(sound, voice.gain * def.volume);
                    ma_sound_set_pitch(sound, voice.pitch);
                }
            }
        }
        if (!node->initialized) {
            auto config = ma_audio_buffer_config_init(
                ma_format_f32, 1, voice.fallback.size(), voice.fallback.data(), nullptr);
            config.sampleRate = rate;
            if (ma_audio_buffer_init_copy(&config, &node->buffer) != MA_SUCCESS)
                continue;
            node->buffered = true;
            if (ma_sound_init_from_data_source(
                    m_engine.get(), &node->buffer, 0, GroupFor(BusId::Sfx), sound) != MA_SUCCESS)
                continue;
            node->initialized = true;
        }
        ma_sound_set_position(sound, voice.point.x, voice.point.y, voice.point.z);
        ma_sound_set_start_time_in_pcm_frames(sound,
                                              m_propFrame + to_frames(voice.sample - m_propSample));
        if (ma_sound_start(sound) == MA_SUCCESS)
            m_propSounds.push_back(std::move(node));
    }
}

void MiniaudioManager::Shutdown() {
    m_output.reset(); // After this nothing pulls the engine.
    ClearThunder();
    ClearPropVoices();
    if (m_occlusionSolver) {
        m_occlusionSolver->Clear();
    }
    if (m_engine) {
        StopMusic();
        m_partSites.clear();
        m_spatialVoices.clear();
        m_spatial_cluster->ClearSources();
        for (auto& entry : m_activeSounds) {
            ma_sound_uninit(entry.second.get());
        }
        m_activeSounds.clear();
        for (auto& voice : m_oneShotSounds) {
            ma_sound_uninit(voice.sound.get());
        }
        m_oneShotSounds.clear();
        m_ambientSounds.clear();
        m_ambientBeds.clear();
        m_windStrength = 0;
        // Bus groups: uninit AFTER every attached sound, BEFORE the engine.
        auto uninit_group = [](std::unique_ptr<ma_sound_group>& group) {
            if (group) {
                ma_sound_group_uninit(group.get());
                group.reset();
            }
        };
        uninit_group(m_ambientGroup);
        uninit_group(m_eventsGroup);
        uninit_group(m_uiGroup);
        uninit_group(m_sfxGroup);
        // the diffuse reverb node dies AFTER the groups (its only
        // input was the ambient group, already detached above), BEFORE the engine.
        m_reverbNode.reset();
        if (m_echoInitialized) {
            ma_delay_uninit(&m_echoDelay, &m_engine->allocationCallbacks);
            m_echoInitialized = false;
        }
        m_ducker.Reset();
        ma_engine_uninit(m_engine.get());
        m_engine = nullptr;
        m_sounds.reset();
        LUMINUMBRA_CORE_ERROR("Miniaudio Manager Shutdown.");
    }
}

bool MiniaudioManager::LoadBank(const std::string& bankPath) {
    const std::string full_path = m_rootPath + bankPath;
    Filesystem::ContentInput f(full_path);
    if (!f.is_open()) {
        LUMINUMBRA_CORE_ERROR("Failed to open sound bank: " + full_path);
        return false;
    }

    nlohmann::json bank_json;
    try {
        bank_json = nlohmann::json::parse(f);
    } catch (nlohmann::json::parse_error& e) {
        LUMINUMBRA_CORE_ERROR("Failed to parse sound bank JSON: " + full_path + " - " + e.what());
        return false;
    }

    // Refuse every capture reference before installing any event definitions.
    // Playback still verifies its own VFS open; discovery never authorizes it.
    if (Filesystem::capture_content_paths().active()) {
        try {
            for (const auto& event : bank_json["events"])
                for (const auto& file : event.at("files")) {
                    // Banks may name optional audio that is not installed. The
                    // stream still verifies every present file's owning handle
                    // and refuses missing references outside the content trees.
                    const Filesystem::ContentInput input(m_rootPath + file.get<std::string>());
                    if (!input && Filesystem::capture_content_paths().refused())
                        return false;
                }
        } catch (...) {
            Filesystem::capture_content_paths().refuse();
            return false;
        }
    }

    bool is_streaming = bank_json.value("streaming", false);

    for (auto& [event_id, event_def_json] : bank_json["events"].items()) {
        AudioEventDefinition def;
        def.files = event_def_json["files"].get<std::vector<std::string>>();
        def.volume = event_def_json.value("volume", 1.0f);
        def.pitch_variation = event_def_json.value("pitch_variation", 0.0f);
        def.is_2d = event_def_json.value("is_2d", false);
        def.is_looping = event_def_json.value("looping", false);
        def.is_streaming = is_streaming;

        // 3D audio properties
        def.min_distance = event_def_json.value("min_distance", 1.0f);
        def.max_distance = event_def_json.value("max_distance", 100.0f);
        def.rolloff_factor = event_def_json.value("rolloff_factor", 1.0f);
        def.attenuation_model = event_def_json.value("attenuation_model", "inverse");
        def.doppler_factor = event_def_json.value("doppler_factor", 1.0f);

        // Environmental Properties

        m_eventDefinitions[event_id] = def;
    }

    ++m_playbackRevision;
    LUMINUMBRA_CORE_INFO("Loaded sound bank: " + std::to_string(m_eventDefinitions.size()) +
                         " events from " + full_path);
    return true;
}

void MiniaudioManager::UnloadBank(const std::string&) {
    LUMINUMBRA_CORE_WARN("AUDIO WARNING: Unloading banks is not fully implemented.");
}

void MiniaudioManager::SetListenerTransform(const glm::vec3& position,
                                            const glm::vec3& forward,
                                            const glm::vec3& up) {
    if (!m_engine)
        return;
    ma_engine_listener_set_position(m_engine.get(), 0, position.x, position.y, position.z);
    ma_engine_listener_set_direction(m_engine.get(), 0, forward.x, forward.y, forward.z);
    ma_engine_listener_set_world_up(m_engine.get(), 0, up.x, up.y, up.z);
    if (m_sounds)
        m_sounds->SetListener({position, forward, up});
    SelectSpatialVoices();
}

bool MiniaudioManager::PlayEvent(const AudioEventID& eventID, AudioEventHandle& outHandle) {
    return StartVoice(eventID, outHandle, {}, BusId::Sfx);
}

AudioEventHandle MiniaudioManager::PlayPart(const App::PartSound& binding,
                                            std::uint64_t site,
                                            std::size_t lod,
                                            const glm::vec3& position,
                                            float wetness) {
    if (!m_engine || binding.soundId.empty() || lod >= binding.lodCount || !std::isfinite(wetness))
        return {};
    const auto* def = GetEventDefinition(binding.event);
    if (!def || def->is_2d)
        return {};

    // Water damps foliage more than hard contacts. Optical roughness is not
    // an input. Always rebase on the bank so successive samples don't compound.
    const bool rustle = binding.acousticClass == App::AcousticClass::Rustle;
    const float gain =
        def->volume * (1.0f - (rustle ? 0.6f : 0.2f) * std::clamp(wetness, 0.0f, 1.0f));
    if (const auto live = m_partSites.find(site); live != m_partSites.end()) {
        const auto handle = live->second;
        const auto& voice = *m_spatialVoices.at(handle);
        if (voice.soundId != binding.soundId || voice.event != binding.event ||
            rustle != (voice.bus == BusId::Ambient))
            return {};
        const auto pos = ma_sound_get_position(voice.delay.sound);
        if (position != glm::vec3(pos.x, pos.y, pos.z))
            SetEventPosition(handle, position);
        if (gain != voice.base)
            SetEventVolume(handle, gain);
        return handle;
    }
    AudioEventHandle handle{};
    StartVoice(binding.event,
               handle,
               position,
               rustle ? BusId::Ambient : BusId::Sfx,
               0.0f,
               &binding,
               site,
               gain);
    return handle;
}

bool MiniaudioManager::StartVoice(const AudioEventID& eventID,
                                  AudioEventHandle& outHandle,
                                  const glm::vec3& position,
                                  BusId bus,
                                  float radius,
                                  const App::PartSound* part,
                                  std::uint64_t site,
                                  float gain) {
    if (!m_engine)
        return false;
    const auto* def = GetEventDefinition(eventID);
    if (!def || def->files.empty() || (!def->is_2d && m_spatialVoices.size() >= kLogicalLimit))
        return false;

    auto sound = std::make_unique<ma_sound>();
    std::uniform_int_distribution<std::size_t> dist(0, def->files.size() - 1);
    const bool bed = radius > 0.0f;
    const auto index = bed ? 0u : dist(m_rng);
    const auto path = m_rootPath + def->files[index];
    // Leave spatial voices disconnected until position, gain and priority are ready.
    const ma_uint32 flags =
        MA_SOUND_FLAG_DECODE |
        (def->is_2d ? MA_SOUND_FLAG_NO_SPATIALIZATION : MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT);
    const auto result = InitSoundFromFile(m_engine.get(),
                                          path.c_str(),
                                          flags,
                                          def->is_2d ? GroupFor(bus) : nullptr,
                                          nullptr,
                                          sound.get());
    if (result != MA_SUCCESS) {
        if (bed) {
            LUMINUMBRA_CORE_WARN("PlayAmbientLoop: failed to load '{}' (ma_result {})",
                                 path,
                                 static_cast<int>(result));
        }
        return false;
    }

    ma_sound_set_volume(sound.get(), part ? gain : def->volume);
    ma_sound_set_looping(sound.get(),
                         bed || (part && part->acousticClass == App::AcousticClass::Rustle) ||
                             def->is_looping);
    if (bed)
        ma_sound_set_volume(sound.get(), def->volume * m_currentEnvironment.ambient_volume * gain);
    else if (!part)
        ApplyEnvironmentalEffects(sound.get());
    if (!bed && def->pitch_variation > 0.0f) {
        std::uniform_real_distribution<float> pitch(-def->pitch_variation, def->pitch_variation);
        ma_sound_set_pitch(sound.get(), 1.0f + pitch(m_rng));
    }
    if (!def->is_2d) {
        const float near_distance = bed ? radius * 0.3f : def->min_distance;
        const float far_distance = bed ? radius : def->max_distance;
        ma_sound_set_position(sound.get(), position.x, position.y, position.z);
        ma_sound_set_min_distance(sound.get(), near_distance);
        ma_sound_set_max_distance(sound.get(), far_distance);
        ma_sound_set_rolloff(sound.get(), def->rolloff_factor);
        ma_sound_set_doppler_factor(sound.get(), def->doppler_factor);
        if (def->attenuation_model == "linear")
            ma_sound_set_attenuation_model(sound.get(), ma_attenuation_model_linear);

        auto voice = std::make_unique<SpatialVoice>();
        if (!voice->Init(m_engine.get(), sound.get())) {
            voice.reset();
            ma_sound_uninit(sound.get());
            return false;
        }
        voice->bus = bus;
        voice->target = GroupFor(bus);
        if (!voice->target)
            voice->target = ma_engine_get_endpoint(m_engine.get());
        voice->base = ma_sound_get_volume(sound.get());
        voice->id = part ? site : m_nextHandle;
        voice->event = eventID;
        if (part) {
            voice->soundId = part->soundId;
            m_partSites.emplace(site, m_nextHandle);
        }
        voice->handle = m_nextHandle;
        voice->cue = bus == BusId::Events || eventID.starts_with("footstep_") ||
                     eventID.starts_with("warning_") ||
                     (part && part->acousticClass == App::AcousticClass::Contact);
        m_spatialVoices.emplace(m_nextHandle, std::move(voice));
    }
    ma_sound_start(sound.get());
    outHandle = m_nextHandle++;
    m_activeSounds[outHandle] = std::move(sound);
    SelectSpatialVoices();
    return true;
}

std::optional<Audio::ThunderCue> MiniaudioManager::PlanThunder(const Systems::StrikeEvent& strike,
                                                               float ground_y,
                                                               const glm::vec3& listener) const {
    return Audio::ComputeStrikeThunder(strike,
                                       ground_y,
                                       listener,
                                       m_thunderMaterials,
                                       Audio::MakeThunderRaycast(m_cluster_physics_system));
}

bool MiniaudioManager::ScheduleThunder(const Systems::StrikeEvent& strike,
                                       float ground_y,
                                       const glm::vec3& listener,
                                       double elapsed_seconds) {
    if (!m_engine) {
        return false;
    }
    const auto* def = GetEventDefinition("thunder");
    if (!def || def->files.empty()) {
        return true;
    }
    const auto now = ma_engine_get_time_in_pcm_frames(m_engine.get());
    const auto rate = ma_engine_get_sample_rate(m_engine.get());
    const auto cue = PlanThunder(strike, ground_y, listener);
    if (!cue)
        return false;
    // A strike and its echoes share a recording, independent of unrelated mixer RNG draws.
    const auto index = (strike.strike_tick ^ strike.storm_salt) % def->files.size();
    const auto path = m_rootPath + def->files[static_cast<std::size_t>(index)];
    auto* group = GroupFor(BusId::Events);
    ma_node* target = group ? static_cast<ma_node*>(group) : ma_engine_get_endpoint(m_engine.get());
    const auto schedule = [&](float delay, float gain, float cutoff) {
        if (gain <= 0.0f || m_thunderSounds.size() >= kRenderLimit) {
            return;
        }
        auto voice = std::make_unique<ThunderSound>();
        constexpr ma_uint32 flags =
            MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_PITCH | MA_SOUND_FLAG_NO_SPATIALIZATION;
        if (InitSoundFromFile(m_engine.get(), path.c_str(), flags, group, nullptr, &voice->sound) !=
            MA_SUCCESS) {
            return;
        }
        voice->initialized = true;
        const auto config =
            ma_lpf_node_config_init(ma_engine_get_channels(m_engine.get()), rate, cutoff, 2);
        if (ma_lpf_node_init(
                ma_engine_get_node_graph(m_engine.get()), &config, nullptr, &voice->filter) !=
            MA_SUCCESS) {
            return;
        }
        voice->filtered = true;
        if (ma_node_attach_output_bus(&voice->filter, 0, target, 0) != MA_SUCCESS ||
            ma_node_attach_output_bus(&voice->sound, 0, &voice->filter, 0) != MA_SUCCESS) {
            return;
        }
        ma_sound_set_volume(&voice->sound, gain);
        const auto offset = Audio::ThunderDelayFrames(delay, elapsed_seconds, rate);
        voice->start_frame = now + offset;
        ma_sound_set_start_time_in_pcm_frames(&voice->sound, voice->start_frame);
        if (ma_sound_start(&voice->sound) == MA_SUCCESS) {
            m_thunderSounds.push_back(std::move(voice));
        }
    };
    for (const auto& arrival : Audio::ArrivalsOf(*cue))
        schedule(arrival.delay_seconds, arrival.volume_multiplier, arrival.low_pass_hz);
    return true;
}

bool MiniaudioManager::PlayOneShot2D(const AudioEventID& eventID, BusId bus, float gain) {
    if (!m_engine)
        return false;
    const AudioEventDefinition* def = GetEventDefinition(eventID);
    if (!def || def->files.empty())
        return false;

    std::uniform_int_distribution<std::size_t> dist(0, def->files.size() - 1);
    const std::string& rel = def->files[dist(m_rng)];
    const std::string full_path = m_rootPath + rel;

    // routed as a MANAGED one-shot instead of the old
    // ma_engine_play_sound fire-and-forget so (a) the voice attaches to its bus
    // group and (b) an Events-bus voice's end can release the sidechain duck.
    // NO_PITCH + NO_SPATIALIZATION + volume left at the default 1.0 match the
    // inline-sound semantics ma_engine_play_sound used (bank volume was never
    // applied on this path), so the audible result is unchanged.
    auto sound = std::make_unique<ma_sound>();
    const uint32_t flags =
        MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_PITCH | MA_SOUND_FLAG_NO_SPATIALIZATION;
    if (InitSoundFromFile(
            m_engine.get(), full_path.c_str(), flags, GroupFor(bus), nullptr, sound.get()) !=
        MA_SUCCESS) {
        return false;
    }
    ma_sound_set_volume(sound.get(), gain > 0.0f ? std::min(gain, 1.0f) : 0.0f);
    ma_sound_start(sound.get());

    if (bus == BusId::Events) {
        m_ducker.OnEventStart(); // released when Update() reaps the finished voice
    }
    m_oneShotSounds.push_back(OneShotVoice{std::move(sound), bus});
    return true;
}

bool MiniaudioManager::PlayOneShot(const AudioEventID& eventID,
                                   const glm::vec3& position,
                                   BusId bus) {
    const auto* def = GetEventDefinition(eventID);
    if (def && def->is_2d)
        return PlayOneShot2D(eventID, bus, def->volume);
    AudioEventHandle handle{};
    return StartVoice(eventID, handle, position, bus);
}

// --- MODIFIED FUNCTION ---
void MiniaudioManager::PlayMusic(const AudioEventID& musicEventID) {
    if (!m_engine || musicEventID == m_currentMusicID)
        return;

    StopMusic();

    const AudioEventDefinition* def = GetEventDefinition(musicEventID);
    if (!def || def->files.empty()) {
        LUMINUMBRA_CORE_ERROR("Music event not found or has no files: " + musicEventID);
        return;
    }

    const std::string full_path = m_rootPath + def->files[0];

    uint32_t flags = MA_SOUND_FLAG_STREAM;
    if (def->is_2d) {
        flags |= MA_SOUND_FLAG_NO_SPATIALIZATION;
    }

    m_currentMusic = std::make_unique<ma_sound>();
    ma_result result = InitSoundFromFile(
        m_engine.get(), full_path.c_str(), flags, nullptr, nullptr, m_currentMusic.get());

    if (result != MA_SUCCESS) {
        LUMINUMBRA_CORE_ERROR("Failed to init music with ma_sound_init_from_file for '" +
                              full_path + "'. Miniaudio result: " + ma_result_description(result) +
                              " (" + std::to_string(result) + ")");
        m_currentMusic.reset();
        return;
    }

    ma_sound_set_volume(m_currentMusic.get(), def->volume * m_musicVolume);
    ma_sound_set_looping(m_currentMusic.get(), def->is_looping);
    ma_sound_start(m_currentMusic.get());

    m_currentMusicID = musicEventID;
    LUMINUMBRA_CORE_INFO("Started music event '{}' from '{}'.", musicEventID, full_path);
}
// --- END MODIFICATION ---

void MiniaudioManager::StopMusic() {
    if (m_currentMusic) {
        ma_sound_stop(m_currentMusic.get());
        ma_sound_uninit(m_currentMusic.get());
        m_currentMusic.reset();
        m_currentMusicID.clear();
    }
}

bool MiniaudioManager::StopEvent(AudioEventHandle handle, bool immediate) {
    auto it = m_activeSounds.find(handle);
    if (it != m_activeSounds.end()) {
        ma_sound_stop(it->second.get());
        m_spatial_cluster->RemoveAudioSource(handle);
        if (immediate) {
            RemoveSpatialVoice(handle);
            ma_sound_uninit(it->second.get());
            m_activeSounds.erase(it);
        }
        SelectSpatialVoices();
        return true;
    }
    return false;
}

bool MiniaudioManager::SetEventPosition(AudioEventHandle handle, const glm::vec3& position) {
    auto it = m_activeSounds.find(handle);
    if (it != m_activeSounds.end()) {
        ma_sound_set_position(it->second.get(), position.x, position.y, position.z);

        // Update spatial clustering system
        if (m_spatial_clustering_enabled && m_spatial_cluster) {
            m_spatial_cluster->UpdateSourcePosition(handle, position);
        }
        SelectSpatialVoices();

        return true;
    }
    return false;
}

void MiniaudioManager::SetMasterVolume(float volume) {
    m_masterVolume = volume;
    if (m_engine) {
        ma_engine_set_volume(m_engine.get(), volume);
    }
    ApplySoundLevels();
}

void MiniaudioManager::SetMusicVolume(float volume) {
    m_musicVolume = volume < 0.0f ? 0.0f : volume;
    ApplySoundLevels();
    // Re-scale the track that's already playing so the slider is felt immediately.
    if (m_currentMusic) {
        const AudioEventDefinition* def = nullptr;
        auto it = m_eventDefinitions.find(m_currentMusicID);
        if (it != m_eventDefinitions.end())
            def = &it->second;
        ma_sound_set_volume(m_currentMusic.get(), (def ? def->volume : 1.0f) * m_musicVolume);
    }
}

void MiniaudioManager::SetSfxVolume(float volume) {
    if (volume < 0.0f)
        volume = 0.0f;
    else if (volume > 1.0f)
        volume = 1.0f;
    m_sfxVolume = volume;
    // Group volume applies live to every playing + future non-music sound
    // (ambient/events/ui are children of this group)..
    if (m_sfxGroup) {
        ma_sound_group_set_volume(m_sfxGroup.get(), m_sfxVolume);
    }
    ApplySoundLevels();
}

void MiniaudioManager::SetBusVolume(BusId bus, float volume) {
    if (volume < 0.0f)
        volume = 0.0f;
    else if (volume > 1.0f)
        volume = 1.0f;
    switch (bus) {
        case BusId::Master:
            SetMasterVolume(volume);
            break;
        case BusId::Music:
            SetMusicVolume(volume);
            break;
        case BusId::Sfx:
            SetSfxVolume(volume);
            break;
        case BusId::Ambient:
            m_ambientVolume = volume;
            // Composed with the duck gain (never write the raw volume here or a
            // mid-duck slider move would pop the bed back to full volume).
            ApplyAmbientBusGain();
            break;
        case BusId::Events:
            m_eventsVolume = volume;
            if (m_eventsGroup)
                ma_sound_group_set_volume(m_eventsGroup.get(), volume);
            break;
        case BusId::Ui:
            m_uiVolume = volume;
            if (m_uiGroup)
                ma_sound_group_set_volume(m_uiGroup.get(), volume);
            break;
    }
    ApplySoundLevels();
}

bool MiniaudioManager::SetEventVolume(AudioEventHandle handle, float volume) {
    auto it = m_activeSounds.find(handle);
    if (it != m_activeSounds.end()) {
        ma_sound_set_volume(it->second.get(), volume);

        if (m_spatial_clustering_enabled && m_spatial_cluster) {
            m_spatial_cluster->UpdateSourceVolume(handle, volume);
        }

        // rebase the occlusion read-back on the caller's new volume (only
        // for tracked 3D voices) so Update re-occludes THIS value next frame
        // instead of clobbering it back to the old base.
        auto bit = m_spatialVoices.find(handle);
        if (bit != m_spatialVoices.end())
            bit->second->base = volume;
        SelectSpatialVoices();

        return true;
    }
    return false;
}

bool MiniaudioManager::SetEventParameter(AudioEventHandle handle,
                                         const AudioParamID& paramID,
                                         float value) {
    auto it = m_activeSounds.find(handle);
    if (it == m_activeSounds.end()) {
        return false;
    }

    if (paramID == "volume") {
        ma_sound_set_volume(it->second.get(), value);
        if (m_spatial_clustering_enabled && m_spatial_cluster) {
            m_spatial_cluster->UpdateSourceVolume(handle, value);
        }
        // rebase the occlusion read-back on the caller's new volume so
        // Update re-occludes it rather than clobbering it (tracked 3D voices only).
        auto bit = m_spatialVoices.find(handle);
        if (bit != m_spatialVoices.end())
            bit->second->base = value;
        SelectSpatialVoices();
        return true;
    }

    if (paramID == "pitch") {
        ma_sound_set_pitch(it->second.get(), value);
        return true;
    }

    return false;
}

const AudioEventDefinition* MiniaudioManager::GetEventDefinition(const AudioEventID& eventID) {
    auto it = m_eventDefinitions.find(eventID);
    if (it == m_eventDefinitions.end()) {
        LUMINUMBRA_CORE_ERROR("Unknown event ID: " + eventID);
        return nullptr;
    }
    return &it->second;
}

// === ENVIRONMENT EFFECTS ===

void MiniaudioManager::SetEnvironment(const AudioEnvironment& environment) {
    m_currentEnvironment = environment;

    // Initialize echo delay if not done
    if (!m_echoInitialized && m_engine) {
        ma_delay_config delayConfig = ma_delay_config_init(
            2, kSampleRate, static_cast<ma_uint32>(environment.echo_delay * kSampleRate), 0.3f);
        delayConfig.decay = environment.echo_decay;
        delayConfig.wet = 0.3f;
        delayConfig.dry = 0.7f;

        if (ma_delay_init(&delayConfig, &m_engine->allocationCallbacks, &m_echoDelay) ==
            MA_SUCCESS) {
            m_echoInitialized = true;
            LUMINUMBRA_CORE_INFO("Audio environment set: Echo initialized");
        }
    }

    LUMINUMBRA_CORE_INFO("Audio environment changed to type: {}",
                         static_cast<int>(environment.type));
}

void MiniaudioManager::SetWindParameters(const glm::vec3& direction, float strength) {
    m_windDirection = direction;
    m_windStrength = strength;
}

void MiniaudioManager::UpdateAudioOcclusion(AudioEventHandle handle, float occlusion_factor) {
    auto it = m_activeSounds.find(handle);
    if (it != m_activeSounds.end()) {
        // Apply occlusion by reducing high frequencies and volume
        float occluded_volume = (1.0f - occlusion_factor * 0.7f);
        ma_sound_set_volume(it->second.get(), occluded_volume);

        // In a more advanced implementation, you would apply low-pass filtering
        // This is a simplified approach
    }
}

void MiniaudioManager::SetGlobalReverb(float wet, float dry, float decay) {
    decay = std::max(0.0f, decay);
    SetGlobalReverb(
        Audio::DiffuseReverbParams{.wet = wet, .dry = dry, .rt60 = {decay, decay, decay}});
}

void MiniaudioManager::SetGlobalReverb(const Audio::DiffuseReverbParams& params) {
    m_reverbParameters = {};
    m_reverbParameters.wet = params.bypass ? 0.0f : std::clamp(params.wet, 0.0f, 1.0f);
    m_reverbParameters.dry = params.bypass ? 1.0f : std::clamp(params.dry, 0.0f, 1.0f);
    m_reverbParameters.rt60_bands = params.rt60;
    m_reverbParameters.decay =
        0.25f * params.rt60[0] + 0.50f * params.rt60[1] + 0.25f * params.rt60[2];
    m_reverbParameters.pre_delay_ms = 25.0f * std::clamp(params.size, 0.0f, 1.0f);
    m_reverbParameters.hf_damping = std::clamp(params.damping, 0.0f, 1.0f);
    if (m_reverbNode)
        m_reverbNode->stage.set_parameters(params);
}

void MiniaudioManager::SetGlobalReverb(const Audio::AcousticReverbParameters& params) {
    m_reverbParameters = params;
    m_reverbParameters.wet = std::clamp(params.wet, 0.0f, 1.0f);
    m_reverbParameters.dry = std::clamp(params.dry, 0.0f, 1.0f);
    m_reverbParameters.decay = std::max(0.0f, params.decay);
    // Keep the full estimate on the control thread. The DSP crossfades between
    // immediate and 25 ms taps and accepts only the numeric room controls.
    // An estimated room already includes high-frequency absorption in its bands,
    // so only authored damping may shorten the high band further.
    if (m_reverbNode) {
        m_reverbNode->stage.set_parameters(
            {.wet = m_reverbParameters.wet,
             .dry = m_reverbParameters.dry,
             .size = params.pre_delay_ms / 25.0f,
             .damping = params.from_override ? params.hf_damping : 0.0f,
             .rt60 = params.rt60_bands});
    }
}

void MiniaudioManager::PlayAmbientLoop(const AudioEventID& eventID,
                                       const glm::vec3& position,
                                       float radius) {
    StopAmbientLoop(eventID);
    AudioEventHandle handle{};
    if (radius > 0 && StartVoice(eventID, handle, position, BusId::Ambient, radius))
        m_ambientSounds.emplace(eventID, handle);
}

AudioEventHandle MiniaudioManager::UpdateBiomeLoop(const AudioEventID& eventID,
                                                   AudioEventHandle handle,
                                                   const glm::vec3& position,
                                                   float scale) {
    const auto* def = GetEventDefinition(eventID);
    if (!def)
        return {};
    if (handle) {
        SetEventVolume(handle, def->volume * m_currentEnvironment.ambient_volume * scale);
    } else {
        StartVoice(eventID, handle, position, BusId::Ambient, 1.0e6f, nullptr, 0, scale);
    }
    return handle;
}

void MiniaudioManager::StopAmbientLoop(const AudioEventID& eventID) {
    auto it = m_ambientSounds.find(eventID);
    if (it != m_ambientSounds.end()) {
        StopEvent(it->second);
        m_ambientSounds.erase(it);
    }
}

void MiniaudioManager::SetAmbientVolume(const AudioEventID& eventID, float scale) {
    auto it = m_ambientSounds.find(eventID);
    if (it == m_ambientSounds.end())
        return; // that bed isn't playing -> nothing to scale
    auto dit = m_eventDefinitions.find(eventID);
    const float base = (dit != m_eventDefinitions.end()) ? dit->second.volume : 1.0f;
    if (scale < 0.0f)
        scale = 0.0f;
    SetEventVolume(it->second, base * scale * m_currentEnvironment.ambient_volume);
}

void MiniaudioManager::ApplyEnvironmentalEffects(ma_sound* sound) {
    if (!sound)
        return;

    // Apply environment-based volume adjustments
    float env_volume_multiplier = 1.0f;

    switch (m_currentEnvironment.type) {
        case AudioEnvironmentType::Cave:
            env_volume_multiplier = 1.2f; // Caves amplify sound
            break;
        case AudioEnvironmentType::Outdoor:
            env_volume_multiplier = 0.9f; // Outdoors sounds travel less
            break;
        case AudioEnvironmentType::Forest:
            env_volume_multiplier = 0.8f; // Trees absorb sound
            break;
        case AudioEnvironmentType::Water:
            env_volume_multiplier = 0.6f; // Water muffles sound
            break;
        case AudioEnvironmentType::Underground:
        case AudioEnvironmentType::Canyon:
        case AudioEnvironmentType::Building:
            break;
    }

    float current_volume = ma_sound_get_volume(sound);
    ma_sound_set_volume(sound, current_volume * env_volume_multiplier);
}

void MiniaudioManager::UpdateWindEffect() {
    // Update wind-based environmental effects
    if (m_windStrength > 0.1f) {
        // Wind could affect all 3D sounds by adding subtle position jitter
        for (auto& [handle, sound] : m_activeSounds) {
            // Add wind-based sound variation
            float wind_variation = m_windStrength * 0.1f;
            std::uniform_real_distribution<float> wind_dist(-wind_variation, wind_variation);

            // Slightly randomize pitch to simulate wind effect
            float current_pitch = ma_sound_get_pitch(sound.get());
            float wind_pitch = current_pitch + wind_dist(m_rng) * 0.05f;
            ma_sound_set_pitch(sound.get(), std::clamp(wind_pitch, 0.8f, 1.2f));
        }
    }
}

float MiniaudioManager::CalculateOcclusion(const glm::vec3& source, const glm::vec3& listener) {
    // This would require integration with the physics/world system
    // to perform line-of-sight checks and calculate occlusion

    float distance = glm::distance(source, listener);

    // Simple distance-based occlusion approximation
    if (distance > 50.0f) {
        return std::min(0.8f, (distance - 50.0f) / 100.0f);
    }

    return 0.0f;
}

void MiniaudioManager::TryLoadAcousticMaterialsFromDisk() {
    if (!m_acousticMaterials || Filesystem::capture_content_paths().active()) {
        return;
    }
    try {
        m_thunderMaterials = Audio::AcousticMaterialTable::LoadFile(
            std::filesystem::path(m_rootPath) / "data/audio/acoustic_materials.json");
    } catch (const std::invalid_argument& error) {
        LUMINUMBRA_CORE_WARN("Thunder using open-air propagation: {}", error.what());
    }
    const auto path = std::filesystem::path(m_rootPath) / "data/common/physical_materials.json";
    Filesystem::ContentInput input(path, std::ios::binary);
    if (!input.is_open()) {
        return;
    }
    try {
        std::string bytes{std::istreambuf_iterator<char>(input), {}};
        if (bytes.empty() || bytes.size() > Materials::kMaxPhysicalMaterialBytes) {
            return;
        }
        m_physicalMaterials = Materials::PhysicalMaterialRegistry::Parse(bytes);
        *m_acousticMaterials =
            Audio::AcousticOcclusionMaterialTable::FromRegistry(*m_physicalMaterials);
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("Falling back to default acoustic material table: {}", error.what());
    }
}

void MiniaudioManager::ApplySpatialOcclusionAndTransmission(const glm::vec3& listener_pos) {
    if (!m_occlusionSolver || m_spatialVoices.empty()) {
        return;
    }
    for (const auto& [handle, voice] : m_spatialVoices) {
        if (!voice->rendered) {
            continue;
        }
        const ma_vec3f ma_src = ma_sound_get_position(voice->delay.sound);
        m_occlusionSolver->UpsertSource(handle, {ma_src.x, ma_src.y, ma_src.z});
    }

    Audio::AcousticRaycastFn raycast = m_acousticRaycastOverride;
    if (!raycast && m_cluster_physics_system && m_acousticMaterials) {
        raycast =
            Audio::MakePhysicsAcousticRaycast(*m_cluster_physics_system, *m_acousticMaterials);
    }

    m_occlusionSolver->Update(listener_pos, 1.0f / 60.0f, raycast);

    for (const auto& [handle, voice] : m_spatialVoices) {
        if (!voice->rendered) {
            continue;
        }
        auto* sound = voice->delay.sound;
        const auto state = m_occlusionSolver->GetSourceState(handle);
        const float level_gain = state ? state->level_gain : 1.0f;
        const float low_pass_hz = state ? state->low_pass_hz : Audio::kMaxLowPassHz;
        const float base = std::max(0.0f, voice->base);
        const float volume = std::clamp(base * level_gain, 0.0f, base);
        if (ma_sound_get_volume(sound) != volume) {
            ma_sound_set_volume(sound, volume);
        }
        voice->delay.low_pass_hz.store(low_pass_hz, std::memory_order_relaxed);
    }
}

void MiniaudioManager::SetAcousticOcclusionEnabled(bool enabled) {
    if (m_occlusionSolver) {
        m_occlusionSolver->SetEnabled(enabled);
    }
}

bool MiniaudioManager::IsAcousticOcclusionEnabled() const {
    return m_occlusionSolver ? m_occlusionSolver->IsEnabled() : false;
}

void MiniaudioManager::SetAcousticOcclusionConfig(const Audio::AcousticOcclusionConfig& config) {
    if (m_occlusionSolver) {
        m_occlusionSolver->SetConfig(config);
    }
}

Audio::AcousticOcclusionConfig MiniaudioManager::AcousticOcclusionConfig() const {
    return m_occlusionSolver ? m_occlusionSolver->Config() : Audio::AcousticOcclusionConfig{};
}

void MiniaudioManager::SetAcousticMaterials(Audio::AcousticOcclusionMaterialTable materials) {
    if (!m_acousticMaterials) {
        m_acousticMaterials =
            std::make_unique<Audio::AcousticOcclusionMaterialTable>(std::move(materials));
    } else {
        *m_acousticMaterials = std::move(materials);
    }
}

void MiniaudioManager::SetAcousticRaycastOverride(Audio::AcousticRaycastFn raycast) {
    m_acousticRaycastOverride = std::move(raycast);
}

std::optional<Audio::AcousticOcclusionState>
MiniaudioManager::GetVoiceOcclusionState(AudioEventHandle handle) const {
    return m_occlusionSolver ? m_occlusionSolver->GetSourceState(handle) : std::nullopt;
}

std::uint32_t MiniaudioManager::LastOcclusionRayCount() const {
    return m_occlusionSolver ? m_occlusionSolver->LastFrameRayCount() : 0u;
}

void MiniaudioManager::ClearThunder() {
    for (const auto& voice : m_thunderSounds) {
        if (voice->ducking) {
            m_ducker.OnEventEnd();
        }
    }
    m_thunderSounds.clear();
}

void MiniaudioManager::SetPhysicsSystem(::Luminumbra::Systems::PhysicsSystem* physics_system) {
    if (!m_spatial_cluster) {
        return;
    }
    m_spatial_cluster->SetPhysicsSystem(physics_system);
    // The caller re-issues this binding every in-game frame (FrameAudio.cpp) so that a
    // world (re)load rebinds without extra plumbing. Logging is edge-triggered: the
    // binding emits an INFO line only when it changes, avoiding synchronous logger
    // writes on the render thread for an unchanged binding.
    if (physics_system == m_cluster_physics_system) {
        return;
    }
    m_cluster_physics_system = physics_system;
    ++m_cluster_physics_binding_changes;
    if (physics_system) {
        LUMINUMBRA_CORE_INFO("Physics system integration established for audio spatial clustering");
    } else {
        LUMINUMBRA_CORE_INFO("Physics system detached from audio spatial clustering");
    }
}

} // namespace Luminumbra::Client
