#include "SteamAudioBackend.h"

#if defined(LUMINUMBRA_HAS_STEAM_AUDIO)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <fstream>
#include <limits>
#include <utility>
#include <vector>

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <phonon.h>

namespace Luminumbra::Client::Audio {
namespace {

constexpr int kFrames = static_cast<int>(kMixBlockFrames);
constexpr std::size_t kMaxSofaBytes = 64u * 1024u * 1024u;

IPLVector3 ToIpl(const glm::vec3& v) {
    return {v.x, v.y, v.z};
}

IPLCoordinateSpace3 WorldAxesAt(const glm::vec3& origin) {
    return {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, -1.0f}, ToIpl(origin)};
}

bool Finite(std::span<const float> samples) {
    // Any NaN or infinity survives the sum; finite audio cannot overflow it.
    float sum = 0.0f;
    for (const float sample : samples)
        sum += sample * 0.0f;
    return sum == 0.0f;
}

struct TraceScene {
    const AcousticGrid* grid = nullptr;
    std::array<IPLMaterial, AcousticGrid::kMaterials> materials{};
};

void IPLCALL ClosestHit(const IPLRay* ray, float nearest, float farthest, IPLHit* hit, void* user) {
    auto& scene = *static_cast<TraceScene*>(user);
    hit->distance = std::numeric_limits<float>::infinity();
    hit->triangleIndex = hit->objectIndex = hit->materialIndex = -1;
    hit->material = nullptr;
    if (!(farthest > nearest))
        return;
    const glm::vec3 direction(ray->direction.x, ray->direction.y, ray->direction.z);
    const glm::vec3 origin(ray->origin.x, ray->origin.y, ray->origin.z);
    const auto found =
        scene.grid->Raycast(origin + nearest * direction, direction, farthest - nearest);
    if (!found)
        return;
    const auto material = std::min<std::size_t>(found->material, scene.materials.size() - 1);
    hit->distance = nearest + found->distance;
    hit->normal = ToIpl(found->normal);
    hit->materialIndex = static_cast<IPLint32>(material);
    hit->material = &scene.materials[material];
}

void IPLCALL
AnyHit(const IPLRay* ray, float nearest, float farthest, IPLuint8* occluded, void* user) {
    if (!(farthest > nearest)) {
        *occluded = 1;
        return;
    }
    IPLHit hit{};
    ClosestHit(ray, nearest, farthest, &hit, user);
    *occluded = std::isfinite(hit.distance) ? 1 : 0;
}

} // namespace

struct SteamAudioBackend::State {
    IPLContext context = nullptr;
    IPLHRTF voice_hrtf = nullptr;
    IPLScene scene = nullptr;
    IPLSimulator simulator = nullptr;
    IPLSource source = nullptr;
    IPLReflectionEffect reflection = nullptr;
    IPLAmbisonicsDecodeEffect binaural_decode = nullptr;
    IPLAmbisonicsDecodeEffect speaker_decode = nullptr;
    std::array<IPLBinauralEffect, kMaxRenderedVoices> voices{};
    TraceScene trace{};
    SteamAudioConfig config{};
    int channels = 0;
    int ir_size = 0;
    float hrtf_gain = 1.0f;
    std::vector<float> field; // Ambisonic block, one channel after another.
    std::array<float*, 16> field_channels{};
    std::array<float, kMixBlockFrames> decoded_left{};
    std::array<float, kMixBlockFrames> decoded_right{};
    bool last_headphones = true;
    // Written once by the worker. Steam Audio swaps newer responses in behind it.
    std::atomic<IPLReflectionEffectIR> response{nullptr};

    ~State() {
        for (IPLBinauralEffect& voice : voices)
            iplBinauralEffectRelease(&voice);
        iplAmbisonicsDecodeEffectRelease(&speaker_decode);
        iplAmbisonicsDecodeEffectRelease(&binaural_decode);
        iplReflectionEffectRelease(&reflection);
        if (source && simulator)
            iplSourceRemove(source, simulator);
        iplSourceRelease(&source);
        iplSimulatorRelease(&simulator);
        iplSceneRelease(&scene);
        iplHRTFRelease(&voice_hrtf);
        iplContextRelease(&context);
    }

