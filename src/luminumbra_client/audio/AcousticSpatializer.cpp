#include "AcousticSpatializer.h"

#include "DiffuseReverb.h"
#include "ReverbWidth.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <numbers>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Client::Audio {
namespace {

constexpr std::size_t kFrames = kMixBlockFrames;
// The response is traced from the ear, so on open ground the nearest bounces come back as
// if every sound stood there: a loud, hollow echo. Closed spaces keep the full level.
constexpr float kOpenReverbGain = 0.25f;
constexpr float kOpenSpace = 0.3f; // Openness; level ground hides half of all directions.
// Share of the way to a new reverb level taken in one block: walking into a cave, the echo
// grows over a second or two and not at one step.
constexpr float kReverbGainStep = 0.01f;
// A path that opens or closes between two solves is not heard as a switch.
constexpr float kPathGlideS = 0.15f;
constexpr float kBlockSeconds = static_cast<float>(kFrames) / static_cast<float>(kMixSampleRate);

// Share of the way to the target covered in one block.
float Approach(float seconds) {
    return 1.0f - std::exp(-kBlockSeconds / seconds);
}

float LowPassCoefficient(float hz) {
    if (hz >= kOpenLowPassHz)
        return 1.0f; // Passes the input through untouched.
    return 1.0f -
           std::exp(-2.0f * std::numbers::pi_v<float> * hz / static_cast<float>(kMixSampleRate));
}

// Lowers a path's cutoff for the air along it: 33 dB per km at 4 kHz, the ISO 9613-1
// value for mild, humid weather, on the same two equal filters.
float CutoffThroughAir(float hz, float metres) {
    const float loss = std::pow(10.0f, 0.033f * std::min(metres, 2'000.0f) / 20.0f) - 1.0f;
    const float path = hz < kOpenLowPassHz ? 4'000.0f / hz : 0.0f;
    const float total = path * path + loss;
    return total > 0.04f ? 4'000.0f / std::sqrt(total) : kOpenLowPassHz;
}

bool IsFinite(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// One writer, one reader. Neither waits and the reader always sees a whole value.
template<typename T>
class LatestValue {
public:
    T& back() {
        return values_[back_];
    }
    void Publish() {
        back_ =
            middle_.exchange(static_cast<std::uint8_t>(back_ | kFresh), std::memory_order_acq_rel) &
            kIndex;
    }
    const T& Read() noexcept {
        if (middle_.load(std::memory_order_relaxed) & kFresh)
            front_ = middle_.exchange(front_, std::memory_order_acq_rel) & kIndex;
        return values_[front_];
    }

private:
    static constexpr std::uint8_t kFresh = 4;
    static constexpr std::uint8_t kIndex = 3;
    std::array<T, 3> values_{};
    std::uint8_t back_ = 0;
    std::uint8_t front_ = 1;
    std::atomic<std::uint8_t> middle_{2};
    static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
};

// Runs `work` on its own thread with the newest request; older unread ones are dropped.
template<typename Request>
class LatestWorker {
public:
    template<typename Work>
    void Start(Work work) {
        thread_ = std::jthread([this, work = std::move(work)](const std::stop_token& stop) {
            while (true) {
                Request request;
                {
                    std::unique_lock lock(mutex_);
                    if (!wake_.wait(lock, stop, [this] { return pending_.has_value(); }))
                        return;
                    request = std::move(*pending_);
                    pending_.reset();
                }
                const float pause = work(request);
                if (pause > 0.0f) {
                    std::unique_lock lock(mutex_);
                    wake_.wait_for(
                        lock, stop, std::chrono::duration<float>(pause), [] { return false; });
                }
            }
        });
    }
    void Post(Request request) {
        {
            const std::lock_guard lock(mutex_);
            pending_ = std::move(request);
        }
        wake_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::optional<Request> pending_;
    std::jthread thread_; // Last member: joined before the rest goes away.
};

struct SolvedPath {
    std::uint64_t sound = 0;
    glm::vec3 position{0.0f}; // Where the source was when this was solved.
    AcousticPath path;
};
struct PathTable {
    std::size_t count = 0;
    std::array<SolvedPath, AcousticPathSolver::kMaxSources> paths{}; // Sorted by sound.
};

struct PathRequest {
    std::shared_ptr<const AcousticGrid> grid;
    glm::vec3 listener{0.0f};
    std::vector<SpatialSceneSource> sources;
};
struct TraceRequest {
    std::shared_ptr<const AcousticGrid> grid;
    glm::vec3 listener{0.0f};
};

struct Pan {
    float left = 0.0f;
    float right = 0.0f;
};

struct Voice {
    bool started = false;  // Has history, so parameters glide instead of jumping.
    bool rendered = false; // In this block.
    bool ringing = false;  // The head filter still holds sound.
    float gain = 1.0f;
    float send = 0.0f;
    float low_pass = 1.0f;
    float memory[2]{};
    glm::vec3 detour{0.0f}; // From the source to where it seems to be.
    Pan pan{};
};

} // namespace

struct AcousticSpatializer::Impl {
    std::unique_ptr<IAcousticTerrain> terrain;
    AcousticSurfaces surfaces{};
    AcousticSpatializerConfig config{};
    std::unique_ptr<SteamAudioBackend> steam;
    std::unique_ptr<DiffuseReverb> simple;
    ReverbWidth width; // Audio thread.

    // Control thread.
    AcousticGridBuilder builder;
    std::shared_ptr<const AcousticGrid> grid = std::make_shared<AcousticGrid>();
    std::uint64_t traced_revision = 0;
    glm::vec3 traced_at{0.0f};
    bool traced = false;

    // Path worker.
    AcousticPathSolver solver;
    std::array<AcousticPath, AcousticPathSolver::kMaxSources> solved{};
    std::atomic<std::uint64_t> solves{0};
    std::atomic<std::uint64_t> traces{0};
    std::atomic<float> space_gain{-1.0f}; // Below zero until a space has been traced.
    LatestValue<PathTable> table;

    // Audio thread.
    const PathTable* current = nullptr;
    float reverb_level = 1.0f;
    bool in_space = false; // The first traced space is taken at once, later ones by steps.
    ListenerPose listener{};
    glm::vec3 right{1.0f, 0.0f, 0.0f};
    bool headphones = true;
    bool was_headphones = true;
    bool any_block = false;
    std::array<Voice, kMaxRenderedVoices> voices{};
    std::array<float, kFrames> dry{};
    std::array<float, kFrames> send{};
    std::array<float, kFrames> left{};
    std::array<float, kFrames> right_ear{};
    std::array<float, 2 * kFrames> interleaved{};
    std::size_t quiet_blocks = 0;
    std::size_t tail_blocks = 0;

    // Workers stop before anything they use is destroyed.
    LatestWorker<PathRequest> path_worker;
    LatestWorker<TraceRequest> trace_worker;

    void SolvePaths(const PathRequest& request);
    void TraceSpace(const TraceRequest& request);
    [[nodiscard]] const AcousticPath* Find(const SpatialVoice& voice,
                                           glm::vec3& detour) const noexcept;
    [[nodiscard]] Pan PanFor(const glm::vec3& offset, float reach) const noexcept;
    void Mix(StereoMix mix, float from, float to) const noexcept;
};

void AcousticSpatializer::Impl::SolvePaths(const PathRequest& request) {
    std::array<AcousticPathSource, AcousticPathSolver::kMaxSources> sources{};
    const std::size_t wanted = std::min(request.sources.size(), sources.size());
    for (std::size_t i = 0; i < wanted; ++i)
        sources[i] = {request.sources[i].position, request.sources[i].radius_m};
    const std::size_t count = solver.Solve(
        *request.grid, surfaces, request.listener, std::span(sources).first(wanted), solved);
    PathTable& out = table.back();
    out.count = count;
    for (std::size_t i = 0; i < count; ++i)
        out.paths[i] = {request.sources[i].sound, request.sources[i].position, solved[i]};
    std::sort(out.paths.begin(),
              out.paths.begin() + static_cast<std::ptrdiff_t>(count),
              [](const SolvedPath& a, const SolvedPath& b) { return a.sound < b.sound; });
    table.Publish();
    solves.fetch_add(1, std::memory_order_relaxed);
}

void AcousticSpatializer::Impl::TraceSpace(const TraceRequest& request) {
    if (steam) {
        steam->Trace(*request.grid, surfaces, request.listener);
        const float openness = MeasureEnclosure(*request.grid, surfaces, request.listener).openness;
        space_gain.store(std::lerp(1.0f, kOpenReverbGain, std::min(openness / kOpenSpace, 1.0f)),
                         std::memory_order_relaxed);
    } else if (simple) {
        const AcousticEnclosure room = MeasureEnclosure(*request.grid, surfaces, request.listener);
        DiffuseReverbParams params;
        params.dry = 0.0f;
        if (room.mean_free_path > 0.0f) {
            for (std::size_t band = 0; band < 3; ++band)
                params.rt60[band] = std::clamp(room.rt60[band], 0.1f, 3.3f);
            // Diffuse-field level for a round space of this size. Openings already
            // count as absorption in rt60.
            const float loss = std::max(0.0403f * room.mean_free_path / params.rt60[1], 0.01f);
            const float surface = 7.07f * room.mean_free_path * room.mean_free_path;
            params.wet = std::min(
                std::sqrt(16.0f * std::numbers::pi_v<float> * std::exp(-loss) / (surface * loss)),
                1.0f);
            params.size = std::clamp(room.mean_free_path / 20.0f, 0.0f, 1.0f);
        }
        simple->set_parameters(params);
    }
    traces.fetch_add(1, std::memory_order_relaxed);
}

const AcousticPath* AcousticSpatializer::Impl::Find(const SpatialVoice& voice,
                                                    glm::vec3& detour) const noexcept {
    detour = glm::vec3(0.0f);
    if (!current)
        return nullptr;
    const auto* const begin = current->paths.data();
    const auto* const end = begin + current->count;
    const auto* const found =
        std::lower_bound(begin, end, voice.sound, [](const SolvedPath& path, std::uint64_t sound) {
            return path.sound < sound;
        });
    if (found == end || found->sound != voice.sound)
        return nullptr;
    // Kept relative to the source, so a source that moves on is followed at once.
    detour = found->path.apparent - found->position;
    return &found->path;
}

Pan AcousticSpatializer::Impl::PanFor(const glm::vec3& offset, float reach) const noexcept {
    const float side = std::clamp(glm::dot(offset, right) / reach, -1.0f, 1.0f);
    const float angle = (side + 1.0f) * std::numbers::pi_v<float> / 4.0f;
    return {std::cos(angle), std::sin(angle)};
}

void AcousticSpatializer::Impl::Mix(StereoMix mix, float from, float to) const noexcept {
    for (std::size_t i = 0; i < kFrames; ++i) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(kFrames);
        const float gain = from + (to - from) * t;
        mix.left[i] += left[i] * gain;
        mix.right[i] += right_ear[i] * gain;
    }
}

AcousticSpatializer::AcousticSpatializer(std::unique_ptr<IAcousticTerrain> terrain,
                                         const AcousticSurfaces& surfaces,
                                         AcousticSpatializerConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->terrain = std::move(terrain);
    impl_->surfaces = surfaces;
    impl_->config = std::move(config);
}

AcousticSpatializer::~AcousticSpatializer() = default;

bool AcousticSpatializer::Prepare() {
    Impl& impl = *impl_;
    if (impl.steam || impl.simple)
        return true; // The mixer may prepare again after a device change.
    if (impl.config.use_steam_audio)
        impl.steam = SteamAudioBackend::Create(impl.config.steam);
    float tail_s = impl.config.steam.duration_s;
    if (!impl.steam) {
        impl.simple =
            std::make_unique<DiffuseReverb>(kMixSampleRate, DiffuseReverbParams{.dry = 0.0f});
        tail_s = 5.0f;
    }
    impl.tail_blocks = static_cast<std::size_t>(tail_s / kBlockSeconds) + 4;
    impl.quiet_blocks = impl.tail_blocks;
    if (impl.config.threaded) {
        impl.path_worker.Start([&impl](const PathRequest& request) {
            impl.SolvePaths(request);
            return 0.0f;
        });
        impl.trace_worker.Start([&impl](const TraceRequest& request) {
            impl.TraceSpace(request);
            return impl.config.min_retrace_s;
        });
    }
    return true;
}

bool AcousticSpatializer::head_filters() const {
    return impl_->steam != nullptr;
}

AcousticSpatializer::Stats AcousticSpatializer::stats() const {
    return {impl_->solves.load(std::memory_order_relaxed),
            impl_->traces.load(std::memory_order_relaxed),
            impl_->builder.last_fills()};
}

void AcousticSpatializer::UpdateScene(const ListenerPose& listener,
                                      std::span<const SpatialSceneSource> sources) {
    Impl& impl = *impl_;
    if (!IsFinite(listener.position) || (!impl.steam && !impl.simple))
        return;
    if (impl.terrain)
        if (auto next = impl.builder.Update(listener.position, *impl.terrain))
            impl.grid = std::move(next);

    PathRequest paths{impl.grid, listener.position, {}};
    const auto heard = sources.first(std::min(sources.size(), AcousticPathSolver::kMaxSources));
    paths.sources.assign(heard.begin(), heard.end());
    if (impl.config.threaded)
        impl.path_worker.Post(std::move(paths));
    else
        impl.SolvePaths(paths);

    const bool moved = glm::length(listener.position - impl.traced_at) > impl.config.retrace_m;
    if (impl.traced && !moved && impl.traced_revision == impl.grid->revision)
        return;
    impl.traced = true;
    impl.traced_at = listener.position;
    impl.traced_revision = impl.grid->revision;
    TraceRequest trace{impl.grid, listener.position};
    if (impl.config.threaded)
        impl.trace_worker.Post(std::move(trace));
    else
        impl.TraceSpace(trace);
}

void AcousticSpatializer::BeginBlock(const SpatialBlock& block) noexcept {
    Impl& impl = *impl_;
    impl.current = &impl.table.Read();
    // A broken pose keeps the last good one: a NaN here would silence the filters.
    const glm::vec3 right = glm::cross(block.listener.forward, block.listener.up);
    const float side = glm::length(right);
    const float ahead = glm::length(block.listener.forward);
    if (IsFinite(block.listener.position) && std::isfinite(side) && side > 1e-4f &&
        std::isfinite(ahead)) {
        impl.listener.position = block.listener.position;
        impl.listener.forward = block.listener.forward / ahead;
        impl.right = right / side;
        impl.listener.up = glm::cross(impl.right, impl.listener.forward);
    }
    impl.was_headphones = impl.any_block ? impl.headphones : block.headphones;
    impl.headphones = block.headphones;
    impl.any_block = true;
    for (Voice& voice : impl.voices)
        voice.rendered = false;
    impl.send.fill(0.0f);
}

void AcousticSpatializer::StartVoice(std::size_t slot) noexcept {
    if (slot >= kMaxRenderedVoices)
        return;
    impl_->voices[slot] = {};
    if (impl_->steam)
        impl_->steam->ResetVoice(slot);
}

void AcousticSpatializer::RenderVoice(const SpatialVoice& voice,
                                      MonoBlock samples,
                                      StereoMix mix) noexcept {
    Impl& impl = *impl_;
    if (voice.slot >= kMaxRenderedVoices || !IsFinite(voice.position))
        return;
    Voice& state = impl.voices[voice.slot];

    glm::vec3 detour;
    const AcousticPath* const path = impl.Find(voice, detour);
    const float gain = path ? path->gain : 1.0f;
    const float send =
        (path ? path->reverb_send : 1.0f) *
        (std::isfinite(voice.reverb_send) ? std::max(voice.reverb_send, 0.0f) : 0.0f);
    const float route =
        std::max(path ? path->path_m : 0.0f, glm::length(voice.position - impl.listener.position));
    const float low_pass =
        LowPassCoefficient(CutoffThroughAir(path ? path->low_pass_hz : kOpenLowPassHz, route));
    const float glide = state.started ? Approach(kPathGlideS) : 1.0f;
    const Voice before = state;
    state.gain += (gain - state.gain) * glide;
    state.send += (send - state.send) * glide;
    state.low_pass += (low_pass - state.low_pass) * glide;
    state.detour += (detour - state.detour) * glide;
    const Voice& from = before.started ? before : state;

    // Muffling, then the direct sound and what the room gets of it.
    std::array<float, 2> memory{before.memory[0], before.memory[1]};
    std::array<float, kFrames> room;
    for (std::size_t i = 0; i < kFrames; ++i) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(kFrames);
        const float a = std::lerp(from.low_pass, state.low_pass, t);
        const float sample = std::isfinite(samples[i]) ? samples[i] : 0.0f;
        memory[0] += (sample - memory[0]) * a;
        memory[1] += (memory[0] - memory[1]) * a;
        impl.dry[i] = memory[1] * std::lerp(from.gain, state.gain, t);
        room[i] = memory[1] * std::lerp(from.send, state.send, t);
    }
    for (std::size_t i = 0; i < kFrames; ++i)
        impl.send[i] += room[i];
    // Denormals would make a silent voice slow.
    state.memory[0] = std::abs(memory[0]) < 1e-20f ? 0.0f : memory[0];
    state.memory[1] = std::abs(memory[1]) < 1e-20f ? 0.0f : memory[1];

    const glm::vec3 offset = voice.position + state.detour - impl.listener.position;
    const float distance = glm::length(offset);
    // Inside the emitter, or closer than half a metre, a sound has no clear side.
    const float reach = std::max(distance, std::max(voice.radius_m, 0.5f));
    const Pan pan = impl.PanFor(offset, reach);
    const Pan pan_from = before.started ? before.pan : pan;
    state.pan = pan;

    const bool ears = impl.steam && impl.headphones;
    const bool ears_before = impl.steam && impl.was_headphones;
    const bool switching = before.started && ears != ears_before;
    if (ears || switching) {
        const glm::vec3 direction = distance > 1e-4f
                                        ? glm::vec3(glm::dot(offset, impl.right),
                                                    glm::dot(offset, impl.listener.up),
                                                    -glm::dot(offset, impl.listener.forward)) /
                                              distance
                                        : glm::vec3(0.0f, 0.0f, -1.0f);
        if (ears && switching)
            impl.steam->ResetVoice(voice.slot);
        impl.steam->RenderVoice(
            voice.slot, direction, distance / reach, impl.dry, {impl.left, impl.right_ear});
        impl.Mix(mix, ears_before || !switching ? 1.0f : 0.0f, ears ? 1.0f : 0.0f);
    }
    if (!ears || switching) {
        for (std::size_t i = 0; i < kFrames; ++i) {
            const float t = static_cast<float>(i + 1) / static_cast<float>(kFrames);
            impl.left[i] = impl.dry[i] * std::lerp(pan_from.left, pan.left, t);
            impl.right_ear[i] = impl.dry[i] * std::lerp(pan_from.right, pan.right, t);
        }
        impl.Mix(mix, ears && switching ? 1.0f : (switching ? 0.0f : 1.0f), ears ? 0.0f : 1.0f);
    }
    state.started = true;
    state.rendered = true;
    state.ringing = ears;
}

void AcousticSpatializer::EndBlock(StereoMix mix) noexcept {
    Impl& impl = *impl_;
    for (std::size_t slot = 0; slot < kMaxRenderedVoices; ++slot) {
        Voice& voice = impl.voices[slot];
        if (voice.rendered || !voice.ringing)
            continue;
        voice.ringing = impl.steam->RenderVoiceTail(slot, {impl.left, impl.right_ear});
        if (voice.ringing)
            impl.Mix(mix, 1.0f, 1.0f);
    }

    const float space = impl.space_gain.load(std::memory_order_relaxed);
    if (space >= 0.0f && !std::exchange(impl.in_space, true))
        impl.reverb_level = space;
    const float from = impl.reverb_level;
    impl.reverb_level += ((space >= 0.0f ? space : 1.0f) - from) * kReverbGainStep;
    float peak = 0.0f;
    for (const float sample : impl.send)
        peak = std::max(peak, std::abs(sample));
    impl.quiet_blocks = peak > 1e-7f ? 0 : impl.quiet_blocks + 1;
    if (impl.quiet_blocks >= impl.tail_blocks) {
        impl.quiet_blocks = impl.tail_blocks; // The last tail has rung out.
        return;
    }
    if (impl.steam) {
        impl.steam->RenderReverb(
            impl.listener, impl.headphones, impl.send, {impl.left, impl.right_ear});
        impl.width.Process(impl.left, impl.right_ear);
    } else {
        for (std::size_t i = 0; i < kFrames; ++i)
            impl.interleaved[2 * i] = impl.interleaved[2 * i + 1] = impl.send[i];
        impl.simple->process(impl.interleaved);
        for (std::size_t i = 0; i < kFrames; ++i) {
            impl.left[i] = impl.interleaved[2 * i];
            impl.right_ear[i] = impl.interleaved[2 * i + 1];
        }
    }
    impl.Mix(mix, from * impl.config.reverb_gain, impl.reverb_level * impl.config.reverb_gain);
}

} // namespace Luminumbra::Client::Audio
