#pragma once

// A joinable world inside another program. It runs on its own thread and shares nothing with
// its owner, whose player joins it over a link like everybody else.

#include "ServerWorldRunner.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace Luminumbra::Server {

// Where a hosted world listens unless it is told otherwise. Returning players look for it here.
inline constexpr std::uint16_t kSessionPort = 24642;

struct SessionHostConfig {
    // Names the new world, or an existing one that an earlier host saved. session_host holds
    // the limits. Start fills in defaults when it is empty.
    ServerWorldRunnerConfig world;
    std::string address = "0.0.0.0";
    // Zero takes a free one.
    std::uint16_t port = 0;
    // Takes a free one when `port` is in use.
    bool any_port = false;
    // Shown to players who search the local network. Empty keeps the world out of their list.
    std::string server_name;
    std::uint16_t lan_port = Net::kLanDiscoveryPort;
};

enum class SessionHostState {
    Stopped,
    Starting,
    Running,
    // Saves and closes.
    Stopping,
    Failed
};

struct SessionHostStatus {
    SessionHostState state = SessionHostState::Stopped;
    // Set while Running.
    std::uint16_t port = 0;
    std::string world_id;
    std::uint64_t seed = 0;
    std::string preset;
    std::size_t players = 0;
    std::uint64_t ticks = 0;
    // Why it failed, or why the local network does not see it.
    std::string error;
    bool save_failed = false;
};

class SessionHost {
public:
    SessionHost() = default;
    ~SessionHost();
    SessionHost(const SessionHost&) = delete;
    SessionHost& operator=(const SessionHost&) = delete;

    // Returns at once. The world takes seconds to start. False while an earlier one runs.
    bool Start(SessionHostConfig config);
    // Asks the thread to save and stop. The state then becomes Stopped or Failed.
    void RequestStop();
    // The same, and waits for it.
    void Stop();
    [[nodiscard]] SessionHostStatus status() const;
    [[nodiscard]] bool Busy() const;

private:
    void Run(SessionHostConfig config);
    void Fail(std::string error);

    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    mutable std::mutex m_mutex;
    SessionHostStatus m_status;
};

} // namespace Luminumbra::Server
