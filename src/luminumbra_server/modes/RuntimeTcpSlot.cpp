#include "JsonArtifact.h"
#include "RuntimeTcpHost.h"
#include "core/Profiler.h"
#include "luminumbra_common/ai/DistantPolicy.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace {

// Bound both new socket work and retained incomplete Hellos independently of player slots.
constexpr std::size_t kAcceptsPerPoll = 8;
constexpr std::size_t kPendingLimit = 32;

} // namespace

bool RuntimeTcpHost::Listen(const ServerCliOptions& options, std::uint32_t clients) {
    if (!clients || clients > kMaxClients || m_listener.IsListening())
        return false;
    const auto backlog = std::max(static_cast<int>(clients), static_cast<int>(kPendingLimit));
    // An address must bind successfully before it can be advertised to other machines.
    if (!m_listener.Listen(options.port, backlog, options.host) || !port()) {
        LUMINUMBRA_CORE_ERROR("net-host: cannot listen on TCP {}:{}", options.host, options.port);
        return false;
    }
    // The endpoint record needs an address that a client can dial.
    m_host = options.host == "0.0.0.0" ? "127.0.0.1" : options.host;
    m_slots.resize(clients);
    std::uint32_t id = 0;
    for (auto& slot : m_slots)
        slot.client_id = ++id;

    // Publish while the listener is live, including when the OS selected the port.
    LUMINUMBRA_CORE_INFO("net-host: listening on TCP {}:{} for {} clients{}",
                         options.host,
                         port(),
                         clients,
                         options.host.starts_with("127.")
                             ? " on this computer only (--host 0.0.0.0 accepts other computers)"
                             : "");
    if (options.artifact_path.empty())
        return true;
    const std::filesystem::path path(options.artifact_path);
    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path);
    const nlohmann::json discovery{
        {"schema", "luminumbra.tcp_listener.v1"},
        {"endpoint", Endpoint()},
    };
    return Luminumbra::Server::WriteJsonArtifact(out, discovery, options.artifact_path);
}

nlohmann::json RuntimeTcpHost::Endpoint() const {
    return {{"transport", "tcp"}, {"host", m_host}, {"port", port()}};
}

std::vector<RuntimeTcpClientSlot*> RuntimeTcpHost::Poll(const Luminumbra::Net::HelloMsg& expected,
                                                        std::uint64_t tick,
                                                        Clock::time_point now) {
    LUMIN_PROFILE_ZONE_N("TCP admission poll");
    std::vector<RuntimeTcpClientSlot*> joined;
    // Matching identities have the same encoded length. Allow room for mismatch diagnostics
    // without granting an unauthenticated peer the full replication frame budget. A peer with
    // the most packages must still hear which one differs.
    using luminumbra::mods::PackageIdentity;
    constexpr std::size_t kPackageListBytes =
        PackageIdentity::kMaxCount * (4 + PackageIdentity::kMaxIdBytes + 8);
    const auto limit = std::max<std::size_t>(4096 + kPackageListBytes,
                                             Luminumbra::Net::EncodeHello(expected).size());
    for (std::size_t i = 0; i < kAcceptsPerPoll; ++i) {
        auto transport = m_listener.AcceptOne(limit);
        if (!transport)
            break;
        m_pending.push_back({std::move(transport), now + kHelloTimeout});
    }

    for (auto& pending : m_pending) {
        const auto step = pending.gate ? Admit(pending, now) : Greet(pending, expected, now);
        if (step == Step::Wait)
            continue;
        const auto claimed = pending.client_id;
        if (step == Step::Drop || !claimed || claimed > m_slots.size() ||
            m_slots[claimed - 1].transport) {
            pending.gate.reset();
            pending.transport.reset();
            continue;
        }
        auto& slot = m_slots[claimed - 1];
        slot.transport = std::move(pending.transport);
        slot.gate = std::move(pending.gate);
        slot.joined_tick = tick;
        slot.left_tick = 0;
        slot.last_ack = 0;
        slot.accepted = true;
        joined.push_back(&slot);
    }
    std::erase_if(m_pending, [](const Pending& pending) { return !pending.transport; });
    // Even a full pool of silent peers must leave a path for a fresh, complete Hello.
    while (m_pending.size() > kPendingLimit)
        m_pending.pop_front();
    return joined;
}