    bool Create(const SteamAudioConfig& wanted);
    float FrontLevel();
};

bool SteamAudioBackend::State::Create(const SteamAudioConfig& wanted) {
    config = wanted;
    config.order = std::clamp(config.order, 1, 3);
    channels = (config.order + 1) * (config.order + 1);
    ir_size = static_cast<int>(config.duration_s * static_cast<float>(kMixSampleRate));

    // Read the file here: Steam Audio takes a narrow path, which loses non-ASCII
    // Windows user names.
    std::ifstream file(config.hrtf, std::ios::binary | std::ios::ate);
    const std::streamoff size = file ? static_cast<std::streamoff>(file.tellg()) : 0;
    if (size <= 0 || static_cast<std::size_t>(size) > kMaxSofaBytes)
        return false;
    std::vector<char> sofa(static_cast<std::size_t>(size));
    if (!file.seekg(0) || !file.read(sofa.data(), size))
        return false;

    IPLContextSettings context_settings{};
    context_settings.version = STEAMAUDIO_VERSION;
    // An upper limit. Steam Audio steps down on older processors.
    context_settings.simdLevel = IPL_SIMDLEVEL_AVX2;
    if (iplContextCreate(&context_settings, &context) != IPL_STATUS_SUCCESS)
        return false;

    IPLAudioSettings audio{static_cast<IPLint32>(kMixSampleRate), kFrames};
    IPLHRTFSettings hrtf_settings{};
    hrtf_settings.type = IPL_HRTFTYPE_SOFA;
    hrtf_settings.sofaData = reinterpret_cast<const IPLuint8*>(sofa.data());
    hrtf_settings.sofaDataSize = static_cast<int>(size);
    hrtf_settings.volume = 1.0f;
    hrtf_settings.normType = IPL_HRTFNORMTYPE_NONE;
    if (iplHRTFCreate(context, &audio, &hrtf_settings, &voice_hrtf) != IPL_STATUS_SUCCESS)
        return false;

    IPLBinauralEffectSettings binaural{voice_hrtf};
    for (IPLBinauralEffect& voice : voices)
        if (iplBinauralEffectCreate(context, &audio, &binaural, &voice) != IPL_STATUS_SUCCESS)
            return false;

    IPLSceneSettings scene_settings{};
    scene_settings.type = IPL_SCENETYPE_CUSTOM;
    scene_settings.closestHitCallback = ClosestHit;
    scene_settings.anyHitCallback = AnyHit;
    scene_settings.userData = &trace;
    if (iplSceneCreate(context, &scene_settings, &scene) != IPL_STATUS_SUCCESS)
        return false;
    iplSceneCommit(scene);

    IPLSimulationSettings simulation{};
    simulation.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
    simulation.sceneType = IPL_SCENETYPE_CUSTOM;
    simulation.reflectionType = IPL_REFLECTIONEFFECTTYPE_CONVOLUTION;
    simulation.maxNumOcclusionSamples = 1;
    simulation.maxNumRays = config.rays;
    simulation.numDiffuseSamples = config.diffuse_samples;
    simulation.maxDuration = config.duration_s;
    simulation.maxOrder = config.order;
    simulation.maxNumSources = 1;
    simulation.numThreads = 1;
    simulation.rayBatchSize = 1;
    simulation.numVisSamples = 1;
    simulation.samplingRate = audio.samplingRate;
    simulation.frameSize = kFrames;
    if (iplSimulatorCreate(context, &simulation, &simulator) != IPL_STATUS_SUCCESS)
        return false;
    iplSimulatorSetScene(simulator, scene);
    IPLSourceSettings source_settings{IPL_SIMULATIONFLAGS_REFLECTIONS};
    if (iplSourceCreate(simulator, &source_settings, &source) != IPL_STATUS_SUCCESS)
        return false;
    iplSourceAdd(source, simulator);
    iplSimulatorCommit(simulator);

    IPLReflectionEffectSettings reflections{
        IPL_REFLECTIONEFFECTTYPE_CONVOLUTION, ir_size, channels};
    if (iplReflectionEffectCreate(context, &audio, &reflections, &reflection) != IPL_STATUS_SUCCESS)
        return false;
    IPLAmbisonicsDecodeEffectSettings decode{};
    decode.speakerLayout.type = IPL_SPEAKERLAYOUTTYPE_STEREO;
    decode.hrtf = voice_hrtf;
    decode.maxOrder = config.order;
    if (iplAmbisonicsDecodeEffectCreate(context, &audio, &decode, &binaural_decode) !=
        IPL_STATUS_SUCCESS)
        return false;
    if (iplAmbisonicsDecodeEffectCreate(context, &audio, &decode, &speaker_decode) !=
        IPL_STATUS_SUCCESS)
        return false;

    field.assign(static_cast<std::size_t>(channels) * kMixBlockFrames, 0.0f);
    for (int channel = 0; channel < channels; ++channel)
        field_channels[static_cast<std::size_t>(channel)] =
            field.data() + static_cast<std::size_t>(channel) * kMixBlockFrames;

    const float level = FrontLevel();
    if (!(level > 1e-4f) || !std::isfinite(level))
        return false;
    // A sound straight ahead is as loud through the filters as through the panner.
    hrtf_gain = 1.0f / level;
    return true;
}

