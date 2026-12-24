#pragma once

#include "ModeIncludes.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <ratio>
#include <string>
#include <thread>
#include <vector>

#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_common/net/ServerDiscovery.h"

// Optional transports establish the connection separately (30 s). Admission time
// is local 30 Hz steady-clock time, never callback, replication or simulation ticks.
inline bool AwaitReplicationAdmission(Luminumbra::Net::AdmittedReplicationTransport& transport,
                                      void (*run_callbacks)()) {
    const auto started = std::chrono::steady_clock::now();
    transport.Begin(0);
    while (!transport.admission().admitted() && !transport.admission().failed()) {
        run_callbacks();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto ticks = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::duration<std::int64_t, std::ratio<1, 30>>>(
                elapsed)
                .count());
        transport.PumpAdmission(ticks);
        if (!transport.admission().admitted() && !transport.admission().failed())
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (transport.admission().failed()) {
        LUMINUMBRA_CORE_ERROR("replication admission failed: {}", transport.admission().reason());
        return false;
    }
    return true;
}

struct RuntimeTcpClientSlot {
    std::uint32_t client_id = 0;
    std::unique_ptr<Luminumbra::Net::TcpTransport> transport;
    bool accepted = false; // Retain admission history after departure.
    std::uint64_t joined_tick = 0;
    std::uint64_t left_tick = 0;
    std::uint32_t last_ack = 0;
    float initial_x = 0.0f;
};

class RuntimeTcpHost {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kHelloTimeout{10};
    // Preserve the previous maximum slot count independently of the selected port.
    static constexpr std::uint32_t kMaxClients = 65535;

    bool Listen(const ServerCliOptions& options, std::uint32_t clients);
    [[nodiscard]] std::uint16_t port() const {
        return m_listener.port();
    }
    [[nodiscard]] nlohmann::json Endpoint() const;
    [[nodiscard]] std::size_t pending_count() const {
        return m_pending.size();
    }
    std::vector<RuntimeTcpClientSlot>& slots() {
        return m_slots;
    }
    // What Poll would do with the next player. Discovery publishes this.
    [[nodiscard]] Luminumbra::Net::ServerPopulation Population() const;

    // Pump replication first so a FIN and a reconnect in one tick release the old id first.
    std::uint32_t Prune(Luminumbra::Net::ReplicationServer& server,
                        std::uint64_t tick,
                        const std::function<void(std::uint32_t)>& stop);
    [[nodiscard]] std::vector<RuntimeTcpClientSlot*> Poll(const Luminumbra::Net::HelloMsg& expected,
                                                          std::uint64_t tick,
                                                          Clock::time_point now = Clock::now());

private:
    struct Pending {
        std::unique_ptr<Luminumbra::Net::TcpTransport> transport;
        Clock::time_point deadline{};
    };

    Luminumbra::Net::TcpListener m_listener;
    std::string m_host;
    std::vector<RuntimeTcpClientSlot> m_slots;
    std::deque<Pending> m_pending;
};

Luminumbra::Server::ServerWorldRunnerConfig RunnerConfigFrom(const ServerCliOptions& options);
std::string ScheduledWorkloadRefusal(const ServerCliOptions& options);
std::string ScheduledWorkloadRefusal(const ServerCliOptions& options,
                                     const Luminumbra::Replay::ReplayHeader& header);
// Refuses invalid or unmatched identities before playback can create a world.
std::optional<Luminumbra::Server::ServerWorldRunnerConfig>
ReplayRunnerConfigFrom(const ServerCliOptions& options,
                       const Luminumbra::Replay::ReplayHeader& header,
                       Luminumbra::Replay::ConfigurationRefusal* refusal = nullptr);
std::uint32_t ExpectedNetworkClients(const ServerCliOptions& options);
std::uint32_t LocalNetworkPlayerId(const ServerCliOptions& options);
bool ResolveNetworkClientPort(std::uint16_t base_port,
                              std::uint32_t client_id,
                              std::uint16_t& out_port);
Luminumbra::Net::HelloMsg RuntimeHelloFrom(const ServerCliOptions& options);
void CloseRuntimeTcpSlot(RuntimeTcpClientSlot& slot);
