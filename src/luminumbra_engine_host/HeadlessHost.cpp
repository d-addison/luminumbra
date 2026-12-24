// Engine-only headless host. It starts the terrain, wind, weather and physics
// services from a data root that holds no game content, and links no game code
// (see luminumbra_engine_headless in src/luminumbra_common/CMakeLists.txt).
// test/sdk/engine_consumer builds this same file from the installed package, so it
// may include only the public header and the standard library.
//
//   luminumbra_engine_headless <data-root> <preset.json> [ticks [game-config.json]]
//
// Prints one line that is identical for every run of the same inputs. A game
// configuration adds its hash to that line.

#include <luminumbra/engine/EngineHost.h>

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

std::filesystem::path Utf8Path(const char* text) {
    return std::filesystem::path(std::u8string(text, text + std::strlen(text)));
}

int Run(const char* data_root,
        const char* preset_path,
        std::uint64_t ticks,
        const char* game_config) {
    luminumbra::engine::EngineConfig config;
    config.content_root = Utf8Path(data_root);
    config.preset = Utf8Path(preset_path);
    config.seed = 79;
    if (game_config)
        config.game_config = Utf8Path(game_config);
    luminumbra::engine::EngineHost host(config);
    while (host.tick_count() < ticks)
        host.tick();
    const auto state = host.state();
    std::printf(
        "engine-only ok preset=%s chunks=%zu ticks=%llu terrain=%016llx wind=%s weather=%s%s%s\n",
        state.preset_hash.c_str(),
        state.chunks,
        static_cast<unsigned long long>(host.tick_count()),
        static_cast<unsigned long long>(state.terrain_hash),
        state.wind_hash.c_str(),
        state.weather_hash.c_str(),
        game_config ? " config=" : "",
        game_config ? state.config_hash.c_str() : "");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t ticks = 60;
    if (argc == 4 || argc == 5) {
        const char* end = argv[3] + std::strlen(argv[3]);
        const auto parsed = std::from_chars(argv[3], end, ticks);
        if (parsed.ec != std::errc{} || parsed.ptr != end || ticks > 100000)
            argc = 0;
    }
    if (argc < 3 || argc > 5) {
        std::fprintf(stderr,
                     "usage: luminumbra_engine_headless <data-root> <preset.json> "
                     "[ticks [game-config.json]]\n");
        return 64;
    }
    try {
        return Run(argv[1], argv[2], ticks, argc == 5 ? argv[4] : nullptr);
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "engine host: %s\n", error.what());
        return 2;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "engine host: %s\n", error.what());
        return 1;
    }
}
