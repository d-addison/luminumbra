// Renders a scripted walk through the real sound engine without a device: the world's
// request functions, the mixer with the shipped events, and the acoustic spatializer.
// Usage: soundscape_render <game root> <head filter file> <output.wav>
// Prints every request that starts, for the time list.

#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticPaths.h"
#include "audio/AcousticSpatializer.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundFileDecoder.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "soundscape_walk.h"

#include <bit>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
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

int Render(const std::string& root, const std::string& filters, const std::string& output) {
    std::ifstream events(root + "data/audio/sound_events.json");
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(events), {}));
    config.decoder = MakeSoundFileDecoder(root);
    config.seed = 20'261'224;
    const auto materials = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        root + "data/common/physical_materials.json");
    const auto surfaces = MakeAcousticSurfaces(
        AcousticMaterialTable::LoadFile(root + "data/audio/acoustic_materials.json"));

    BlockWorld world = MakeWorld();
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
    Walk walk(sounds, materials, std::move(script));
    const float dt = static_cast<float>(kMixBlockFrames) / static_cast<float>(kMixSampleRate);
    const auto samples =
        RenderOffline(sounds, kSeconds, [&](double t) { walk.Frame(static_cast<float>(t), dt); });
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
    if (argc != 4) {
        std::cerr << "usage: soundscape_render <game root> <head filter file> <output.wav>\n";
        return 2;
    }
    try {
        return Render(std::string(argv[1]) + "/", argv[2], argv[3]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
