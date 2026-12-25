#pragma once

// The player's stay in a world that a SessionHost or a server runs: getting ready, joining,
// playing, returning after a lost link, and leaving. It draws nothing. Everything except the
// slow preparation happens inside Poll on the caller's thread, so world() may be read there.

#include "PlayerKey.h"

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
#include <utility>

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
};

class SessionVisit {
public:
    using Clock = std::chrono::steady_clock;

    // Without a key the host cannot recognise the player at a later start of the game.
    explicit SessionVisit(const PlayerKey* key = nullptr);
    ~SessionVisit();
    SessionVisit(const SessionVisit&) = delete;
    SessionVisit& operator=(const SessionVisit&) = delete;

    // The character to begin as in the next first visit of a host; see Net::SessionJoinRequest.
    // A host that already knows the player keeps the one it gave. Not valid ids are not sent.
    void SetCharacter(std::string id) {
        m_character = std::move(id);
    }

    // Starts a visit, as the player that this copy of the game was there before if the host still
    // keeps one. False while another visit runs.
    bool Begin(VisitTarget target);
    // After a host has given the player's place away during the visit: the same world as somebody
    // new.
    bool BeginAsNewPlayer();
    // Call once per frame, also while the world loads.
    void Poll(Clock::time_point now = Clock::now());
    // Gives up the player's place in the world, for good. Poll until Idle.
    void Leave();
    // Stops, and the host keeps the place of a player who was in the world. A player who never was
    // leaves nothing behind.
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
    // The host gave the player the place of an earlier visit back. Known once Active.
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

    const PlayerKey* m_key;
    std::unique_ptr<Server::SessionScratch> m_scratch;
    VisitTarget m_target;
    std::optional<Net::SessionCredential> m_identity;
    std::string m_character;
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
