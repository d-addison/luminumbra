// Renders a scripted walk through the real sound engine without a device: the world's
// request functions, the mixer with the shipped events, and the acoustic spatializer.
// Usage: soundscape_render <game root> <head filter file> <output.wav> [--listening|--body]
// Prints every request that starts, for the time list.

#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticPaths.h"
#include "audio/AcousticSpatializer.h"
#include "audio/LoudnessMeter.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundFileDecoder.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "soundscape_walk.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace Luminumbra::Client::Audio;
using namespace Luminumbra::Client::Audio::Soundscape;

// 32-bit float stereo.
bool WriteWav(const std::string& path, std::span<const float> samples) {
    static_assert(std::endian::native == std::endian::little);
    std::ofstream file(path, std::ios::binary);
    const auto put = [&](auto value) {
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto bytes = static_cast<std::uint32_t>(samples.size_bytes());
    file.write("RIFF", 4);
    put(bytes + 36u);
    file.write("WAVEfmt ", 8);
    put(16u);
    put(std::uint16_t{3}); // Float samples.
    put(std::uint16_t{2});
    put(static_cast<std::uint32_t>(kMixSampleRate));
    put(static_cast<std::uint32_t>(kMixSampleRate) * 8u);
    put(std::uint16_t{8});
    put(std::uint16_t{32});
    file.write("data", 4);
    put(bytes);
    file.write(reinterpret_cast<const char*>(samples.data()), bytes);
    return file.good();
}

int Render(const std::string& root,
           const std::string& filters,
           const std::string& output,
           std::string_view route) {
    std::ifstream events(root + "data/audio/sound_events.json");
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(events), {}));
    config.decoder = MakeSoundFileDecoder(root);
    config.seed = 20'261'224;
    const auto materials = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        root + "data/common/physical_materials.json");
    const auto surfaces = MakeAcousticSurfaces(
        AcousticMaterialTable::LoadFile(root + "data/audio/acoustic_materials.json"));

    const bool listening = route == "--listening";
    BlockWorld world = MakeWorld(listening);
    AcousticSpatializerConfig space;
    space.steam.hrtf = filters;
    space.threaded = false;
    auto spatializer = std::make_unique<AcousticSpatializer>(
        std::make_unique<BlockWorldView>(world), surfaces, space);
    if (!spatializer->Prepare() || !spatializer->head_filters()) {
        std::cerr << "The head filters are missing: " << filters << '\n';
        return 1;
    }
    config.spatializer = std::move(spatializer);
    SoundMixer sounds(std::move(config));
    sounds.Clips().Wait();
    sounds.SetHeadphones(true);
    WalkScript script;
    script.log = &std::cout;
    if (!route.empty()) {
        const auto& paths = sounds.Library().ClipPaths();
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (!sounds.Clips().Get(i)) {
                std::cerr << "Missing or undecodable clip " << paths[i] << '\n';
                return 1;
            }
        }
    }
    if (listening) {
        script.listening = true;
        script.walker = [](float t) {
            auto at = Walker(t);
            at.z += std::clamp(t - 174.0f, 0.0f, 36.0f) * 1.2f;
            return at;
        };
        script.wind = [](float t) {
            return Along(kWind, t) + std::clamp(t - 184.0f, 0.0f, 7.0f);
        };
    }
    Walk walk(sounds, materials, std::move(script));
    const float dt = static_cast<float>(kMixBlockFrames) / static_cast<float>(kMixSampleRate);
    using Clock = std::chrono::steady_clock;
    std::vector<double> times;
    Clock::time_point start;
    const auto finish = [&] {
        const auto elapsed = Clock::now() - start;
        times.push_back(std::chrono::duration<double, std::micro>(elapsed).count());
    };
    const double duration = route == "--body" ? kComparisonSeconds
                            : listening       ? kListeningSeconds
                                              : kSeconds;
    const auto samples = RenderOffline(sounds, duration, [&](double t) {
        if (t > 0)
            finish();
        if (route == "--body")
            walk.CompareBody(t);
        else
            walk.Frame(static_cast<float>(t), dt);
        start = Clock::now();
    });
    finish();
    std::ranges::sort(times);
    const auto windows = WindowLoudness(samples, 2, 5 * kMixSampleRate, kMixSampleRate / 4);
    TruePeakFilter left, right;
    float peak = 0;
    for (std::size_t i = 0; i + 1 < samples.size(); i += 2)
        peak = std::max({peak, left.Process(samples[i]), right.Process(samples[i + 1])});
    for (std::size_t i = 0; i < TruePeakFilter::kDelay; ++i)
        peak = std::max({peak, left.Process(0), right.Process(0)});
    std::cout << "# update and mix per block (us) median " << times[times.size() / 2] << " p99 "
              << times[times.size() * 99 / 100] << " max " << times.back() << "\n# integrated LUFS "
              << IntegratedLoudness(samples, 2) << " loudest 5s LUFS "
              << *std::ranges::max_element(windows) << " dBTP " << GainToDb(peak) << '\n';
    for (const auto& name : walk.Gaps().MissingEvents())
        std::cout << "# missing event " << name << '\n';
    for (const auto& name : walk.Gaps().UnknownMaterials())
        std::cout << "# unknown material " << name << '\n';
    for (const auto& name : walk.Gaps().AwaitedRecordings())
        std::cout << "# no recording " << name << '\n';
    return WriteWav(output, samples) ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view route = argc == 5 ? argv[4] : "";
    if (argc != 4 && route != "--listening" && route != "--body") {
        std::cerr << "usage: soundscape_render <game root> <head filter file> <output.wav> "
                     "[--listening|--body]\n";
        return 2;
    }
    try {
        return Render(std::string(argv[1]) + "/", argv[2], argv[3], route);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
