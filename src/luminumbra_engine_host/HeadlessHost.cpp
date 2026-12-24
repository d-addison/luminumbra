// Engine-only headless host. It starts the terrain, wind, weather and physics
// services from a data root that holds no game content, and links no game code
// (see luminumbra_engine_headless in src/luminumbra_common/CMakeLists.txt).
//
//   luminumbra_engine_headless <data-root> <preset.json> [ticks]
//
// Prints one line that is identical for every run of the same inputs.

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <bit>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

namespace {

constexpr int kSeed = 79;
constexpr int kRadius = 1;

std::uint64_t Fold(std::uint64_t hash, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        hash = (hash ^ ((value >> shift) & 0xffu)) * 1099511628211ull;
    return hash;
}

int Run(const char* data_root, const char* preset_path, std::uint64_t ticks) {
    namespace Fs = Luminumbra::Filesystem;
    const auto preset = Luminumbra::world::LoadTerrainPreset(Fs::PathFromUtf8(preset_path),
                                                             Fs::PathFromUtf8(data_root));
    if (!preset.ok) {
        for (const auto& error : preset.errors)
            std::fprintf(stderr, "engine host: %s\n", error.c_str());
        return 2;
    }

    Luminumbra::JobSystem jobs;
    jobs.startup(2);
    Luminumbra::Systems::PhysicsSystem physics;
    physics.startup();
    std::size_t chunks = 0;
    std::uint64_t terrain = 14695981039346656037ull;
    std::string wind_hash, weather_hash;
    {
        Luminumbra::Systems::SHIELD_WorldSystem world(&jobs, nullptr, preset.params, kSeed);
        std::vector<Luminumbra::IVec3> coords;
        for (int x = -kRadius; x <= kRadius; ++x)
            for (int z = -kRadius; z <= kRadius; ++z)
                coords.emplace_back(x, 0, z);
        world.dispatch_generation_jobs(coords);
        world.wait_for_streaming_jobs();
        for (const auto& coord : coords) {
            const auto chunk = world.find_streamed_chunk(coord);
            if (!chunk || chunk->sdf_data.empty())
                continue;
            ++chunks;
            for (const float value : chunk->sdf_data)
                terrain = Fold(terrain, std::bit_cast<std::uint32_t>(value));
        }

        Luminumbra::Systems::WindFieldSystem wind(kSeed);
        Luminumbra::Systems::WeatherSystem weather(kSeed);
        const Luminumbra::Vec3 anchor(8.0f);
        for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
            wind.Update(tick, anchor);
            weather.Update(tick, anchor, &wind);
            physics.update(1.0f / 60.0f);
        }
        wind_hash = wind.ComputeWindSubHash();
        weather_hash = weather.ComputeWeatherSubHash();
    }
    physics.shutdown();
    jobs.shutdown();

    const std::size_t expected = (2 * kRadius + 1) * (2 * kRadius + 1);
    if (chunks != expected) {
        std::fprintf(stderr, "engine host: generated %zu of %zu chunks\n", chunks, expected);
        return 3;
    }
    std::printf("engine-only ok preset=%s chunks=%zu ticks=%llu terrain=%016llx wind=%s weather=%s\n",
                preset.preset_content_hash.c_str(),
                chunks,
                static_cast<unsigned long long>(ticks),
                static_cast<unsigned long long>(terrain),
                wind_hash.c_str(),
                weather_hash.c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t ticks = 60;
    if (argc == 4) {
        const char* end = argv[3] + std::strlen(argv[3]);
        const auto parsed = std::from_chars(argv[3], end, ticks);
        if (parsed.ec != std::errc{} || parsed.ptr != end || ticks > 100000)
            argc = 0;
    }
    if (argc != 3 && argc != 4) {
        std::fprintf(stderr,
                     "usage: luminumbra_engine_headless <data-root> <preset.json> [ticks]\n");
        return 64;
    }
    try {
        return Run(argv[1], argv[2], ticks);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "engine host: %s\n", error.what());
        return 1;
    }
}