// Root of the energy both ears receive from a unit impulse ahead.
float SteamAudioBackend::State::FrontLevel() {
    std::array<float, kMixBlockFrames> in{};
    std::array<float, kMixBlockFrames> left{};
    std::array<float, kMixBlockFrames> right{};
    in[0] = 1.0f;
    float* in_channel = in.data();
    std::array<float*, 2> out_channels{left.data(), right.data()};
    IPLAudioBuffer in_buffer{1, kFrames, &in_channel};
    IPLAudioBuffer out_buffer{2, kFrames, out_channels.data()};
    IPLBinauralEffectParams params{};
    params.direction = {0.0f, 0.0f, -1.0f};
    params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
    params.spatialBlend = 1.0f;
    params.hrtf = voice_hrtf;
    float energy = 0.0f;
    // The filter fades in over the first block, so measure the settled second one.
    iplBinauralEffectApply(voices[0], &params, &in_buffer, &out_buffer);
    iplBinauralEffectApply(voices[0], &params, &in_buffer, &out_buffer);
    for (std::size_t i = 0; i < kMixBlockFrames; ++i)
        energy += left[i] * left[i] + right[i] * right[i];
    iplBinauralEffectReset(voices[0]);
    return std::sqrt(energy);
}

SteamAudioBackend::SteamAudioBackend(std::unique_ptr<State> state)
    : state_(std::move(state)) {}
SteamAudioBackend::~SteamAudioBackend() = default;

bool SteamAudioBackend::Available() {
    return true;
}

std::unique_ptr<SteamAudioBackend> SteamAudioBackend::Create(const SteamAudioConfig& config) {
    auto state = std::make_unique<State>();
    if (!state->Create(config))
        return nullptr;
    return std::unique_ptr<SteamAudioBackend>(new SteamAudioBackend(std::move(state)));
}

void SteamAudioBackend::ResetVoice(std::size_t slot) noexcept {
    if (slot < kMaxRenderedVoices)
        iplBinauralEffectReset(state_->voices[slot]);
}