Luminumbra::Net::ServerPopulation RuntimeTcpHost::Population() const {
    const auto players = std::ranges::count_if(
        m_slots, [](const RuntimeTcpClientSlot& slot) { return slot.transport != nullptr; });
    // Only Poll fills a slot, and only for a remote connection, so none holds a bot. It gives a
    // vacant slot to any matching Hello and reserves none for a returning player.
    return {.players = static_cast<std::uint32_t>(players),
            .max_players = static_cast<std::uint32_t>(m_slots.size()),
            .bots = 0,
            .admission = Luminumbra::Net::ServerAdmission::AcceptingNew};
}

RuntimeTcpHost::Step RuntimeTcpHost::Greet(Pending& pending,
                                           const Luminumbra::Net::HelloMsg& expected,
                                           Clock::time_point now) {
    if (now >= pending.deadline) {
        LUMINUMBRA_CORE_WARN("net-host: Hello handshake deadline expired");
        return Step::Drop;
    }
    std::vector<std::uint8_t> frame;
    if (!pending.transport->TryReceiveFrame(frame))
        return pending.transport->IsPeerConnected() ? Step::Wait : Step::Drop;

    Luminumbra::Net::HelloMsg hello;
    if (!Luminumbra::Net::DecodeHello(frame, hello) ||
        Luminumbra::Net::EncodeHello(hello) != frame) {
        const auto problem = Luminumbra::Net::UnsupportedHelloVersion(frame);
        LUMINUMBRA_CORE_WARN("net-host: {}", problem.empty() ? "malformed Hello" : problem);
        return Step::Drop;
    }
    if (!Luminumbra::Net::HelloMatches(expected, hello)) {
        const auto verdict =
            Luminumbra::Net::NegotiateSessionProtocol(expected.protocol, hello.protocol);
        const std::string reason =
            !verdict.accepted ? verdict.reason
            : expected.preset_content_hash != hello.preset_content_hash
                ? luminumbra::ai::ContentMismatch(expected.preset_content_hash,
                                                  hello.preset_content_hash)
                : "incompatible session identity";
        LUMINUMBRA_CORE_WARN("net-host: {} for client {}", reason, hello.client_id);
        return Step::Drop;
    }
    pending.client_id = hello.client_id;
    if (!m_body)
        return Step::Join;
    if (!hello.client_id)
        return Step::Drop;
    auto local = expected;
    local.client_id = 0;
    pending.gate = std::make_unique<Luminumbra::Net::AdmittedReplicationTransport>(
        *pending.transport,
        Luminumbra::Net::ReplicationAdmissionRole::Host,
        std::move(local),
        hello.client_id);
    pending.gate->EnableBody(*m_body);
    pending.greeted = now;
    pending.gate->Begin(0);
    return Admit(pending, now);
}

// The admission gate has its own limit of kAdmissionTimeoutTicks steady 30 Hz ticks.
RuntimeTcpHost::Step RuntimeTcpHost::Admit(Pending& pending, Clock::time_point now) {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::duration<std::int64_t, std::ratio<1, 30>>>(
            now - pending.greeted);
    pending.gate->PumpAdmission(static_cast<std::uint64_t>(elapsed.count()));
    const auto& admission = pending.gate->admission();
    if (admission.body_ready())
        return Step::Join;
    if (!admission.failed() && pending.transport->IsPeerConnected())
        return Step::Wait;
    LUMINUMBRA_CORE_WARN(
        "net-host: client {} was not admitted: {}", pending.client_id, admission.reason());
    return Step::Drop;
}

std::uint32_t RuntimeTcpHost::Prune(Luminumbra::Net::ReplicationServer& server,
                                    std::uint64_t tick,
                                    const std::function<void(std::uint32_t)>& stop) {
    std::uint32_t left = 0;
    for (auto& slot : m_slots) {
        if (!slot.transport || slot.transport->IsPeerConnected())
            continue;
        slot.left_tick = tick;
        slot.last_ack = server.AckedSnapshotSeq(slot.client_id);
        stop(slot.client_id);
        server.RemoveClient(slot.client_id);
        CloseRuntimeTcpSlot(slot);
        ++left;
        LUMINUMBRA_CORE_INFO("net-host: client {} left at host tick {}", slot.client_id, tick);
    }
    return left;
}

void CloseRuntimeTcpSlot(RuntimeTcpClientSlot& slot) {
    slot.gate.reset();
    slot.transport.reset();
}
