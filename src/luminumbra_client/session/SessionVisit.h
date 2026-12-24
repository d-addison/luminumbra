#pragma once

// The player's stay in a world that a SessionHost or a server runs: getting ready, joining,
// playing, returning after a lost link, and leaving. It draws nothing. Everything except the
// slow preparation happens inside Poll on the caller's thread, so world() may be read there.

#include "SessionCredentials.h"

#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_server/SessionGuest.h"
#include "luminumbra_server/SessionScratch.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>

namespace Luminumbra::Client {

enum class VisitState {
    Idle,
    // Builds the empty world and opens the connection.
    Preparing,
    // Receives the world and catches up with it.
    Joining,
    Active,
    // The link was lost. world() stays as it was until the host answers.
    Reconnecting,
    Leaving,
    // See failure().
    Failed
};

enum class VisitFailure {
    None,
    // No scratch directory, or the world could not be built. See detail().
    Local,
    // Nobody answered at the address.
    Unreachable,
    // The host refused. See refusal().
    Refused,
    // The link was lost and did not come back in time.
    Lost
};

struct VisitTarget {
    // The same preset, seed, configuration and packages as the host.
    Server::ServerWorldRunnerConfig world;
    std::string address;
    std::uint16_t port = 0;
    // Keep the credential for a later start of the game.
    bool remember = true;
    // The name to keep it under. Empty takes the address and the world.
    std::string remember_as = {};
};

class SessionVisit {
public:
    using Clock = std::chrono::steady_clock;

    // Null credentials remember nothing beyond this visit.
    explicit SessionVisit(const SessionCredentials* credentials = nullptr);
    ~SessionVisit();
    SessionVisit(const SessionVisit&) = delete;
    SessionVisit& operator=(const SessionVisit&) = delete;

    // Starts a visit, as the player that this computer was there before if it still knows
    // one. False while another visit runs.
    bool Begin(VisitTarget target);
    // After a refusal of the stored credential: the same place as somebody new.
    bool BeginAsNewPlayer();
    // Call once per frame, also while the world loads.
    void Poll(Clock::time_point now = Clock::now());
    // Gives up the player's place in the world and forgets the credential. Poll until Idle.
    void Leave();
    // Stops without telling anybody who may still want to return: the host keeps the place of
    // a player who was there before. A player who never entered leaves for good.
    void Cancel();
    // Drops the world of a visit that is over. Release everything that reads world() first.
    void Clear();

    [[nodiscard]] VisitState state() const {
        return m_state;
    }
    [[nodiscard]] VisitFailure failure() const {
        return m_failure;
    }
    [[nodiscard]] Net::SessionJoinRefusal refusal() const {
        return m_refusal;
    }
    [[nodiscard]] const std::string& detail() const {
        return m_detail;
    }
    // The player came back with a credential from an earlier start of the game.
    [[nodiscard]] bool returning() const {
        return m_returning;
    }
    // Share of the world that has arrived, 0..1. Empty when nothing is being received.
    [[nodiscard]] std::optional<float> progress() const;
    [[nodiscard]] Net::SessionJoinPhase phase() const;
    // Null until the host's world has arrived, and after Clear.
    [[nodiscard]] Server::ServerWorldRunner* world() const;
    // For the player's body and input. Null while the worker prepares it.
    [[nodiscard]] Server::SessionGuest* guest() const;
    // Counts the worlds that this visit has shown. A return after a long absence brings a new one.
    [[nodiscard]] std::uint32_t generation() const;
    // Called inside Poll and Clear just before world() is destroyed.
    std::function<void()> before_release;

private:
    struct Opened {
        std::unique_ptr<Server::SessionGuest> guest;
        std::shared_ptr<Net::TcpTransport> link;
        std::string error;
    };

    void Open();
    void TakeOpened(Clock::time_point now);
    void PollGuest(Clock::time_point now);
    void LinkLost(Clock::time_point now);
    void Fail(VisitFailure failure, std::string detail = {});
    void Finish();
    [[nodiscard]] std::string ServerName() const;

    const SessionCredentials* m_credentials;
    std::unique_ptr<Server::SessionScratch> m_scratch;
    VisitTarget m_target;
    std::optional<Net::SessionResume> m_resume;
    // Null while the worker prepares it. A later connection leaves it here.
    std::unique_ptr<Server::SessionGuest> m_guest;
    std::shared_ptr<Net::TcpTransport> m_link;
    std::future<Opened> m_opening;
    VisitState m_state = VisitState::Idle;
    VisitFailure m_failure = VisitFailure::None;
    Net::SessionJoinRefusal m_refusal = Net::SessionJoinRefusal::None;
    std::string m_detail;
    bool m_returning = false;
    // The player has been Active at least once.
    bool m_entered = false;
    Clock::time_point m_next_poll{};
    Clock::time_point m_leave_until{};
    // Of the current absence.
    std::optional<Clock::time_point> m_lost_since;
    Clock::time_point m_retry_at{};
    std::chrono::milliseconds m_retry_delay{};
};

} // namespace Luminumbra::Client
