// Offline renders of AcousticSpatializer. Built twice: with Steam Audio, and
// without it to prove the fallback.

#include "AcousticSpatializer.h"
#include "acoustic_test_world.h"
#include "luminumbra_common/core/Environment.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <numbers>
#include <thread>
#include <vector>

#if defined(__clang__)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define LUMINUMBRA_SANITIZED_AUDIO
#endif
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// The debugger observes the real DLL's heap and lock calls on the calling
// thread. A window ends before scene updates or any reporting takes place.
// Both phases must hit the same exported breakpoint even with GCC's IPA cloning.
#if defined(__GNUC__) && !defined(__clang__)
extern "C" __declspec(dllexport) __attribute__((noinline, noipa)) void
AudioProbeWindow(unsigned phase) {
#else
extern "C" __declspec(dllexport) __declspec(noinline) void AudioProbeWindow(unsigned phase) {
#endif
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : "+r"(phase) : : "memory");
#endif
    static std::atomic<unsigned> observed;
    observed.store(phase, std::memory_order_relaxed);
}
#endif

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) &&       \
    !defined(LUMINUMBRA_SANITIZED_AUDIO)
#define LUMINUMBRA_AUDIO_PROBE 1
#include <dlfcn.h>
#include <pthread.h>

// These definitions also replace the ones Steam Audio's shared library imports, which
// the linker's --wrap cannot do.
namespace {
// Constant initialization: malloc uses these before any constructor has run.
bool& Probing() {
    static constinit thread_local bool probing = false;
    return probing;
}
std::atomic<int>& Allocations() {
    static constinit std::atomic<int> count{0};
    return count;
}
std::atomic<int>& Locks() {
    static constinit std::atomic<int> count{0};
    return count;
}
struct InitCalls {
    std::array<std::size_t, 262144> sizes{};
    std::size_t used = 0;
};
InitCalls*& Initializing() {
    static constinit thread_local InitCalls* calls = nullptr;
    return calls;
}
struct InitObserver {
    explicit InitObserver(InitCalls* calls) {
        Initializing() = calls;
    }
    InitObserver(const InitObserver&) = delete;
    InitObserver& operator=(const InitObserver&) = delete;
    ~InitObserver() {
        Stop();
    }
    void Stop() const {
        Initializing() = nullptr;
    }
};
void CountAllocation(std::size_t bytes) {
    if (auto* init = Initializing()) {
        if (init->used < init->sizes.size())
            init->sizes[init->used] = bytes;
        ++init->used;
    }
    if (Probing())
        Allocations().fetch_add(1);
}
template<typename Function>
Function Next(const char* name) {
    return reinterpret_cast<Function>(dlsym(RTLD_NEXT, name));
}
} // namespace

extern "C" {
void* __libc_malloc(std::size_t);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void __libc_free(void*);

void* malloc(std::size_t size) {
    CountAllocation(size);
    return __libc_malloc(size);
}
void* calloc(std::size_t count, std::size_t size) {
    CountAllocation(count * size);
    return __libc_calloc(count, size);
}
void* realloc(void* old, std::size_t size) {
    CountAllocation(size);
    return __libc_realloc(old, size);
}
void* aligned_alloc(std::size_t alignment, std::size_t size) {
    CountAllocation(size);
    return __libc_memalign(alignment, size);
}
void* memalign(std::size_t alignment, std::size_t size) {
    CountAllocation(size);
    return __libc_memalign(alignment, size);
}
int posix_memalign(void** out, std::size_t alignment, std::size_t size) {
    CountAllocation(size);
    *out = __libc_memalign(alignment, size);
    return *out ? 0 : 12;
}
void free(void* pointer) {
    if (pointer && Probing())
        Allocations().fetch_add(1);
    __libc_free(pointer);
}
int pthread_mutex_lock(pthread_mutex_t* mutex) {
    static const auto next = Next<int (*)(pthread_mutex_t*)>("pthread_mutex_lock");
    if (Probing())
        Locks().fetch_add(1);
    return next(mutex);
}
int pthread_mutex_trylock(pthread_mutex_t* mutex) {
    static const auto next = Next<int (*)(pthread_mutex_t*)>("pthread_mutex_trylock");
    if (Probing())
        Locks().fetch_add(1);
    return next(mutex);
}
}
#endif

