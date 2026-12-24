#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#if defined(_WIN32)
#if defined(LUMINUMBRA_ENGINE_HOST_BUILD)
#define LUMINUMBRA_ENGINE_API __declspec(dllexport)
#else
#define LUMINUMBRA_ENGINE_API __declspec(dllimport)
#endif
#else
#define LUMINUMBRA_ENGINE_API
#endif

namespace luminumbra::engine {

struct EngineConfig {
    std::filesystem::path content_root;
    std::filesystem::path preset;
    int seed = 0;
    // The host generates every chunk column within this distance of the origin, at most 8.
    int chunk_radius = 1;
    // Optional game package. game_config has the systems.json shape and changes only what it
    // names. The folder is below content_root and is part of the preset identity.
    std::filesystem::path game_config;
    std::string structures_folder = "common/structures";
};

struct EngineState {
    std::string preset_hash;
    std::size_t chunks = 0;
    std::uint64_t terrain_hash = 0;
    std::string wind_hash;
    std::string weather_hash;
    std::string config_hash; // simulation settings, including the game package
};

// Runs terrain, wind, weather and physics without a game, a window or a save. Content that
// needs game rules (species, plants, creatures) is refused. Use on the creating thread with a
// compatible C++ runtime. Rejected input throws std::invalid_argument; other failures throw
// std::runtime_error.
class EngineHost final {
public:
    LUMINUMBRA_ENGINE_API explicit EngineHost(const EngineConfig& config);
    LUMINUMBRA_ENGINE_API ~EngineHost();
    EngineHost(const EngineHost&) = delete;
    EngineHost& operator=(const EngineHost&) = delete;
    EngineHost(EngineHost&&) = delete;
    EngineHost& operator=(EngineHost&&) = delete;

    // Advance exactly one fixed simulation tick.
    LUMINUMBRA_ENGINE_API void tick();
    [[nodiscard]] LUMINUMBRA_ENGINE_API std::uint64_t tick_count() const noexcept;
    [[nodiscard]] LUMINUMBRA_ENGINE_API EngineState state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace luminumbra::engine

#undef LUMINUMBRA_ENGINE_API
