// How the shipped events, the world's requests, the mixer and the acoustic spatializer fill the
// space around a listener. Every clip is generated noise, so what is measured is the engine.

#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticPaths.h"
#include "audio/AcousticSpatializer.h"
#include "audio/OfflineSoundRender.h"
#include "soundscape_walk.h"

#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <numbers>
#include <numeric>
#include <random>

#if defined(LUMINUMBRA_HAS_STEAM_AUDIO)

namespace Luminumbra::Client::Audio::Soundscape {
namespace {

constexpr float kRate = 48'000.0f;
constexpr float kFrameS = static_cast<float>(kMixBlockFrames) / kRate;

const Luminumbra::Materials::PhysicalMaterialRegistry& Materials() {
    static const auto registry = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        LUMINUMBRA_TEST_SOURCE_DIR "/data/common/physical_materials.json");
    return registry;
}

// Its own noise for every path: seconds of it for a loop, a short burst for a crackle.
bool Noise(const std::string& path, SoundClip& clip) {
    std::uint32_t seed = 2'166'136'261u;
    for (const char c : path)
        seed = (seed ^ static_cast<unsigned char>(c)) * 16'777'619u;
    std::mt19937 random(seed);
    std::normal_distribution<float> normal(0.0f, 0.1f);
    const bool burst = path.find("fire/crackle") != std::string::npos ||
                       path.find("fire/pop") != std::string::npos;
    clip.samples.resize(burst ? 4'800u : 480'000u);
    for (std::size_t i = 0; i < clip.samples.size(); ++i)
        clip.samples[i] = normal(random) * (burst ? std::exp(static_cast<float>(i) / -100.0f) : 1);
    return true;
}

std::unique_ptr<SoundMixer> Mixer() {
    std::ifstream events(LUMINUMBRA_TEST_SOURCE_DIR "/data/audio/sound_events.json");
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(events), {}));
    config.decoder = Noise;
    AcousticSpatializerConfig space;
    space.steam.hrtf = LUMINUMBRA_TEST_HRTF;
    space.threaded = false;
    static BlockWorld world = MakeWorld(); // The mixer reads it as long as it lives.
    auto spatializer = std::make_unique<AcousticSpatializer>(
        std::make_unique<BlockWorldView>(world),
        MakeAcousticSurfaces(AcousticMaterialTable::LoadFile(LUMINUMBRA_ACOUSTIC_MATERIALS)),
        space);
    EXPECT_TRUE(spatializer->Prepare() && spatializer->head_filters());
    config.spatializer = std::move(spatializer);
    auto mixer = std::make_unique<SoundMixer>(std::move(config));
    mixer->Clips().Wait();
    mixer->SetHeadphones(true);
    return mixer;
}

