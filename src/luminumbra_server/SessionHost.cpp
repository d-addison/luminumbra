#include "SessionHost.h"

#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/net/DiscoveryHost.h"
#include "luminumbra_common/net/DiscoverySocket.h"
#include "luminumbra_common/net/LockstepSession.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <memory>
#include <utility>

namespace Luminumbra::Server {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kTick = std::chrono::nanoseconds(1'000'000'000 / 30);

Net::HelloMsg HelloFrom(const world::GameSession& session) {
    const auto& world = session.GetMetadata();
    Net::HelloMsg hello;
    hello.protocol_version = Net::kSessionDiscoveryProtocol;
    hello.seed = std::strtoull(world.seed.c_str(), nullptr, 10);
    hello.preset = world.worldType;
    hello.protocol.rock_kit = session.RockKitDigest();
    hello.protocol.packages = session.PackageIdentities();
    hello.system_config_identity = session.SystemConfigIdentity();
    hello.preset_content_hash = session.PresetContentHash();
    return hello;
}
} // namespace

SessionHost::~SessionHost() {
    Stop();
}

bool SessionHost::Start(SessionHostConfig config) {
    if (Busy())
        return false;
    if (m_thread.joinable())
        m_thread.join();
    if (!config.world.session_host)
        config.world.session_host.emplace();
    m_stop = false;
    m_status = {};
    m_status.state = SessionHostState::Starting;
    try {
        m_thread = std::thread([this, config = std::move(config)]() mutable {
            try {
                Run(std::move(config));
            } catch (const std::exception& error) {
                Fail(error.what());
            }
        });
    } catch (const std::exception& error) {
        Fail(error.what());
        return false;
    }
    return true;
}

void SessionHost::RequestStop() {
    m_stop = true;
    const std::lock_guard lock(m_mutex);
    if (m_status.state == SessionHostState::Starting || m_status.state == SessionHostState::Running)
        m_status.state = SessionHostState::Stopping;
}

void SessionHost::Stop() {
    RequestStop();
    if (m_thread.joinable())
        m_thread.join();
}

SessionHostStatus SessionHost::status() const {
    const std::lock_guard lock(m_mutex);
    return m_status;
}

bool SessionHost::Busy() const {
    const auto state = status().state;
    return state != SessionHostState::Stopped && state != SessionHostState::Failed;
}

void SessionHost::Fail(std::string error) {
    LUMINUMBRA_CORE_ERROR("Session host: {}", error);
    const std::lock_guard lock(m_mutex);
    m_status.state = SessionHostState::Failed;
    m_status.error = std::move(error);
}

void SessionHost::Run(SessionHostConfig config) {
    if (!config.world.session_host)
        return Fail("The world is not set up for guests");
    const auto limits = *config.world.session_host;
    // Listens before the boot, so that a taken port is known at once.
    Net::TcpListener listener;
    const auto listen = [&](std::uint16_t port) {
        return listener.Listen(port, static_cast<int>(limits.connections), config.address);
    };
    if (!listen(config.port) && !(config.any_port && config.port != 0 && listen(0)))
        return Fail("Port " + std::to_string(config.port) + " cannot be opened. It may be in use.");
    if (config.port != 0 && listener.port() != config.port)
        LUMINUMBRA_CORE_WARN("Session host: port {} is in use, so players join at port {}.",
                             config.port,
                             listener.port());
    ServerWorldRunner runner(std::move(config.world));
    if (!runner.Boot())
        return Fail(runner.GetBootError());

    Net::DiscoveryHost discovery;
    std::string discovery_error;
    if (!config.server_name.empty()) {
        Net::DiscoveryHostConfig announce;
        announce.name = config.server_name;
        announce.world = runner.Session()->GetMetadata().name;
        announce.listener.port = listener.port();
        announce.listener.address = Net::ParseIpv4Address(config.address).value_or(Net::kIpv4Any);
        announce.announce_lan = true;
        announce.lan_port = config.lan_port;
        discovery_error = discovery.Start(std::move(announce), Net::DiscoveryNowMs());
        if (!discovery_error.empty())
            LUMINUMBRA_CORE_WARN("Session host is not announced: {}", discovery_error);
    }
    {
        const auto& world = runner.Session()->GetMetadata();
        const std::lock_guard lock(m_mutex);
        if (m_status.state == SessionHostState::Starting)
            m_status.state = SessionHostState::Running;
        m_status.port = listener.port();
        m_status.world_id = world.worldId;
        m_status.seed = std::strtoull(world.seed.c_str(), nullptr, 10);
        m_status.preset = world.worldType;
        m_status.error = std::move(discovery_error);
    }

    ServerTickReport last;
    auto due = Clock::now();
    while (!m_stop && !last.region_fault) {
        while (auto accepted = listener.AcceptOne(Net::kMaxSessionJoinRequestBytes)) {
            std::shared_ptr<Net::ILockstepTransport> link = std::move(accepted);
            if (!runner.AddPlayer(link))
                link->Close();
        }
        if (discovery.Active())
            discovery.Poll(runner.SessionPopulation(),
                           Net::PublicIdentity(HelloFrom(*runner.Session())),
                           Net::DiscoveryNowMs());
        const auto started = Clock::now();
        last = runner.RunFixedTicks(1);
        const auto ended = Clock::now();
        const auto in_world = runner.SessionStatus().in_world;
        {
            const std::lock_guard lock(m_mutex);
            m_status.players = in_world;
            m_status.ticks = runner.TickCount();
        }
        // A late host does not hurry to catch up, and lets a joining player do so.
        due = std::max(due + kTick, ended - kTick);
        std::this_thread::sleep_until(
            std::max(due,
                     ended + Net::SessionJoinPause(
                                 runner.SessionStatus().joining, ended - due, ended - started)));
    }
    discovery.Stop();
    listener.Close();
    runner.DrainAutosave(last);
    const auto shutdown = runner.Shutdown();
    const bool faulted = last.region_fault || shutdown.fault_message.has_value();
    if (faulted)
        Fail(last.region_fault ? last.region_fault_message : *shutdown.fault_message);
    else if (shutdown.save_failed)
        Fail("The world could not be saved. The last committed save was kept.");
    const std::lock_guard lock(m_mutex);
    m_status.save_failed = shutdown.save_failed;
    m_status.players = 0;
    if (!faulted && !shutdown.save_failed)
        m_status.state = SessionHostState::Stopped;
}

} // namespace Luminumbra::Server
