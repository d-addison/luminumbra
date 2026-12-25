// --session: a world that players join, leave and return to while it runs. The host never
// waits for them. Every joined process simulates the whole world, and proves it with hashes.

#include "../SessionGuest.h"
#include "JsonArtifact.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "ServerDiscovery.h"

#include "luminumbra_common/net/LockstepSession.h"

#include <chrono>
#include <cmath>
#include <map>
#include <thread>

namespace fs = std::filesystem;
namespace Net = Luminumbra::Net;
using Luminumbra::Server::ServerWorldRunner;
using Luminumbra::Server::ServerWorldRunnerConfig;
using Clock = std::chrono::steady_clock;

namespace {
constexpr auto kTick = std::chrono::nanoseconds(1'000'000'000 / 30);
// Checked before anything of a new connection is buffered.
constexpr std::size_t kFirstFrameLimit = Net::kMaxSessionJoinRequestBytes;
// Without a verified tick, an active avatar or a load that gets further for this long, a joining
// process gives up.
constexpr auto kJoinPatience = std::chrono::seconds(180);
constexpr auto kJoinPollWait = std::chrono::milliseconds(5);
// How long a joining player waits for a host that says nothing. A host is silent while one
// of its ticks runs and while it encodes a checkpoint.
constexpr auto kHostSilence = std::chrono::seconds(30);

using Trace = std::map<std::uint64_t, std::uint64_t>;

nlohmann::json TraceJson(const Trace& trace) {
    auto rows = nlohmann::json::array();
    for (const auto& [tick, hash] : trace)
        rows.push_back({tick, std::to_string(hash)});
    return rows;
}

bool WriteTrace(const std::string& path, const nlohmann::json& artifact) {
    if (path.empty())
        return true;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return Luminumbra::Server::WriteJsonArtifact(out, artifact, path);
}

// Where a restored world keeps its files.
struct ScratchDirectory {
    fs::path path;
    ScratchDirectory() {
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        for (int i = 0; i < 16 && path.empty(); ++i) {
            std::error_code error;
            const auto candidate =
                fs::temp_directory_path(error) /
                ("luminumbra-session-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (!error && fs::create_directory(candidate, error) && !error)
                path = candidate;
        }
    }
    ~ScratchDirectory() {
        std::error_code error;
        if (!path.empty())
            fs::remove_all(path, error);
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;
};
} // namespace

int RunSessionHost(const ServerCliOptions& options) {
    ServerWorldRunnerConfig config = RunnerConfigFrom(options);
    config.autosave_default_when_unset = !options.autosave_ticks_explicit;
    Net::SessionJoinLimits limits;
    limits.players = std::min<std::size_t>(Net::kMaxSessionPlayers - 1,
                                           static_cast<std::size_t>(std::max(0, options.avatars)) +
                                               static_cast<std::size_t>(options.clients));
    limits.allow_public_plaintext = options.allow_public_plaintext;
    config.session_host = limits;
    if (!options.discovery.world_name.empty())
        config.world_name = options.discovery.world_name;

    // Listens before the boot, so that early players wait in the backlog.
    Net::TcpListener listener;
    if (!listener.Listen(options.port, static_cast<int>(limits.connections), options.host)) {
        LUMINUMBRA_CORE_ERROR("session host: cannot listen on {}:{}", options.host, options.port);
        return 1;
    }
    ServerWorldRunner runner(std::move(config));
    if (!runner.Boot()) {
        LUMINUMBRA_CORE_ERROR("session host: {}", runner.GetBootError());
        return 1;
    }
    LUMINUMBRA_CORE_INFO("session host: port {}, {} place(s)", listener.port(), limits.players);
    Net::DiscoveryHost discovery;
    const auto& world = runner.Session()->GetMetadata();
    if (!StartServerDiscovery(options, world.name, listener.port(), discovery))
        return 1;
    Net::HelloMsg hello;
    if (discovery.Active()) {
        hello = RuntimeHelloFrom(options);
        // A saved world keeps its own seed and preset.
        hello.seed = std::strtoull(world.seed.c_str(), nullptr, 10);
        hello.preset = world.worldType;
    }

    Trace trace;
    runner.on_session_hash = [&](std::uint64_t tick, std::uint64_t hash) {
        trace[tick] = hash;
    };
    Luminumbra::Server::ServerTickReport last;
    std::uint64_t ticks = 0;
    std::size_t most_players = 0;
    double slowest_ms = 0.0;
    std::uint64_t checkpoint_tick = 0;
    bool met = false;
    auto checkpoints = nlohmann::json::array();
    auto due = Clock::now();
    while (ticks < options.ticks) {
        while (auto accepted = listener.AcceptOne(kFirstFrameLimit)) {
            std::shared_ptr<Net::ILockstepTransport> link = std::move(accepted);
            if (!runner.AddPlayer(link))
                link->Close();
        }
        if (discovery.Active()) {
            hello.system_config_identity = runner.Session()->SystemConfigIdentity();
            hello.preset_content_hash = runner.Session()->PresetContentHash();
            PollServerDiscovery(discovery, runner.SessionPopulation(), hello);
        }
        const auto began = Clock::now();
        last = runner.RunFixedTicks(1);
        if (last.region_fault)
            break;
        ticks += last.ticks_executed;
        slowest_ms = std::max(
            slowest_ms, std::chrono::duration<double, std::milli>(Clock::now() - began).count());
        most_players = std::max(most_players, runner.Avatars().size());
        const auto in_world = runner.SessionStatus().in_world;
        met = met || in_world >= static_cast<std::size_t>(std::max(1, options.clients));
        if (options.session_until_empty && met && in_world == 0)
            break;
        const auto checkpoint = runner.SessionCheckpointReport();
        if (checkpoint.tick != 0 && checkpoint.tick != checkpoint_tick) {
            checkpoint_tick = checkpoint.tick;
            checkpoints.push_back(
                {{"tick", checkpoint.tick},
                 {"chunks", checkpoint.chunks},
                 {"captured_bytes", checkpoint.captured_bytes},
                 {"transfer_bytes", checkpoint.transfer_bytes},
                 {"capture_ms",
                  std::chrono::duration<double, std::milli>(checkpoint.elapsed).count()},
                 {"error", checkpoint.error}});
        }
        // A late host does not hurry to catch up.
        const auto ended = Clock::now();
        due = std::max(due + kTick, ended - kTick);
        std::this_thread::sleep_until(due);
        std::this_thread::sleep_for(
            Net::SessionJoinPause(runner.SessionStatus().joining, ended - due, ended - began));
    }
    runner.DrainAutosave(last);
    const auto status = runner.SessionStatus();
    const auto players = runner.Avatars().size();
    const auto shutdown = runner.Shutdown();
    if (last.region_fault || shutdown.fault_message) {
        LUMINUMBRA_CORE_ERROR("session host stopped by a region scheduler fault: {}",
                              last.region_fault ? last.region_fault_message
                                                : shutdown.fault_message.value());
        return 3;
    }
    const bool written =
        WriteTrace(options.artifact_path,
                   {{"role", "host"},
                    {"ticks", ticks},
                    {"avatars", players},
                    {"most_avatars", most_players},
                    {"waiting_players", status.suspended},
                    {"last_refusal", Net::DescribeSessionJoinRefusal(status.last_refusal)},
                    {"slowest_tick_ms", slowest_ms},
                    {"checkpoints", checkpoints},
                    {"hashes", TraceJson(trace)}});
    return shutdown.save_failed || !written ? 1 : 0;
}

int RunSessionJoin(const ServerCliOptions& options) {
    ScratchDirectory scratch;
    if (scratch.path.empty()) {
        LUMINUMBRA_CORE_ERROR("session join: no temporary directory");
        return 1;
    }
    Luminumbra::Server::SessionGuest guest(RunnerConfigFrom(options), scratch.path);
    if (!guest.Prepare()) {
        LUMINUMBRA_CORE_ERROR("session join: {}", guest.error());
        return 1;
    }
    Trace trace;
    Net::SessionJoinPatience patience(Clock::now(), kJoinPatience);
    guest.on_hash = [&](std::uint64_t tick, std::uint64_t hash) {
        trace[tick] = hash;
        patience.Progress(Clock::now());
    };
    Net::SessionJoinClientConfig config;
    config.allow_public_plaintext = options.allow_public_plaintext;
    // The client counts this limit in Poll calls, and this loop polls far more often than
    // once a tick.
    config.stall_polls = kHostSilence / kJoinPollWait;

    std::shared_ptr<Net::TcpTransport> link;
    auto epochs = nlohmann::json::array();
    const auto lives = static_cast<std::uint64_t>(options.session_drops) + 1;
    const std::uint64_t share = std::max<std::uint64_t>(1, options.ticks / lives);
    std::uint64_t life = 0;
    std::uint64_t active_since = 0;
    auto phase = Net::SessionJoinPhase::Failed;
    bool leaving = false;
    bool finished = false;
    while (!finished && !patience.Expired(Clock::now())) {
        if (!link) {
            link = std::make_shared<Net::TcpTransport>();
            // The host may still be busy starting.
            if (!link->Connect(options.host, options.port, 5000)) {
                link.reset();
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (!guest.Connect(link, config)) {
                LUMINUMBRA_CORE_ERROR("session join: {}", guest.error());
                return 1;
            }
        }
        guest.Poll();
        if (guest.phase() <= Net::SessionJoinPhase::CatchingUp)
            patience.Loading(Clock::now(), guest.phase(), guest.staged_bytes());
        if (guest.phase() != phase) {
            phase = guest.phase();
            if (phase == Net::SessionJoinPhase::Active) {
                patience.Progress(Clock::now());
                active_since = guest.completed_tick();
                epochs.push_back(guest.epoch());
                LUMINUMBRA_CORE_INFO("session join: player {} is active at tick {}, epoch {}",
                                     guest.player(),
                                     active_since,
                                     guest.epoch());
            }
        }
        if (phase == Net::SessionJoinPhase::Failed) {
            if (leaving) {
                finished = true;
            } else if (guest.refusal() == Net::SessionJoinRefusal::Closed ||
                       guest.refusal() == Net::SessionJoinRefusal::Timeout || guest.forgotten()) {
                LUMINUMBRA_CORE_WARN("session join: link lost ({}), trying again",
                                     Net::DescribeSessionJoinRefusal(guest.refusal()));
                patience.Lost(Clock::now());
                link.reset(); // lost: return with the same player, or join anew when forgotten
            } else {
                LUMINUMBRA_CORE_ERROR("session join refused: {} {} {}",
                                      Net::DescribeSessionJoinRefusal(guest.refusal()),
                                      guest.refusal_detail(),
                                      guest.error());
                return 1;
            }
        } else if (phase == Net::SessionJoinPhase::Active) {
            const auto tick = guest.completed_tick();
            const float angle = static_cast<float>(tick) * 0.02f;
            (void)guest.Move(std::cos(angle), std::sin(angle));
            if (tick - active_since >= share && !leaving) {
                if (++life < lives) {
                    link->Close();
                } else {
                    guest.Leave();
                    leaving = true;
                }
            }
        }
        std::this_thread::sleep_for(kJoinPollWait);
    }
    const bool written = WriteTrace(options.artifact_path,
                                    {{"role", "join"},
                                     {"finished", finished},
                                     {"player", guest.player()},
                                     {"epochs", epochs},
                                     {"restores", guest.restores()},
                                     {"completed_tick", guest.completed_tick()},
                                     {"hashes", TraceJson(trace)}});
    if (!finished)
        LUMINUMBRA_CORE_ERROR("session join: no progress for too long. {}", guest.error());
    return finished && written ? 0 : 1;
}