void SteamAudioBackend::RenderVoice(std::size_t slot,
                                    const glm::vec3& direction,
                                    float spatial,
                                    MonoBlock in,
                                    StereoMix out) noexcept {
    auto* in_channel = const_cast<float*>(in.data());
    std::array<float*, 2> out_channels{out.left.data(), out.right.data()};
    IPLAudioBuffer in_buffer{1, kFrames, &in_channel};
    IPLAudioBuffer out_buffer{2, kFrames, out_channels.data()};
    IPLBinauralEffectParams params{};
    params.direction = ToIpl(direction);
    params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
    params.spatialBlend = spatial;
    params.hrtf = state_->voice_hrtf;
    iplBinauralEffectApply(state_->voices[slot], &params, &in_buffer, &out_buffer);
    if (!Finite(out.left) || !Finite(out.right)) {
        std::ranges::fill(out.left, 0.0f);
        std::ranges::fill(out.right, 0.0f);
        iplBinauralEffectReset(state_->voices[slot]);
        return;
    }
    for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
        out.left[i] *= state_->hrtf_gain;
        out.right[i] *= state_->hrtf_gain;
    }
}

bool SteamAudioBackend::RenderVoiceTail(std::size_t slot, StereoMix out) noexcept {
    if (iplBinauralEffectGetTailSize(state_->voices[slot]) <= 0)
        return false;
    std::array<float*, 2> out_channels{out.left.data(), out.right.data()};
    IPLAudioBuffer out_buffer{2, kFrames, out_channels.data()};
    iplBinauralEffectGetTail(state_->voices[slot], &out_buffer);
    if (!Finite(out.left) || !Finite(out.right))
        return false;
    for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
        out.left[i] *= state_->hrtf_gain;
        out.right[i] *= state_->hrtf_gain;
    }
    return true;
}

void SteamAudioBackend::RenderReverb(const ListenerPose& listener,
                                     bool headphones,
                                     MonoBlock in,
                                     StereoMix out) noexcept {
    State& state = *state_;
    std::ranges::fill(out.left, 0.0f);
    std::ranges::fill(out.right, 0.0f);
    const IPLReflectionEffectIR response = state.response.load(std::memory_order_acquire);
    if (!response)
        return;

    auto* in_channel = const_cast<float*>(in.data());
    IPLAudioBuffer in_buffer{1, kFrames, &in_channel};
    IPLAudioBuffer field{state.channels, kFrames, state.field_channels.data()};
    IPLReflectionEffectParams params{};
    params.type = IPL_REFLECTIONEFFECTTYPE_CONVOLUTION;
    params.ir = response;
    params.numChannels = state.channels;
    params.irSize = state.ir_size;
    iplReflectionEffectApply(state.reflection, &params, &in_buffer, &field, nullptr);
    if (!Finite(state.field)) {
        // Steam Audio #570. Drop the damaged history; the next blocks start clean.
        iplReflectionEffectReset(state.reflection);
        return;
    }

    const glm::vec3 right = glm::normalize(glm::cross(listener.forward, listener.up));
    const glm::vec3 up = glm::cross(right, listener.forward);
    IPLAmbisonicsDecodeEffectParams decode{};
    decode.order = state.config.order;
    decode.hrtf = state.voice_hrtf;
    decode.orientation = {ToIpl(right), ToIpl(up), ToIpl(listener.forward), {0.0f, 0.0f, 0.0f}};
    const auto render = [&](bool ears, float* left, float* right_ear) {
        std::array<float*, 2> channels{left, right_ear};
        IPLAudioBuffer out_buffer{2, kFrames, channels.data()};
        decode.binaural = ears ? IPL_TRUE : IPL_FALSE;
        iplAmbisonicsDecodeEffectApply(
            ears ? state.binaural_decode : state.speaker_decode, &decode, &field, &out_buffer);
        if (ears)
            for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
                left[i] *= state.hrtf_gain;
                right_ear[i] *= state.hrtf_gain;
            }
    };
    render(headphones, out.left.data(), out.right.data());
    if (headphones != state.last_headphones) {
        render(!headphones, state.decoded_left.data(), state.decoded_right.data());
        for (std::size_t i = 0; i < kMixBlockFrames; ++i) {
            const float t = static_cast<float>(i + 1) / static_cast<float>(kMixBlockFrames);
            out.left[i] = std::lerp(state.decoded_left[i], out.left[i], t);
            out.right[i] = std::lerp(state.decoded_right[i], out.right[i], t);
        }
        state.last_headphones = headphones;
    }
    if (!Finite(out.left) || !Finite(out.right)) {
        std::ranges::fill(out.left, 0.0f);
        std::ranges::fill(out.right, 0.0f);
        iplAmbisonicsDecodeEffectReset(state.binaural_decode);
        iplAmbisonicsDecodeEffectReset(state.speaker_decode);
    }
}

