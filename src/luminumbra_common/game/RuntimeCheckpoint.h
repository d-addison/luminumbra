#pragma once

#include "../net/ProtocolNegotiation.h"
#include "../net/SessionJoin.h"
#include "../world/GameSession.h"
#include "../world/PlayerAvatar.h"
#include "../world/SessionModule.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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
    // For an owner that steps the world itself. This object still holds the scratch
    // directory, so destroy it after the session. The avatars must be bound again.
    std::unique_ptr<GameSession> ReleaseSession() {
        return std::move(m_session);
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
    static constexpr std::uint32_t kVersion = 4;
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

    // Equal for two sessions that can exchange checkpoints: the same build, content,
    // configuration and modules. Register every module first. Throws like Capture's checks.
    [[nodiscard]] static std::uint64_t Fingerprint(const GameSession& session);
    // As if this world ran in another build.
    [[nodiscard]] static std::uint64_t Fingerprint(const GameSession& session,
                                                   const Net::SessionProtocol& build);

    ~RuntimeCheckpoint();
    RuntimeCheckpoint(const RuntimeCheckpoint&) = delete;
    RuntimeCheckpoint& operator=(const RuntimeCheckpoint&) = delete;

private:
    RuntimeCheckpoint();
    struct FrozenRuntime;
    std::unique_ptr<FrozenRuntime> m_frozen;
    static std::string Configuration(const GameSession& session);
    static std::string Configuration(const GameSession& session, const Net::SessionProtocol& build);
    // Why a checkpoint with this configuration cannot start here, or nothing when it can. Names
    // the components when they are the only difference.
    static std::string ConfigurationRefusal(std::string_view theirs, const GameSession& session);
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

// Supplies SessionJoinHostHooks::checkpoint. Captures on the calling simulation thread and
// encodes on its own worker, one checkpoint at a time. Destroy it before the session.
class RuntimeCheckpointSource {
public:
    explicit RuntimeCheckpointSource(GameSession& host, RuntimeCheckpointLimits limits = {});
    ~RuntimeCheckpointSource();
    RuntimeCheckpointSource(const RuntimeCheckpointSource&) = delete;
    RuntimeCheckpointSource& operator=(const RuntimeCheckpointSource&) = delete;

    // Call between ticks. Work in flight at a boundary or a changed cold generation makes a
    // try fail; a few tries in a row may do so before the result is Failed.
    [[nodiscard]] Net::JoinWork Poll(Net::JoinCheckpoint& output);
    // Of the last capture or encode that finished: Poll returned Ready or Failed for it. It is
    // empty until then and is replaced only on the calling thread, after the worker has
    // stopped, so it is safe to read at any time between Poll calls.
    [[nodiscard]] const RuntimeCheckpointReport& report() const {
        return m_published;
    }

private:
    static constexpr unsigned kTries = 5;
    [[nodiscard]] Net::JoinWork Retry();

    GameSession& m_host;
    RuntimeCheckpointLimits m_limits;
    unsigned m_failures = 0;
    // The worker fills this while it encodes. Nothing else reads it until the worker is joined.
    RuntimeCheckpointReport m_report;
    RuntimeCheckpointReport m_published;
    std::unique_ptr<RuntimeCheckpoint> m_frozen;
    // Written by the worker before m_done, read after it.
    std::string m_bytes;
    bool m_encoded = false;
    std::atomic<bool> m_done{false};
    std::jthread m_worker;
};

} // namespace Luminumbra::world
