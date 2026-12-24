#pragma once

// Playing with others from the graphical client: host a world, or join one from the local
// network list or a typed address. It owns the hosted world and the player's visit, and says
// what the page shows. The host's own player joins like everybody else. It draws nothing.

#include "SessionCredentials.h"
#include "SessionVisit.h"

#include "luminumbra_common/net/ServerBrowser.h"
#include "luminumbra_server/SessionHost.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client {

struct PlayTogetherConfig {
    // Runtime root, packages and streaming limits that every hosted and joined world shares.
    Server::ServerWorldRunnerConfig world;
    // Holds hosted worlds and what the player needs to return to others. It is separate from
    // the single-player saves, which a host cannot continue.
    std::filesystem::path directory;
    // The hosted world listens here. Zero takes a free one.
    std::uint16_t port = 0;
    // Takes a free one when `port` is in use.
    bool any_port = false;
    std::string listen = "0.0.0.0";
    std::uint16_t lan_port = Net::kLanDiscoveryPort;
};

enum class PlayStage {
    Idle,
    StartingHost,
    // Waits for the typed address to say which world it runs.
    Asking,
    Joining,
    Playing,
    // The link was lost. The world stays on screen until the host answers.
    Reconnecting,
    Leaving,
    // Saves the hosted world.
    StoppingHost
};

// The rows of ServerBrowser, or a fixed list in a test.
using ServerRows = std::function<const std::vector<Net::BrowserServer>&()>;

class PlayTogether {
public:
    using Clock = SessionVisit::Clock;

    explicit PlayTogether(PlayTogetherConfig config);
    PlayTogether(const PlayTogether&) = delete;
    PlayTogether& operator=(const PlayTogether&) = delete;

    // Each of these returns false and sets notice() when it cannot begin.
    bool HostNew(const std::string& name, const std::string& seed, const std::string& preset);
    bool HostSaved(const std::string& world_id);
    bool Join(const Net::BrowserServer& server);
    // Joins once `rows` shows an answer from the address. The caller has the browser watch it.
    bool
    JoinAddress(std::string_view address, ServerRows rows, Clock::time_point now = Clock::now());
    // The host no longer knows the player. Joins the same world as somebody new.
    bool JoinAsNewPlayer();
    [[nodiscard]] bool CanJoinAsNewPlayer() const;

    // Gives up the player's place in somebody else's world. The player's own hosted world is
    // saved and closed, and keeps the place for the next time.
    void Leave();
    // Stops, but keeps the player's place in somebody else's world for the next start.
    void Cancel();
    // Call once per frame.
    void Poll(Clock::time_point now = Clock::now());
    // Cancel, and wait for the hosted world to be saved. For the end of the program. Release
    // everything that reads visit().world() first.
    void Shutdown();

    [[nodiscard]] PlayStage stage() const;
    [[nodiscard]] bool Busy() const {
        return stage() != PlayStage::Idle;
    }
    // The player runs the world that is shown.
    [[nodiscard]] bool hosting() const {
        return m_hosting;
    }
    [[nodiscard]] Server::SessionHostStatus host_status() const {
        return m_host.status();
    }
    [[nodiscard]] SessionVisit& visit() {
        return m_visit;
    }
    // What is happening now, in the player's words. Empty while Idle.
    [[nodiscard]] std::string Activity() const;
    // 0..1 while a world arrives.
    [[nodiscard]] std::optional<float> progress() const {
        return m_visit.progress();
    }
    // Why the last attempt ended. Empty after a new one begins or the player left.
    [[nodiscard]] const std::string& notice() const {
        return m_notice;
    }
    [[nodiscard]] std::filesystem::path WorldsDirectory() const {
        return m_config.directory;
    }
    [[nodiscard]] std::filesystem::path RuntimeDirectory() const {
        return m_config.world.root_path;
    }

private:
    bool Ready();
    bool Refuse(std::string notice);
    bool StartHost(Server::ServerWorldRunnerConfig world, std::string server_name);
    bool BeginVisit(std::string address,
                    std::uint16_t port,
                    std::string seed,
                    std::string preset,
                    std::string remember_as = {});
    void PollHost();
    void PollAddress(Clock::time_point now);
    void PollVisit(Clock::time_point now);

    PlayTogetherConfig m_config;
    SessionCredentials m_credentials;
    Server::SessionHost m_host;
    // After the host, so that the visit ends first.
    SessionVisit m_visit;
    std::string m_notice;
    std::string m_asked;
    ServerRows m_rows;
    Clock::time_point m_ask_until{};
    bool m_hosting = false;
    // The hosted world has not taken its own player yet.
    bool m_host_starting = false;
    bool m_asking = false;
};

// Why `visit` failed, as a sentence for the player.
[[nodiscard]] std::string DescribeVisitFailure(VisitFailure failure,
                                               Net::SessionJoinRefusal refusal,
                                               std::string_view detail);

} // namespace Luminumbra::Client
