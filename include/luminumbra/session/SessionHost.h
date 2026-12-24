#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#if defined(_WIN32)
#if defined(LUMINUMBRA_SESSION_BUILD)
#define LUMINUMBRA_SESSION_API __declspec(dllexport)
#else
#define LUMINUMBRA_SESSION_API __declspec(dllimport)
#endif
#else
#define LUMINUMBRA_SESSION_API
#endif

namespace luminumbra::session {

struct SessionPaths {
    std::filesystem::path content_root;
    std::filesystem::path save_root;
    // Optional game package. game_config has the systems.json shape and changes only what it
    // names. The folders are below content_root/data and are part of a world's identity.
    std::filesystem::path game_config;
    std::string structures_folder = "common/structures";
    std::string species_folder = "common/creatures/species";
};

struct NewWorld {
    std::string name;
    std::string seed;
    std::string preset = "default";
};

struct WorldId {
    std::string value;
};

// Owns one headless GameSession, including its registry and worker pool. Use on the
// creating thread with a compatible C++ runtime. Open, tick, capture and save failures
// throw exceptions. Destruction drains workers without writing a save.
class SessionHost final {
public:
    LUMINUMBRA_SESSION_API SessionHost(const SessionPaths& paths, const NewWorld& world);
    LUMINUMBRA_SESSION_API SessionHost(const SessionPaths& paths, const WorldId& saved);
    LUMINUMBRA_SESSION_API ~SessionHost();
    SessionHost(const SessionHost&) = delete;
    SessionHost& operator=(const SessionHost&) = delete;
    SessionHost(SessionHost&&) = delete;
    SessionHost& operator=(SessionHost&&) = delete;

    [[nodiscard]] LUMINUMBRA_SESSION_API WorldId world_id() const;
    [[nodiscard]] LUMINUMBRA_SESSION_API std::uint64_t tick_count() const noexcept;
    // Advance exactly one fixed simulation tick.
    LUMINUMBRA_SESSION_API void tick();
    [[nodiscard]] LUMINUMBRA_SESSION_API std::string world_hash() const;
    LUMINUMBRA_SESSION_API void save();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace luminumbra::session

#undef LUMINUMBRA_SESSION_API
