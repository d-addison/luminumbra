#pragma once

#include "../world/GameSession.h"
#include "../world/PlayerAvatar.h"
#include "../world/SessionModule.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

struct RuntimeCheckpointLimits {
    static constexpr std::size_t kMaxBytes = 128u * 1024u * 1024u;
    static constexpr std::size_t kMaxChunks = 8192;
    std::size_t bytes = kMaxBytes;
    std::size_t chunks = kMaxChunks;
    // Cooperative owner-thread deadline checked between owners and chunks.
    std::chrono::milliseconds capture_time{1000};
};

struct RuntimeCheckpointReport {
    std::string error;
    std::uint64_t tick = 0;
    std::size_t chunks = 0;
    std::size_t captured_bytes = 0;
    std::size_t transfer_bytes = 0;
    std::chrono::microseconds elapsed{};
    std::string authority_hash;
    // Session state that exists but does not travel: modules with commands only and no
    // codec, and the script state. No fixed tick reads either one.
    std::vector<std::string> not_captured;
};

// The scratch directory backs cold reads until the isolated session shuts down.
// Keep the roster at a stable address for the physics continuation binding.
class RestoredCheckpointWorld {
public:
    ~RestoredCheckpointWorld();
    RestoredCheckpointWorld(const RestoredCheckpointWorld&) = delete;
    RestoredCheckpointWorld& operator=(const RestoredCheckpointWorld&) = delete;

    GameSession& session() {
        return *m_session;
    }
    std::vector<World::PlayerAvatar>& avatars() {
        return m_avatars;
    }

private:
    friend class RuntimeCheckpoint;
    RestoredCheckpointWorld() = default;
    std::filesystem::path m_directory;
    std::vector<World::PlayerAvatar> m_avatars;
    std::unique_ptr<GameSession> m_session;
};

// Fixed-tick regional authority. The host lends its state only to Capture.
// Encode may run on a worker while the host continues. It owns all live
// inputs and refuses if a required cold generation changed in the meantime.
class RuntimeCheckpoint {
public:
    static constexpr std::uint32_t kVersion = 2;
    [[nodiscard]] static std::unique_ptr<RuntimeCheckpoint> Capture(
        GameSession& host, RuntimeCheckpointReport& report, RuntimeCheckpointLimits limits = {});
    // The output is replaced only after every owner and the final digest succeed.
    [[nodiscard]] bool Encode(std::string& output,
                              RuntimeCheckpointReport& report,
                              const std::stop_token& stop = {}) const;

    // Supply a fresh, paused transient world with matching content/configuration
    // and owner continuation enabled, and register the same modules first. No callbacks, jobs or
    // paths travel on wire. The caller's scratch parent must already exist. Never adopts into a
    // host.
    [[nodiscard]] static std::unique_ptr<RestoredCheckpointWorld>
    Restore(std::string_view bytes,
            std::unique_ptr<GameSession> candidate,
            const std::filesystem::path& scratch_parent,
            RuntimeCheckpointReport& report,
            const std::stop_token& stop = {});

    ~RuntimeCheckpoint();
    RuntimeCheckpoint(const RuntimeCheckpoint&) = delete;
    RuntimeCheckpoint& operator=(const RuntimeCheckpoint&) = delete;

private:
    RuntimeCheckpoint();
    struct FrozenRuntime;
    std::unique_ptr<FrozenRuntime> m_frozen;
    static std::string Configuration(const GameSession& session);
    static bool Boundary(const GameSession& session);
    struct ModuleSlot {
        std::string owner;
        SessionModuleState codec;
        std::string schedule;
    };
    static std::vector<ModuleSlot> Modules(const GameSession& session,
                                           std::vector<std::string>& not_captured);
    static std::string CaptureEnergy(const GameSession& session);
};

} // namespace Luminumbra::world
