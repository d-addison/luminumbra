#include "PlayTogether.h"

#include "luminumbra_common/world/WorldMetadata.h"

#include <random>
#include <utility>

namespace Luminumbra::Client {
namespace {
using namespace std::chrono_literals;
using Refusal = Net::SessionJoinRefusal;
using HostState = Server::SessionHostState;

constexpr auto kAddressPatience = 4s;
constexpr const char* kLoopback = "127.0.0.1";

std::string NumericSeed(const std::string& text) {
    if (text.empty())
        return std::to_string(std::random_device{}());
    return std::to_string(world::ResolveWorldSeed(text, world::kSeedConversionVersion));
}

// "192.168.1.20" and "192.168.1.20:24642", with spaces around it.
std::optional<Net::Ipv4Endpoint> ParseTypedAddress(std::string_view text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return std::nullopt;
    text = text.substr(first, text.find_last_not_of(" \t") - first + 1);
    if (text.find(':') != std::string_view::npos)
        return Net::ParseIpv4Endpoint(text);
    const auto address = Net::ParseIpv4Address(text);
    if (!address)
        return std::nullopt;
    return Net::Ipv4Endpoint{*address, Server::kSessionPort};
}
} // namespace

std::string DescribeVisitFailure(VisitFailure failure, Refusal refusal, std::string_view detail) {
    std::string text;
    switch (failure) {
        case VisitFailure::None:
            return {};
        case VisitFailure::Unreachable:
            return "Nobody answered at that address.";
        case VisitFailure::Lost:
            return "The connection to the host was lost and did not come back.";
        case VisitFailure::Local:
            text = "This game could not prepare the world.";
            break;
        case VisitFailure::Refused:
            switch (refusal) {
                case Refusal::Version:
                    return "The host runs another version of the game.";
                case Refusal::Full:
                    return "The world is full.";
                case Refusal::Credential:
                    return "The host does not remember you. You can join as a new player.";
                case Refusal::RockKit:
                    text = "Your rock content pack is not the one that the host uses.";
                    break;
                case Refusal::Package:
                    text = "Your mods are not the ones that the host uses.";
                    break;
                case Refusal::Incompatible:
                    text = "Your game files or settings are not the ones that the host uses.";
                    break;
                case Refusal::Unprotected:
                    return "You can join worlds on your local network only.";
                case Refusal::CheckpointUnavailable:
                    return "The host could not send its world. Try again.";
                case Refusal::HistoryExpired:
                    return "This computer or the connection is too slow to keep up with the host.";
                case Refusal::Diverged:
                    text = "Your copy of the world no longer matched the host's.";
                    break;
                default:
                    text = "The host ended the connection: ";
                    text += Net::DescribeSessionJoinRefusal(refusal);
                    text += '.';
                    break;
            }
            break;
    }
    if (!detail.empty()) {
        text += ' ';
        text += detail;
    }
    return text;
}

PlayTogether::PlayTogether(PlayTogetherConfig config)
    : m_config(std::move(config))
    , m_key(m_config.directory / "players" / "player.key")
    , m_visit(&m_key) {}

PlayTogether::~PlayTogether() {
    // The futures wait for their work.
    m_copy_stop.request_stop();
    m_ask_stop.request_stop();
}

void PlayTogether::SetCharacter(const std::string& id) {
    m_config.world.host_character = id;
    m_visit.SetCharacter(id);
}

bool PlayTogether::Refuse(std::string notice) {
    m_notice = std::move(notice);
    return false;
}

bool PlayTogether::Ready() {
    if (Busy())
        return false;
    m_notice.clear();
    m_hosting = false;
    return true;
}

bool PlayTogether::StartHost(Server::ServerWorldRunnerConfig world, std::string server_name) {
    world.save_root = m_config.directory;
    Server::SessionHostConfig host;
    host.world = std::move(world);
    host.address = m_config.listen;
    host.port = m_config.port;
    host.any_port = m_config.any_port;
    host.lan_port = m_config.lan_port;
    // A name that cannot be announced still hosts for typed addresses and this player.
    if (!Net::ValidDiscoveryText(server_name, Net::kMaxServerNameBytes))
        server_name = "Luminumbra world";
    host.server_name = std::move(server_name);
    if (!m_host.Start(std::move(host)))
        return Refuse("The world could not be started. " + m_host.status().error);
    m_hosting = true;
    m_host_starting = true;
    return true;
}

bool PlayTogether::HostNew(const std::string& name,
                           const std::string& seed,
                           const std::string& preset) {
    if (!Ready())
        return false;
    // Everybody nearby reads this name.
    if (!Net::ValidDiscoveryText(name, Net::kMaxWorldNameBytes))
        return Refuse("Give the world a name of up to 40 letters.");
    auto world = m_config.world;
    world.world_id.clear();
    world.world_name = name;
    world.seed = NumericSeed(seed);
    world.preset = preset.empty() ? "default" : preset;
    return StartHost(std::move(world), name);
}

bool PlayTogether::HostSaved(const std::string& world_id) {
    if (!Ready())
        return false;
    if (world_id.empty())
        return Refuse("Choose a world first.");
    auto world = m_config.world;
    world.world_id = world_id;
    return StartHost(std::move(world), "Luminumbra world");
}

bool PlayTogether::HostCopy(const std::string& world_id) {
    if (!Ready())
        return false;
    if (world_id.empty() || m_config.own_directory.empty())
        return Refuse("Choose a world first.");
    m_copy_stop = {};
    m_copy = std::async(
        std::launch::async,
        [from = m_config.own_directory,
         world_id,
         to = m_config.directory,
         stop = m_copy_stop.get_token()] { return CopySavedWorld(from, world_id, to, stop); });
    return true;
}

bool PlayTogether::BeginVisit(std::string address,
                              std::uint16_t port,
                              std::string seed,
                              std::string preset) {
    VisitTarget target;
    target.world = m_config.world;
    target.world.world_id.clear();
    target.world.seed = std::move(seed);
    target.world.preset = std::move(preset);
    target.address = std::move(address);
    target.port = port;
    return m_visit.Begin(std::move(target)) || Refuse("The last world is still closing.");
}

bool PlayTogether::Join(const Net::BrowserServer& row) {
    if (!Ready())
        return false;
    const auto endpoint = Net::ParseIpv4Endpoint(row.server.endpoint);
    if (!endpoint || row.server.max_players == 0)
        return Refuse("That world has not answered yet.");
    // Everything else that differs is named by the host itself, which knows better.
    if (row.server.identity.protocol_version != Net::kSessionDiscoveryProtocol)
        return Refuse(DescribeVisitFailure(VisitFailure::Refused, Refusal::Version, {}));
    return BeginVisit(Net::FormatIpv4Address(endpoint->address),
                      endpoint->port,
                      std::to_string(row.server.identity.seed),
                      row.server.identity.preset);
}

bool PlayTogether::JoinAddress(std::string_view address) {
    if (!Ready())
        return false;
    const auto endpoint = ParseTypedAddress(address);
    if (!endpoint)
        return Refuse("Type the address as numbers, for example 192.168.1.20 or "
                      "192.168.1.20:24642. Names do not work.");
    if (!Net::IsLocalNetworkAddress(endpoint->address))
        return Refuse(DescribeVisitFailure(VisitFailure::Refused, Refusal::Unprotected, {}));
    m_asked = *endpoint;
    m_ask_stop = {};
    m_answer = std::async(std::launch::async, [endpoint = m_asked, stop = m_ask_stop.get_token()] {
        return Net::QuerySessionWorld(
            Net::FormatIpv4Address(endpoint.address), endpoint.port, kAddressPatience, stop);
    });
    return true;
}

bool PlayTogether::CanJoinAsNewPlayer() const {
    return !m_hosting && m_visit.state() == VisitState::Failed &&
           m_visit.refusal() == Refusal::Credential;
}

bool PlayTogether::JoinAsNewPlayer() {
    if (!CanJoinAsNewPlayer() || !m_visit.BeginAsNewPlayer())
        return false;
    m_notice.clear();
    return true;
}

void PlayTogether::Leave() {
    m_ask_stop.request_stop();
    m_host_starting = false;
    m_copy_stop.request_stop();
    if (m_hosting)
        m_visit.Cancel();
    else
        m_visit.Leave();
    // PollHost closes the hosted world when its player is out.
}

void PlayTogether::Cancel() {
    m_ask_stop.request_stop();
    m_host_starting = false;
    m_copy_stop.request_stop();
    m_visit.Cancel();
}

void PlayTogether::Shutdown() {
    Cancel();
    if (m_copy.valid())
        (void)m_copy.get();
    if (m_answer.valid())
        (void)m_answer.get();
    m_host.Stop();
    // The world is saved and closed here, so nobody has to poll for it.
    m_hosting = false;
    m_visit.Clear();
}

void PlayTogether::PollCopy() {
    if (!m_copy.valid() || m_copy.wait_for(0s) != std::future_status::ready)
        return;
    const auto copy = m_copy.get();
    if (!copy.error.empty())
        m_notice = copy.error;
    else if (!copy.world_id.empty() && !m_copy_stop.stop_requested())
        (void)HostSaved(copy.world_id);
}

void PlayTogether::PollHost() {
    if (!m_hosting)
        return;
    const auto status = m_host.status();
    if (m_host_starting) {
        if (status.state == HostState::Running) {
            m_host_starting = false;
            // The saved world keeps this player's place, whatever port it gets next time.
            if (!BeginVisit(kLoopback, status.port, std::to_string(status.seed), status.preset))
                m_host.RequestStop();
        } else if (status.state == HostState::Failed) {
            m_host_starting = false;
            m_hosting = false;
            m_notice = "The world could not be started. " + status.error;
        }
        return;
    }
    const auto visit = m_visit.state();
    const bool visiting = visit != VisitState::Idle && visit != VisitState::Failed;
    if (!m_host.Busy()) {
        if (visiting && visit != VisitState::Leaving) {
            m_visit.Cancel();
            m_notice = "The hosted world stopped.";
            if (!status.error.empty())
                m_notice += ' ' + status.error;
        } else if (status.save_failed) {
            m_notice = "The hosted world could not be saved. The last committed save was kept. "
                       "Check the log, disk space and permissions.";
        } else if (status.state == HostState::Failed) {
            m_notice = "The hosted world stopped. " + status.error;
        }
        if (!visiting)
            m_hosting = false;
        return;
    }
    if (!visiting)
        m_host.RequestStop();
}

void PlayTogether::PollAddress() {
    using State = Net::WorldQueryState;
    if (!m_answer.valid() || m_answer.wait_for(0s) != std::future_status::ready)
        return;
    const auto answer = m_answer.get();
    if (m_ask_stop.stop_requested())
        return;
    switch (answer.state) {
        case State::Answered:
            (void)BeginVisit(Net::FormatIpv4Address(m_asked.address),
                             m_asked.port,
                             std::to_string(answer.world.seed),
                             answer.world.preset);
            break;
        case State::Unreachable:
            m_notice = DescribeVisitFailure(VisitFailure::Unreachable, Refusal::None, {});
            break;
        case State::NotAHost:
            m_notice = "Something answered at that address, but it is not a Luminumbra world.";
            break;
        case State::Refused:
            m_notice = DescribeVisitFailure(VisitFailure::Refused, answer.refusal, {});
            break;
        case State::Stopped:
            break;
    }
}

void PlayTogether::PollVisit(Clock::time_point now) {
    const auto before = m_visit.state();
    m_visit.Poll(now);
    if (before == VisitState::Failed || m_visit.state() != VisitState::Failed)
        return;
    // Their own world can be older than the place in it, for example after a crash.
    const bool forgotten = m_hosting && m_visit.refusal() == Refusal::Credential;
    if (!forgotten || !m_visit.BeginAsNewPlayer())
        m_notice = DescribeVisitFailure(m_visit.failure(), m_visit.refusal(), m_visit.detail());
}

void PlayTogether::Poll(Clock::time_point now) {
    PollAddress();
    PollCopy();
    PollVisit(now);
    PollHost();
}

PlayStage PlayTogether::stage() const {
    if (m_answer.valid())
        return PlayStage::Asking;
    if (m_host_starting || m_copy.valid())
        return PlayStage::StartingHost;
    switch (m_visit.state()) {
        case VisitState::Preparing:
        case VisitState::Joining:
            return PlayStage::Joining;
        case VisitState::Active:
            return PlayStage::Playing;
        case VisitState::Reconnecting:
            return PlayStage::Reconnecting;
        case VisitState::Leaving:
            return PlayStage::Leaving;
        case VisitState::Idle:
        case VisitState::Failed:
            break;
    }
    return m_hosting ? PlayStage::StoppingHost : PlayStage::Idle;
}

std::string PlayTogether::Activity() const {
    using Phase = Net::SessionJoinPhase;
    switch (stage()) {
        case PlayStage::Idle:
            return {};
        case PlayStage::StartingHost:
            return m_copy.valid() ? "Copying your world" : "Starting your world";
        case PlayStage::Asking:
            return "Asking " + Net::FormatIpv4Endpoint(m_asked);
        case PlayStage::Joining:
            if (m_visit.state() == VisitState::Preparing)
                return "Preparing";
            switch (m_visit.phase()) {
                case Phase::Transferring:
                    return "Receiving the world";
                case Phase::Restoring:
                    return "Building the world";
                case Phase::CatchingUp:
                    return "Catching up with the host";
                default:
                    return "Contacting the host";
            }
        case PlayStage::Playing:
            return m_hosting ? "Hosting" : "Playing";
        case PlayStage::Reconnecting:
            return "Connection lost. Trying to return";
        case PlayStage::Leaving:
            return "Leaving";
        case PlayStage::StoppingHost:
            return "Saving your world";
    }
    return {};
}

} // namespace Luminumbra::Client