namespace Luminumbra::Client::Audio {
namespace {

using AcousticTest::BlockWorld;
using AcousticTest::BlockWorldView;

constexpr std::size_t kFrames = kMixBlockFrames;
using Block = std::array<float, kFrames>;

struct Stereo {
    std::vector<float> left;
    std::vector<float> right;
};

float Decibels(double ratio) {
    return static_cast<float>(10.0 * std::log10(ratio + 1e-30));
}
double Energy(std::span<const float> samples) {
    double sum = 0.0;
    for (const float sample : samples)
        sum += static_cast<double>(sample) * sample;
    return sum;
}
double Energy(const Stereo& audio) {
    return Energy(audio.left) + Energy(audio.right);
}

// The same noise in every run.
class Noise {
public:
    float operator()() {
        state_ = state_ * 1'664'525u + 1'013'904'223u;
        return static_cast<float>(static_cast<std::int32_t>(state_)) / 2'147'483'648.0f * 0.25f;
    }

private:
    std::uint32_t state_ = 0x2433u;
};

// A qualification run names the exact staged file whose hash it records. Every filter in this
// program is loaded from it, never from the build's copy beside the release.
const std::string& HrtfPath() {
    static const std::string path = [] {
        const auto staged = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_ACOUSTICS_HRTF");
        return staged ? *staged : std::string(LUMINUMBRA_TEST_HRTF);
    }();
    return path;
}

AcousticSpatializerConfig Offline() {
    AcousticSpatializerConfig config;
    config.steam.hrtf = HrtfPath();
    config.threaded = false;
    return config;
}

struct Rig {
    explicit Rig(BlockWorld* world = nullptr, AcousticSpatializerConfig config = Offline())
        : spatializer(
              world ? std::make_unique<BlockWorldView>(*world) : nullptr, {}, std::move(config)) {
        EXPECT_TRUE(spatializer.Prepare());
    }

    // Lets the grid fill completely: it takes a few bricks per update.
    void Settle(const glm::vec3& source) {
        const SpatialSceneSource scene[]{{1, source, 0.3f}};
        do {
            spatializer.UpdateScene(block.listener, scene);
        } while (spatializer.stats().brick_fills > 0);
    }

    template<typename Input>
    Stereo Render(const glm::vec3& source, std::size_t blocks, Input&& input, float send = 0.0f) {
        Stereo out;
        for (std::size_t b = 0; b < blocks; ++b) {
            Block in;
            for (float& sample : in)
                sample = input();
            Block left{};
            Block right{};
            spatializer.BeginBlock(block);
            spatializer.RenderVoice({1, 0, source, 0.3f, send}, in, {left, right});
            spatializer.EndBlock({left, right});
            out.left.insert(out.left.end(), left.begin(), left.end());
            out.right.insert(out.right.end(), right.begin(), right.end());
        }
        return out;
    }