// Second-order band edges, twice each: 24 dB an octave.
std::vector<float> Band(const std::vector<float>& stereo, int channel, float low, float high) {
    std::vector<float> out(stereo.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = stereo[2 * i + static_cast<std::size_t>(channel)];
    const auto pass = [&](float hz, bool keep_high) {
        const float w = 2.0f * std::numbers::pi_v<float> * hz / kRate;
        const float alpha = std::sin(w) / std::numbers::sqrt2_v<float>;
        const float c = std::cos(w), a0 = 1.0f + alpha;
        const float b1 = (keep_high ? -(1.0f + c) : 1.0f - c) / a0;
        const float b0 = std::abs(b1) * 0.5f;
        const float a1 = -2.0f * c / a0, a2 = (1.0f - alpha) / a0;
        float z1 = 0.0f, z2 = 0.0f;
        for (float& x : out) {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b0 * x - a2 * y;
            x = y;
        }
    };
    for (int twice = 0; twice < 2; ++twice) {
        pass(low, true);
        pass(high, false);
    }
    return out;
}

struct Range {
    float low, high;
};
constexpr std::array kBands{Range{150, 700}, Range{700, 3'000}, Range{3'000, 12'000}};

// Left against right: 1 is one point inside the head, 0 is all around.
float Correlation(const std::vector<float>& stereo, const Range& band, double from) {
    const auto left = Band(stereo, 0, band.low, band.high);
    const auto right = Band(stereo, 1, band.low, band.high);
    double lr = 0.0, ll = 1e-12, rr = 1e-12;
    for (auto i = static_cast<std::size_t>(from * kRate); i < left.size(); ++i) {
        lr += static_cast<double>(left[i]) * right[i];
        ll += static_cast<double>(left[i]) * left[i];
        rr += static_cast<double>(right[i]) * right[i];
    }
    return static_cast<float>(lr / std::sqrt(ll * rr));
}

// Standing at one place for a while.
struct Scene {
    const char* name;
    glm::vec3 at;
    float wind, rain, sun;
    bool fire = false;
    glm::vec3 facing{1, 0, 0};
};

std::vector<float> Stand(const Scene& scene, double seconds) {
    auto mixer = Mixer();
    WalkScript script;
    // Two steps up to the place, which turns the head that way.
    script.walker = [&](float t) {
        return scene.at - scene.facing * std::max(0.0f, 1.5f - t);
    };
    script.wind = [&](float) {
        return scene.wind;
    };
    script.rain = [&](float) {
        return scene.rain;
    };
    script.sun = [&](float) {
        return scene.sun;
    };
    script.only_surroundings = true;
    Walk walk(*mixer, Materials(), script);
    FireSounds fires;
    SoundGaps gaps;
    const FireSource fire{.key = 9,
                          .position = kFire,
                          .phase = FirePhase::Burning,
                          .fuel = 0.5f,
                          .embers = 0.4f,
                          .heat = 0.7f};
    return RenderOffline(*mixer, seconds, [&](double t) {
        walk.Frame(static_cast<float>(t), kFrameS);
        if (scene.fire)
            for (const auto& sound :
                 fires.Frame({&fire, 1}, scene.at + glm::vec3(0, kEyeM, 0), 0.0f, kFrameS))
                SendWorldSound(mixer.get(), &Materials(), sound, gaps);
    });
}

} // namespace

// The accepted demo (round 3) stayed between 0.29 and 0.87 below 700 Hz, 0.06 and 0.35 up to
// 3 kHz, and -0.09 and 0.22 above, in every ten seconds. The first soundscape reached 1.0 in the
// cave, 0.95 at the fire and -0.56 in the woods.
TEST(SoundscapeSpace, EveryPlaceSoundsAllAroundTheListener) {
    for (const Scene& scene :
         {Scene{"rain in the open", {70, 0, 1}, 5, 0.8f, 0.3f},
          Scene{"wind in the woods", {56, 0, 2}, 6.5f, 0, 0.35f},
          Scene{"the cave in rain", {113, 0, 0}, 8, 0.85f, 0.2f},
          Scene{"the fire at night", {86, 0, 6}, 1.2f, 0, -0.4f, true, {-0.7f, 0, 0.7f}}}) {
        const auto heard = Stand(scene, 14.0);
        const float low = Correlation(heard, kBands[0], 6.0);
        const float middle = Correlation(heard, kBands[1], 6.0);
        const float high = Correlation(heard, kBands[2], 6.0);
        std::cout << scene.name << ": " << low << ' ' << middle << ' ' << high << '\n';
        EXPECT_LT(low, 0.87f) << scene.name;
        EXPECT_LT(middle, 0.40f) << scene.name;
        EXPECT_LT(high, 0.40f) << scene.name;
        EXPECT_GT(middle, -0.15f) << scene.name;
        EXPECT_GT(high, -0.15f) << scene.name;
    }
}

// Walking pace through the cave mouth and back out, in steady rain and wind. The walker stands
// at the same place, facing the same way, before and after.
TEST(SoundscapeSpace, RainAndWindChangeSteadilyThroughACaveMouth) {
    static constexpr float kPace = 1.2f, kStand = 9.0f, kIn = 24.0f, kRest = 6.0f;
    auto mixer = Mixer();
    WalkScript script;
    script.walker = [](float t) {
        static constexpr std::array kWay{
            Point{kStand, 0.0f},
            Point{kStand + kIn, kIn},
            Point{kStand + kIn + kRest, kIn},
            Point{kStand + 2 * kIn + kRest + 1.0f, -1.0f}, // A step too far, then back.
            Point{kStand + 2 * kIn + kRest + 2.0f, 0.0f}};
        return glm::vec3(84.0f + kPace * Along(kWay, t), 0.0f, 0.0f);
    };
    script.wind = [](float) {
        return 8.0f;
    };
    script.rain = [](float) {
        return 0.85f;
    };
    script.sun = [](float) {
        return 0.2f;
    };
    script.only_surroundings = true;
    Walk walk(*mixer, Materials(), script);
    const auto heard =
        RenderOffline(*mixer, 74.0, [&](double t) { walk.Frame(static_cast<float>(t), kFrameS); });

    constexpr double kFirstS = 5.0; // The beds have faded in.
    constexpr double kHopS = 0.25;
    for (const Range& band :
         {Range{150, 700}, Range{700, 3'000}, Range{3'000, 6'000}, Range{6'000, 12'000}}) {
        const auto left = Band(heard, 0, band.low, band.high);
        const auto right = Band(heard, 1, band.low, band.high);
        std::vector<double> level;
        const auto hop = static_cast<std::size_t>(kHopS * kRate);
        for (auto at = static_cast<std::size_t>(kFirstS * kRate); at + 2 * hop <= left.size();
             at += hop) {
            double power = 0.0;
            for (std::size_t i = at; i < at + 2 * hop; ++i)
                power += static_cast<double>(left[i]) * left[i] +
                         static_cast<double>(right[i]) * right[i];
            level.push_back(10.0 * std::log10(power + 1e-12));
        }
        // Forty decibels under the open air nobody hears a change.
        const double floor = level.front() - 40.0;
        double fastest = 0.0, when = 0.0;
        for (std::size_t i = 4; i < level.size(); ++i) {
            const double moved =
                std::abs(std::max(level[i], floor) - std::max(level[i - 4], floor));
            if (moved > fastest) {
                fastest = moved;
                when = kFirstS + kHopS * static_cast<double>(i);
            }
        }
        std::cout << band.low << " Hz: " << fastest << " dB/s at " << when << " s\n";
        // The engine that the owner heard cuts in reached 6.2 here; this one stays near 3.
        EXPECT_LT(fastest, 4.5) << band.low << " Hz at " << when << " s";
        const auto mean = [](auto from, auto to) {
            return std::accumulate(from, to, 0.0) / static_cast<double>(to - from);
        };
        EXPECT_NEAR(
            mean(level.end() - 14, level.end()), mean(level.begin(), level.begin() + 14), 1.5)
            << band.low << " Hz after coming back";
    }
}

// One snap of wood in the cave's chamber, heard from some way off.
std::vector<float> SnapFrom(float distance) {
    auto mixer = Mixer();
    const glm::vec3 ear(108.0f, kEyeM, 0.5f);
    SoundGaps gaps;
    bool sent = false;
    return RenderOffline(*mixer, 4.0, [&](double t) {
        mixer->SetListener({.position = ear, .forward = {1, 0, 0}});
        if (sent || t < 2.0) // The room has been traced by then.
            return;
        sent = true;
        WorldSound snap;
        snap.event = "fire_pop";
        snap.state.position = ear + glm::vec3(distance, 0.0f, 0.0f);
        snap.state.parameters[0] = 1.0f;
        snap.event_id = 77;
        SendWorldSound(mixer.get(), &Materials(), snap, gaps);
    });
}

double Power(const std::vector<float>& mono, std::size_t from, std::size_t to) {
    double power = 1e-14;
    for (std::size_t i = from; i < std::min(to, mono.size()); ++i)
        power += static_cast<double>(mono[i]) * mono[i];
    return power;
}

TEST(SoundscapeSpace, FarSoundsAreQuieterDullerAndMoreOfTheRoom) {
    struct Heard {
        double level_db, highs_db, direct_db;
    };
    const auto measure = [](float distance) {
        const auto heard = SnapFrom(distance);
        const auto body = Band(heard, 0, 300, 2'000);
        const auto highs = Band(heard, 0, 6'000, 12'000);
        std::size_t start = 0;
        while (start < body.size() && std::abs(body[start]) < 1e-4f)
            ++start;
        constexpr std::size_t kDirect = 720; // 15 ms: the snap itself.
        const double direct = Power(body, start, start + kDirect);
        const double late = Power(body, start + kDirect, body.size());
        const double bright = Power(highs, start, start + kDirect);
        const Heard out{10 * std::log10(direct),
                        10 * std::log10(bright / direct),
                        10 * std::log10(direct / late)};
        std::cout << distance << " m: level " << out.level_db << " highs " << out.highs_db
                  << " direct to late " << out.direct_db << '\n';
        return out;
    };
    const Heard close = measure(2.0f), away = measure(14.0f);
    EXPECT_LT(away.level_db, close.level_db - 6.0);
    EXPECT_LT(away.highs_db, close.highs_db - 0.5);
    EXPECT_LT(away.direct_db, close.direct_db - 3.0);
}

// A fire south of the listener stays there when the head turns round.
TEST(SoundscapeSpace, ASoundKeepsItsPlaceWhenTheHeadTurns) {
    const auto right_over_left = [](float facing) {
        auto mixer = Mixer();
        const glm::vec3 ear(84.0f, kEyeM, 4.0f);
        const FireSource fire{
            .key = 9, .position = kFire, .phase = FirePhase::Burning, .fuel = 0.5f, .heat = 0.7f};
        FireSounds fires;
        SoundGaps gaps;
        const auto heard = RenderOffline(*mixer, 4.0, [&](double) {
            mixer->SetListener({.position = ear, .forward = {facing, 0, 0}});
            for (const auto& sound : fires.Frame({&fire, 1}, ear, 0.0f, 0.0f))
                SendWorldSound(mixer.get(), &Materials(), sound, gaps);
        });
        const auto left = Band(heard, 0, 1'000, 6'000), right = Band(heard, 1, 1'000, 6'000);
        const std::size_t from = 96'000;
        return 10 * std::log10(Power(right, from, right.size()) / Power(left, from, left.size()));
    };
    const double east = right_over_left(1.0f), west = right_over_left(-1.0f);
    std::cout << "right over left: " << east << " dB facing east, " << west << " dB facing west\n";
    EXPECT_GT(east, 3.0);
    EXPECT_LT(west, -3.0);
}

} // namespace Luminumbra::Client::Audio::Soundscape

#endif