void SteamAudioBackend::Trace(const AcousticGrid& grid,
                              const AcousticSurfaces& surfaces,
                              const glm::vec3& listener) {
    State& state = *state_;
    // Trace from open air: a head pushed into a wall would hear nothing.
    glm::vec3 origin = listener;
    if (const auto cell = grid.OpenCellNear(listener);
        cell && grid.At(grid.LocalCell(listener)) != 0)
        origin = glm::vec3(grid.origin + *cell) + 0.5f;

    // A decay longer than the response would end with an audible cut. Where the
    // space would ring longer, absorb more, so 45 dB are gone by the end.
    const float longest = state.config.duration_s * 60.0f / 45.0f;
    const AcousticEnclosure room = MeasureEnclosure(grid, surfaces, origin);
    state.trace.grid = &grid;
    for (std::size_t id = 0; id < surfaces.size(); ++id) {
        IPLMaterial& material = state.trace.materials[id];
        for (std::size_t band = 0; band < 3; ++band)
            material.absorption[band] =
                1.0f - std::pow(1.0f - std::clamp(surfaces[id].absorption[band], 0.005f, 0.99f),
                                std::max(room.rt60[band] / longest, 1.0f));
        std::ranges::copy(surfaces[id].transmission, material.transmission);
        material.scattering = surfaces[id].scattering;
    }

    IPLSimulationInputs inputs{};
    inputs.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
    inputs.source = WorldAxesAt(origin);
    std::ranges::fill(inputs.reverbScale, 1.0f);
    iplSourceSetInputs(state.source, IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs);
    IPLSimulationSharedInputs shared{};
    shared.listener = WorldAxesAt(origin);
    shared.numRays = state.config.rays;
    shared.numBounces = state.config.bounces;
    shared.duration = state.config.duration_s;
    shared.order = state.config.order;
    shared.irradianceMinDistance = 1.0f;
    iplSimulatorSetSharedInputs(state.simulator, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared);
    iplSimulatorRunReflections(state.simulator);
    state.trace.grid = nullptr;

    if (!state.response.load(std::memory_order_relaxed)) {
        IPLSimulationOutputs outputs{};
        iplSourceGetOutputs(state.source, IPL_SIMULATIONFLAGS_REFLECTIONS, &outputs);
        state.response.store(outputs.reflections.ir, std::memory_order_release);
    }
}

} // namespace Luminumbra::Client::Audio

#else

namespace Luminumbra::Client::Audio {

struct SteamAudioBackend::State {};
SteamAudioBackend::SteamAudioBackend(std::unique_ptr<State> state)
    : state_(std::move(state)) {}
SteamAudioBackend::~SteamAudioBackend() = default;
bool SteamAudioBackend::Available() {
    return false;
}
std::unique_ptr<SteamAudioBackend> SteamAudioBackend::Create(const SteamAudioConfig&) {
    return nullptr;
}
void SteamAudioBackend::ResetVoice(std::size_t) noexcept {}
void SteamAudioBackend::RenderVoice(
    std::size_t, const glm::vec3&, float, MonoBlock, StereoMix) noexcept {}
bool SteamAudioBackend::RenderVoiceTail(std::size_t, StereoMix) noexcept {
    return false;
}
void SteamAudioBackend::RenderReverb(const ListenerPose&, bool, MonoBlock, StereoMix) noexcept {}
void SteamAudioBackend::Trace(const AcousticGrid&, const AcousticSurfaces&, const glm::vec3&) {}

} // namespace Luminumbra::Client::Audio

#endif