    AcousticSpatializer spatializer;
    SpatialBlock block{};
};

glm::vec3 Around(float degrees, float distance = 3.0f) {
    const float angle = degrees * std::numbers::pi_v<float> / 180.0f;
    return {distance * std::sin(angle), 0.0f, -distance * std::cos(angle)};
}

// One spatializer for all dry renders in the open: loading the filters is slow.
Rig& OpenAir(bool headphones) {
    static Rig rig;
    rig.block = {};
    rig.block.headphones = headphones;
    rig.Render({0.0f, 0.0f, -3.0f}, 1, [] { return 0.0f; }); // Settle the output choice.
    rig.spatializer.StartVoice(0);
    return rig;
}

Stereo NoiseFrom(const glm::vec3& source, bool headphones) {
    return OpenAir(headphones).Render(source, 30, Noise{});
}

float LevelDifference(const Stereo& audio) {
    return Decibels(Energy(audio.right) / Energy(audio.left));
}

TEST(AcousticSpatializer, SpeakersPanAndKeepLoudness) {
    const double centre = Energy(NoiseFrom(Around(0.0f), false));
    EXPECT_NEAR(LevelDifference(NoiseFrom(Around(0.0f), false)), 0.0f, 0.1f);
    EXPECT_GT(LevelDifference(NoiseFrom(Around(60.0f), false)), 6.0f);
    EXPECT_LT(LevelDifference(NoiseFrom(Around(-60.0f), false)), -6.0f);
    for (int degrees = -180; degrees < 180; degrees += 15)
        EXPECT_NEAR(
            Decibels(Energy(NoiseFrom(Around(static_cast<float>(degrees)), false)) / centre),
            0.0f,
            0.1f)
            << degrees;
}

TEST(AcousticSpatializer, HeadTurnMovesTheSound) {
    Rig& rig = OpenAir(true);
    rig.block.listener.forward = {1.0f, 0.0f, 0.0f}; // Now facing the source at +x.
    // The recorded head is itself 1.1 dB louder on the right for sounds straight ahead.
    EXPECT_NEAR(LevelDifference(rig.Render(Around(90.0f), 30, Noise{})), 0.0f, 1.5f);
    rig.block.listener.forward = {0.0f, 0.0f, 1.0f}; // Turned round: it is on the left.
    EXPECT_LT(LevelDifference(rig.Render(Around(90.0f), 30, Noise{})), -6.0f);
}

TEST(AcousticSpatializer, OutputFollowsInputLevelSoDistanceStaysWithTheMixer) {
    double previous = std::numeric_limits<double>::infinity();
    for (const float distance : {1.0f, 2.0f, 4.0f, 8.0f, 16.0f}) {
        Rig& rig = OpenAir(true);
        // Below 1 kHz, where these distances of air take nothing away.
        Noise noise;
        float low = 0.0f;
        const double level = Energy(rig.Render(Around(30.0f, distance), 30, [&] {
            return (low += (noise() - low) * 0.1f) / distance;
        }));
        EXPECT_LT(level, previous);
        if (std::isfinite(previous)) {
            EXPECT_NEAR(Decibels(previous / level), 6.02f, 0.3f) << distance;
        }
        previous = level;
    }
}

TEST(AcousticSpatializer, AirMufflesFarSounds) {
    const auto level = [](float hz, float distance) {
        Rig& rig = OpenAir(false);
        rig.Render(Around(0.0f, distance), 60, [] { return 0.0f; }); // Past the glide.
        int n = 0;
        return Decibels(Energy(rig.Render(Around(0.0f, distance), 30, [&] {
            return 0.25f * std::sin(2.0f * std::numbers::pi_v<float> * hz *
                                    static_cast<float>(n++) / 48'000.0f);
        })));
    };
    EXPECT_NEAR(level(4'000.0f, 100.0f) - level(4'000.0f, 2.0f), -3.3f, 0.7f);
    EXPECT_LT(level(8'000.0f, 100.0f) - level(8'000.0f, 2.0f), -6.0f);
    EXPECT_NEAR(level(250.0f, 100.0f) - level(250.0f, 2.0f), 0.0f, 0.3f);
}

TEST(AcousticSpatializer, OpeningAndClosingAPassageChangesTheLevel) {
    const glm::vec3 source(13.5f, 2.5f, 5.5f);
    BlockWorld world;
    world.Set({{0, 1, 0}, {8, 6, 12}});
    world.Set({{10, 1, 0}, {18, 6, 12}});
    Rig rig(&world);
    rig.block.listener.position = {4.5f, 2.5f, 5.5f};
    const auto level = [&] {
        rig.Settle(source);
        rig.Render(source, 60, Noise{}); // Past the glide.
        return Decibels(Energy(rig.Render(source, 30, Noise{})));
    };
    const float closed = level();
    world.Set({{8, 1, 9}, {10, 4, 11}});
    const float open = level();
    world.Set({{8, 1, 9}, {10, 4, 11}, 1});
    const float plugged = level();
    std::cout << "[ measured ] passage open " << open - closed << " dB above closed\n";
    EXPECT_GT(open, closed + 8.0f);
    EXPECT_NEAR(plugged, closed, 0.5f);
}

TEST(AcousticSpatializer, CavesRingAndOpenAirDoesNot) {
    const auto tail = [](BlockWorld& world) {
        Rig rig(&world);
        rig.block.listener.position = {6.5f, 2.5f, 6.5f};
        const glm::vec3 source(8.5f, 2.5f, 8.5f);
        rig.Settle(source);
        bool first = true;
        const Stereo audio =
            rig.Render(source, 60, [&] { return std::exchange(first, false) ? 1.0f : 0.0f; }, 1.0f);
        const std::size_t late = 48'000 / 10;
        return Decibels((Energy(std::span(audio.left).subspan(late)) +
                         Energy(std::span(audio.right).subspan(late))) /
                        Energy(audio));
    };
    BlockWorld cave;
    cave.Set({{0, 1, 0}, {14, 7, 14}});
    BlockWorld plain(0);
    plain.Set({{-60, -20, -60}, {60, 1, 60}, 2});
    const float in_cave = tail(cave);
    const float outside = tail(plain);
    std::cout << "[ measured ] energy after 100 ms: cave " << in_cave << " dB, open " << outside
              << " dB\n";
    EXPECT_GT(in_cave, -12.0f);
    EXPECT_LT(outside, in_cave - 20.0f);
}

TEST(AcousticSpatializer, TailsEndAndSilenceIsExact) {
    BlockWorld world;
    world.Set({{0, 1, 0}, {14, 7, 14}});
    Rig rig(&world);
    rig.block.listener.position = {6.5f, 2.5f, 6.5f};
    rig.Settle({8.5f, 2.5f, 8.5f});
    rig.Render({8.5f, 2.5f, 8.5f}, 10, Noise{}, 1.0f);
    double last = 1.0;
    for (int b = 0; b < 600; ++b) {
        Block left{};
        Block right{};
        rig.spatializer.BeginBlock(rig.block);
        rig.spatializer.EndBlock({left, right});
        last = Energy(left) + Energy(right);
    }
    EXPECT_EQ(last, 0.0);
}

TEST(AcousticSpatializer, StartVoiceForgetsTheOldSound) {
    Rig rig;
    rig.Render(Around(90.0f), 10, Noise{});
    rig.spatializer.StartVoice(0);
    const Stereo after = rig.Render(Around(90.0f), 4, [] { return 0.0f; });
    EXPECT_EQ(Energy(after), 0.0);
}

TEST(AcousticSpatializer, AddsToTheMix) {
    Rig rig;
    Block left;
    Block right;
    left.fill(0.5f);
    right.fill(-0.5f);
    const Block silence{};
    rig.spatializer.BeginBlock(rig.block);
    rig.spatializer.RenderVoice({1, 0, Around(40.0f), 0.3f, 1.0f}, silence, {left, right});
    rig.spatializer.EndBlock({left, right});
    EXPECT_TRUE(std::ranges::all_of(left, [](float x) { return x == 0.5f; }));
    EXPECT_TRUE(std::ranges::all_of(right, [](float x) { return x == -0.5f; }));
}

// A steady tone shows clicks as sudden changes in slope.
TEST(AcousticSpatializer, MovingAndSwitchingOutputDoesNotClick) {
    const auto roughness = [](bool change) {
        Rig rig;
        int n = 0;
        float worst = 0.0f;
        std::array<float, 2> last{};
        for (int b = 0; b < 200; ++b) {
            if (change && b >= 50) {
                rig.block.headphones = (b / 20) % 2 == 0;
                const float turn = static_cast<float>(b) * 0.03f;
                rig.block.listener.forward = {std::sin(turn), 0.0f, -std::cos(turn)};
            }
            const Stereo out = rig.Render(Around(35.0f), 1, [&] {
                return 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 200.0f *
                                       static_cast<float>(n++ % 48'000) / 48'000.0f);
            });
            for (std::size_t i = 0; i < kFrames; ++i) {
                if (b >= 20) {
                    worst = std::max(worst, std::abs(out.left[i] - last[0]));
                    worst = std::max(worst, std::abs(out.right[i] - last[1]));
                }
                last = {out.left[i], out.right[i]};
            }
        }
        return worst;
    };
    const float still = roughness(false);
    const float moving = roughness(true);
    std::cout << "[ measured ] largest sample step: still " << still << ", moving " << moving
              << '\n';
    EXPECT_LT(moving, 3.0f * still);
}

constexpr float kNan = std::numeric_limits<float>::quiet_NaN();

glm::vec3 BadForward(int block) {
    if (block == 5)
        return glm::vec3(0.0f);
    return block == 6 ? glm::vec3(kNan) : glm::vec3(0, 0, -1);
}

glm::vec3 BadSource(int block, const glm::vec3& listener) {
    if (block == 7)
        return glm::vec3(kNan);
    return block == 8 ? listener : glm::vec3(8.5f, 2.5f, 8.5f);
}

// Every seventh sample of the first five blocks is not a number or infinite.
struct BadNoise {
    float operator()() {
        const float good = noise();
        if (block >= 5 || ++count % 7 != 0)
            return good;
        return count % 2 ? kNan : HUGE_VALF;
    }
    Noise noise;
    int block = 0;
    int count = 0;
};

bool Finite(const Stereo& audio) {
    const auto finite = [](float sample) {
        return std::isfinite(sample);
    };
    return std::ranges::all_of(audio.left, finite) && std::ranges::all_of(audio.right, finite);
}

TEST(AcousticSpatializer, BadInputNeverReachesTheMix) {
    BlockWorld world;
    world.Set({{0, 1, 0}, {14, 7, 14}});
    Rig rig(&world);
    rig.block.listener.position = {6.5f, 2.5f, 6.5f};
    rig.Settle({8.5f, 2.5f, 8.5f});
    BadNoise noise;
    for (int b = 0; b < 40; ++b) {
        noise.block = b;
        noise.count = 0;
        rig.block.listener.forward = BadForward(b);
        const Stereo out = rig.Render(
            BadSource(b, rig.block.listener.position),
            1,
            [&] { return noise(); },
            b == 9 ? kNan : 1.0f);
        ASSERT_TRUE(Finite(out)) << b;
        if (b > 30) {
            EXPECT_GT(Energy(out), 0.0);
        }
    }
}

TEST(AcousticSpatializer, SameInputGivesTheSameSamples) {
    const glm::vec3 source(13.5f, 2.5f, 5.5f);
    const auto run = [&](float send) {
        BlockWorld world;
        world.Set({{0, 1, 0}, {8, 6, 12}});
        world.Set({{10, 1, 0}, {18, 6, 12}});
        world.Set({{8, 1, 9}, {10, 4, 11}});
        Rig rig(&world);
        rig.block.listener.position = {4.5f, 2.5f, 5.5f};
        rig.Settle(source);
        return rig.Render(source, 80, Noise{}, send);
    };
    const Stereo a = run(0.0f);
    const Stereo b = run(0.0f);
    EXPECT_TRUE(a.left == b.left && a.right == b.right);
    // Steam Audio seeds its own noise for the late tail and offers no way to fix it,
    // so with reverb only the level repeats.
    EXPECT_NEAR(Decibels(Energy(run(1.0f)) / Energy(run(1.0f))), 0.0f, 1.0f);
}

TEST(AcousticSpatializer, MissingFilterFileFallsBackToStereo) {
    AcousticSpatializerConfig config = Offline();
    config.steam.hrtf = "no-such-file.sofa";
    Rig rig(nullptr, config);
    EXPECT_FALSE(rig.spatializer.head_filters());
    EXPECT_GT(LevelDifference(rig.Render(Around(60.0f), 30, Noise{})), 6.0f);
}

TEST(AcousticSpatializer, WorkersDeliverWhileTheAudioThreadRenders) {
    BlockWorld world;
    world.Set({{0, 1, 0}, {8, 6, 12}});
    world.Set({{10, 1, 0}, {18, 6, 12}});
    AcousticSpatializerConfig config = Offline();
    config.threaded = true;
    config.min_retrace_s = 0.0f;
    Rig rig(&world, config);
    rig.block.listener.position = {4.5f, 2.5f, 5.5f};
    const glm::vec3 source(13.5f, 2.5f, 5.5f);
    std::atomic<bool> stop{false};
    std::atomic<bool> finite{true};
    std::thread audio([&] {
        Noise noise;
        while (!stop) {
            const Stereo out = rig.Render(source, 1, [&] { return noise(); }, 1.0f);
            if (!std::isfinite(Energy(out)))
                finite = false;
        }
    });
    const SpatialSceneSource scene[]{{1, source, 0.3f}};
    const ListenerPose listener = rig.block.listener;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (int i = 0;
         std::chrono::steady_clock::now() < deadline &&
         (i < 60 || rig.spatializer.stats().traces < 3 || rig.spatializer.stats().solves < 10);
         ++i) {
        if (i % 10 == 0)
            world.Set({{8, 1, 9}, {10, 4, 11}, static_cast<std::uint8_t>(i / 10 % 2)});
        rig.spatializer.UpdateScene(listener, scene);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop = true;
    audio.join();
    EXPECT_TRUE(finite);
    EXPECT_GE(rig.spatializer.stats().traces, 3u);
    EXPECT_GE(rig.spatializer.stats().solves, 10u);
}

void RenderCrowd(Rig& rig, int b, const Block& in, StereoMix out) {
    rig.spatializer.BeginBlock(rig.block);
    for (std::size_t slot = 0; slot < kMaxRenderedVoices; ++slot) {
        if ((static_cast<std::size_t>(b) / 50 + slot) % 40 == 0) {
            if (b % 50 == 0)
                rig.spatializer.StartVoice(slot);
            continue; // Stopped voices ring out.
        }
        const float angle = static_cast<float>(b) * 0.01f + static_cast<float>(slot);
        rig.spatializer.RenderVoice(
            {slot + 1,
             slot,
             rig.block.listener.position +
                 glm::vec3(4.0f * std::sin(angle), 1.0f, 4.0f * std::cos(angle)),
             0.3f,
             1.0f},
            in,
            out);
    }
    rig.spatializer.EndBlock(out);
}

// The one window in which allocations and locks on this thread are observed. The audio blocks
// and the deliberate control both run through it, so the control proves that this window can fail.
template<typename Work>
void Observed([[maybe_unused]] unsigned phase, Work&& work) {
#ifdef LUMINUMBRA_AUDIO_PROBE
    struct Window {
        Window() {
            Probing() = true;
        }
        ~Window() {
            Probing() = false;
        }
    } window;
    work();
#elif defined(_WIN32)
    AudioProbeWindow(phase);
    work();
    AudioProbeWindow(0);
#else
    work();
#endif
}

// Sixty seconds of 64 moving voices, with new reverb arriving meanwhile.
TEST(AcousticSpatializer, AudioThreadNeitherAllocatesNorLocks) {
    BlockWorld world;
    world.Set({{0, 1, 0}, {30, 9, 30}});
#if defined(LUMINUMBRA_AUDIO_PROBE)
    auto init = std::make_unique<InitCalls>();
    // Declared after the record, so the pointer is cleared before the record is freed, also when
    // construction or settling throws.
    const InitObserver observing(init.get());
#elif defined(_WIN32)
    AudioProbeWindow(1);
#endif
    Rig rig(&world);
    rig.block.listener.position = {14.5f, 2.5f, 14.5f};
    rig.Settle({8.5f, 2.5f, 8.5f});
#if defined(LUMINUMBRA_AUDIO_PROBE)
    observing.Stop();
    ASSERT_LE(init->used, init->sizes.size());
    ASSERT_GT(init->used, 0u);
    std::cout << "init_bytes";
    for (std::size_t i = 0; i < init->used; ++i)
        std::cout << ' ' << init->sizes[i];
    std::cout << '\n';
#elif defined(_WIN32)
    AudioProbeWindow(0);
#endif
#if defined(LUMINUMBRA_HAS_STEAM_AUDIO)
    ASSERT_TRUE(rig.spatializer.head_filters());
#endif
    Noise noise;
    Block in;
    std::ranges::generate(in, [&] { return noise(); });
    std::vector<double> spent;
    spent.reserve(6'000);
    bool finite = true;
    double energy = 0;
    for (int b = 0; b < 6'000; ++b) {
        const float t = static_cast<float>(b) * 0.01f;
        if (b % 1'500 == 1'499) {
            rig.block.listener.position.x += 1.0f;
            rig.Settle({8.5f, 2.5f, 8.5f});
        }
        rig.block.headphones = b % 1'000 < 900;
        rig.block.listener.forward = {std::sin(t), 0.0f, -std::cos(t)};
        Block left{};
        Block right{};
        const auto start = std::chrono::steady_clock::now();
        Observed(2, [&] { RenderCrowd(rig, b, in, {left, right}); });
        const std::chrono::duration<double, std::micro> took =
            std::chrono::steady_clock::now() - start;
        spent.push_back(took.count());
        energy += Energy(left) + Energy(right);
        finite = finite && std::isfinite(energy);
    }
    std::ranges::sort(spent);
    std::cout << "[ measured ] 64 voices and reverb per 480 frames: median " << spent[3'000]
              << " us, p99 " << spent[5'940] << " us, max " << spent.back() << " us\n";
    EXPECT_TRUE(finite);
    EXPECT_GT(energy, 0);
    std::cout << "audio_frames " << spent.size() * kMixBlockFrames << '\n';
#ifdef LUMINUMBRA_AUDIO_PROBE
    std::cout << "probe_window 2 " << Allocations().load() << ' ' << Locks().load() << '\n';
    EXPECT_EQ(Allocations().exchange(0), 0);
    EXPECT_EQ(Locks().exchange(0), 0);
    // The probe itself must be able to fail, in the same window the blocks run through.
    Observed(3, [] {
        void* volatile block = std::malloc(16);
        std::free(block);
        pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&mutex);
        pthread_mutex_unlock(&mutex);
    });
    std::cout << "probe_window 3 " << Allocations().load() << ' ' << Locks().load() << '\n';
    EXPECT_EQ(Allocations().exchange(0), 2);
    EXPECT_EQ(Locks().exchange(0), 1);
#elif defined(_WIN32)
    CRITICAL_SECTION mutex;
    InitializeCriticalSection(&mutex);
    void* volatile block = nullptr;
    Observed(3, [&] {
        block = HeapAlloc(GetProcessHeap(), 0, 16);
        EnterCriticalSection(&mutex);
        LeaveCriticalSection(&mutex);
    });
    DeleteCriticalSection(&mutex);
    ASSERT_NE(block, nullptr);
    EXPECT_TRUE(HeapFree(GetProcessHeap(), 0, block));
#endif
}

#if defined(LUMINUMBRA_HAS_STEAM_AUDIO)

Stereo ImpulseFrom(const glm::vec3& source) {
    Rig& rig = OpenAir(true);
    rig.Render(source, 2, [] { return 0.0f; }); // Settle the filter choice.
    bool first = true;
    return rig.Render(source, 2, [&] { return std::exchange(first, false) ? 1.0f : 0.0f; });
}

// Microseconds by which the left ear lags the right, below about 1.5 kHz.
float TimeDifference(const Stereo& audio) {
    const auto low = [](std::vector<float> x) {
        for (int pass = 0; pass < 3; ++pass) {
            float y = 0.0f;
            for (float& sample : x)
                sample = y += 0.18f * (sample - y);
        }
        return x;
    };
    const auto left = low(audio.left);
    const auto right = low(audio.right);
    int best = 0;
    double score = -1.0;
    for (int lag = -48; lag <= 48; ++lag) {
        double sum = 0.0;
        for (int i = 48; i + 48 < static_cast<int>(left.size()); ++i)
            sum += static_cast<double>(right[static_cast<std::size_t>(i)]) *
                   left[static_cast<std::size_t>(i + lag)];
        if (sum > score) {
            score = sum;
            best = lag;
        }
    }
    return static_cast<float>(best) * 1e6f / 48'000.0f;
}

TEST(AcousticSpatializerHead, FiltersLoad) {
    Rig rig;
    EXPECT_TRUE(rig.spatializer.head_filters());
    std::cout << "acoustics_hrtf " << HrtfPath() << '\n';
}

TEST(AcousticSpatializerHead, EarsHearDirectionInTimeAndLevel) {
    struct Expected {
        float degrees;
        float time_us; // Below 1.5 kHz around an 8.75 cm sphere: 3 r/c sin(angle).
        float level_db;
    };
    for (const auto& [degrees, time_us, level_db] : {Expected{30.0f, 383.0f, 3.0f},
                                                     Expected{60.0f, 663.0f, 6.0f},
                                                     Expected{90.0f, 765.0f, 6.0f}}) {
        const Stereo right = ImpulseFrom(Around(degrees));
        const Stereo left = ImpulseFrom(Around(-degrees));
        std::cout << "[ measured ] " << degrees << " degrees: " << TimeDifference(right) << " us, "
                  << LevelDifference(right) << " dB\n";
        EXPECT_NEAR(TimeDifference(right), time_us, 100.0f) << degrees;
        EXPECT_GT(LevelDifference(right), level_db) << degrees;
        // The recordings differ by up to 1.7 dB between the two sides.
        EXPECT_NEAR(TimeDifference(left), -TimeDifference(right), 45.0f) << degrees;
        EXPECT_NEAR(LevelDifference(left), -LevelDifference(right), 2.0f) << degrees;
    }
    EXPECT_NEAR(TimeDifference(ImpulseFrom(Around(0.0f))), 0.0f, 25.0f);
}

TEST(AcousticSpatializerHead, FrontBackAndHeightSoundDifferent) {
    // Panning gives these three the same samples. Compare the shapes of their spectra.
    const auto spectrum = [](const glm::vec3& source) {
        const Stereo audio = ImpulseFrom(source);
        std::array<float, 24> bands{};
        for (std::size_t band = 0; band < bands.size(); ++band) {
            const double w =
                2.0 * std::numbers::pi * (2'000.0 + 500.0 * static_cast<double>(band)) / 48'000.0;
            double re = 0.0;
            double im = 0.0;
            for (std::size_t i = 0; i < audio.left.size(); ++i) {
                re += audio.left[i] * std::cos(w * static_cast<double>(i));
                im += audio.left[i] * std::sin(w * static_cast<double>(i));
            }
            bands[band] = Decibels(re * re + im * im);
        }
        return bands;
    };
    const auto difference = [](const auto& a, const auto& b) {
        double sum = 0.0;
        for (std::size_t i = 0; i < a.size(); ++i)
            sum += (a[i] - b[i]) * (a[i] - b[i]);
        return std::sqrt(sum / static_cast<double>(a.size()));
    };
    const auto front = spectrum({0.0f, 0.0f, -3.0f});
    EXPECT_GT(difference(front, spectrum({0.0f, 0.0f, 3.0f})), 3.0);
    EXPECT_GT(difference(front, spectrum({0.0f, 3.0f, -0.01f})), 3.0);
}

TEST(AcousticSpatializerHead, LoudnessMatchesSpeakersAheadAndUpClose) {
    const double speakers = Energy(NoiseFrom(Around(0.0f), false));
    EXPECT_NEAR(Decibels(Energy(NoiseFrom(Around(0.0f), true)) / speakers), 0.0f, 1.5f);
    // Inside the emitter the filters are out of the way; that must not be a jump.
    float previous = Decibels(Energy(NoiseFrom(Around(0.0f, 0.6f), true)) / speakers);
    for (float distance = 0.5f; distance >= 0.0f; distance -= 0.05f) {
        const float level = Decibels(Energy(NoiseFrom(Around(0.0f, distance), true)) / speakers);
        EXPECT_NEAR(level, 0.0f, 3.5f) << distance;
        EXPECT_NEAR(level, previous, 1.5f) << distance;
        previous = level;
    }
}

TEST(AcousticSpatializerHead, FirstBlockKeepsItsAttack) {
    Rig& rig = OpenAir(true);
    bool first = true;
    const Stereo cold =
        rig.Render(Around(20.0f), 2, [&] { return std::exchange(first, false) ? 1.0f : 0.0f; });
    EXPECT_NEAR(Decibels(Energy(cold) / Energy(ImpulseFrom(Around(20.0f)))), 0.0f, 1.0f);
}

TEST(AcousticSpatializerHead, RoomsDecayAsTheirSizeAndWallsSay) {
    struct Case {
        glm::ivec3 size;
        float absorption;
    };
    for (const auto& [size, absorption] : {Case{{6, 4, 6}, 0.2f},
                                           Case{{6, 4, 6}, 0.35f},
                                           Case{{12, 6, 12}, 0.1f},
                                           Case{{12, 6, 12}, 0.2f},
                                           Case{{12, 6, 12}, 0.35f},
                                           Case{{24, 12, 20}, 0.2f},
                                           Case{{24, 12, 20}, 0.35f},
                                           Case{{24, 12, 20}, 0.5f}}) {
        BlockWorld world;
        world.Set({{0, 0, 0}, size});
        AcousticSurfaces surfaces{};
        for (AcousticSurface& surface : surfaces)
            surface.absorption.fill(absorption);
        ListenerPose listener;
        listener.position = glm::vec3(size) * glm::vec3(0.43f, 0.4f, 0.56f);
        AcousticGridBuilder builder;
        const auto grid = builder.Update(listener.position, world, AcousticGrid::kBricks);
        SteamAudioConfig config;
        config.hrtf = HrtfPath();
        const auto steam = SteamAudioBackend::Create(config);
        ASSERT_TRUE(steam);
        steam->Trace(*grid, surfaces, listener.position);

        Block in{};
        in[0] = 1.0f;
        std::vector<double> energy;
        for (int b = 0; b < 260; ++b) {
            Block left{};
            Block right{};
            steam->RenderReverb(listener, true, in, {left, right});
            in[0] = 0.0f;
            for (std::size_t i = 0; i < kFrames; ++i)
                energy.push_back(static_cast<double>(left[i]));
        }
        // Below 300 Hz, where air absorbs next to nothing.
        for (int pass = 0; pass < 4; ++pass) {
            double y = 0.0;
            for (double& sample : energy)
                sample = y += 0.0385 * (sample - y);
        }
        double sum = 0.0;
        for (std::size_t i = energy.size(); i-- > 0;)
            energy[i] = sum += energy[i] * energy[i];
        const auto when = [&](float level) {
            const auto found = std::ranges::find_if(
                energy, [&](double e) { return Decibels(e / energy[0]) < level; });
            return static_cast<float>(found - energy.begin()) / 48'000.0f;
        };
        const float decay = 3.0f * (when(-25.0f) - when(-5.0f));
        const glm::vec3 s(size);
        const float walls = 2.0f * (s.x * s.y + s.y * s.z + s.x * s.z);
        const float eyring = 0.161f * s.x * s.y * s.z / (-walls * std::log(1.0f - absorption));
        std::cout << "[ measured ] " << size.x << 'x' << size.y << 'x' << size.z << " absorption "
                  << absorption << ": " << decay << " s, theory " << eyring << " s\n";
        EXPECT_NEAR(decay / eyring, 1.0f, 0.2f);
    }
}

#else

TEST(AcousticSpatializerFallback, SaysSoAndPansOnHeadphones) {
    Rig rig;
    EXPECT_FALSE(SteamAudioBackend::Available());
    EXPECT_FALSE(rig.spatializer.head_filters());
    EXPECT_GT(LevelDifference(NoiseFrom(Around(60.0f), true)), 6.0f);
}

#endif

} // namespace
} // namespace Luminumbra::Client::Audio
