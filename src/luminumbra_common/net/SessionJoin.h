#pragma once

// Admits first-time players to a running session. Every world, host and client, applies
// the same tick records. A joiner restores a checkpoint and replays the records since it
// in its own process. The host then puts an Activate event into one tick record, so the
// avatar appears in every world at the same tick. The host never waits for a joiner.
//
// Single-threaded: call each object from the thread that steps its world. Protocol and
// content admission (ReplicationAdmission) can wrap the transports passed in here.

#include "LockstepSession.h"
#include "SessionJoinProtocol.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Net {

struct SessionJoinLimits {
    // Includes the players that the host created itself.
    std::size_t players = 8;
    std::size_t joining = 2;
    // Connections that have not sent a request yet.
    std::size_t connections = 8;
    std::size_t checkpoint_bytes = kMaxJoinCheckpointBytes;
    std::size_t piece_bytes = 16u * 1024u;
    std::size_t piece_window = 8;
    // Tick records kept for players that are behind.
    std::size_t history_ticks = 900;
    std::size_t history_bytes = 8u * 1024u * 1024u;
    std::size_t tick_window = 64;
    // Transfers per join before a player that cannot keep up is refused.
    std::uint32_t attempts = 3;
    // The rest counts completed host ticks. A joiner activates when its last verified
    // tick is at most this old, so it covers the round trip and the gap between verified ticks.
    std::uint64_t activation_lag = 30;
    std::uint64_t resend_ticks = 15;
    std::uint64_t stall_ticks = 300;
    std::uint64_t join_ticks = 5400;
    std::uint64_t input_hold_ticks = 15;
};

struct JoinCheckpoint {
    std::uint64_t tick = 0;
    std::shared_ptr<const std::string> bytes;
};

enum class JoinWork {
    Pending,
    Ready,
    Failed,
};

struct SessionJoinHostHooks {
    // Polled at a tick boundary while a joiner waits. Capture there, encode on a worker and
    // return Pending meanwhile. Shared by every joiner that waits.
    std::function<JoinWork(JoinCheckpoint&)> checkpoint;
    // True when the player's avatar can be created in the next tick: collision is ready
    // and there is room. Fills the spawn bytes that every world creates it from.
    std::function<bool(std::uint64_t player, std::vector<std::uint8_t>& spawn)> spawn;
};

struct SessionJoinHostConfig {
    std::uint64_t fingerprint = 0;
    // Players below this id belong to the host. Joining players get ids from here on.
    std::uint64_t first_player = 2;
    std::size_t host_players = 1;
    std::uint64_t completed_tick = 0;
    SessionJoinLimits limits;
};

struct SessionJoinStatus {
    std::size_t connections = 0;
    std::size_t joining = 0;
    // Avatars created through this host that are still in the world.
    std::size_t in_world = 0;
    std::size_t history_ticks = 0;
    std::size_t history_bytes = 0;
    // Distinct checkpoints still held for a transfer.
    std::size_t checkpoints = 0;
    std::uint64_t ignored_inputs = 0;
    SessionJoinRefusal last_refusal = SessionJoinRefusal::None;
};

// Per fixed tick: Poll, BeginTick, apply the record and step the world, EndTick.
class SessionJoinHost {
public:
    // Throws std::invalid_argument for limits outside the protocol's own.
    SessionJoinHost(const SessionJoinHostConfig& config, SessionJoinHostHooks hooks);

    // False when too many connections wait already. The caller closes the transport.
    [[nodiscard]] bool AddConnection(std::shared_ptr<ILockstepTransport> link);
    void Poll();
    // The record for the next tick. local holds the inputs of the host's own players.
    // The reference stays valid until EndTick.
    const SessionTickRecord& BeginTick(std::span<const SessionInput> local = {});
    // Publishes the tick. Pass the authority hash on the ticks that joiners must verify.
    void EndTick(std::optional<std::uint64_t> hash);
    // Refuses one player. An avatar in the world departs in the next tick.
    void Remove(std::uint64_t player, SessionJoinRefusal reason = SessionJoinRefusal::Closed);

    [[nodiscard]] SessionJoinStatus status() const;
    [[nodiscard]] std::uint64_t completed_tick() const {
        return m_completed;
    }

private:
    struct Connection {
        std::shared_ptr<ILockstepTransport> link;
        std::uint64_t since = 0;
    };
    enum class Phase {
        AwaitCheckpoint,
        Transfer,
        Stream,
    };
    struct Member {
        std::shared_ptr<ILockstepTransport> link;
        SessionCredential credential{};
        Phase phase = Phase::AwaitCheckpoint;
        std::uint32_t attempt = 0;
        std::uint64_t started = 0;
        std::uint64_t heard = 0;
        std::uint64_t progress = 0;
        bool accept_sent = false;
        JoinCheckpoint source;
        SessionJoinAccept accept;
        std::uint32_t pieces = 0;
        std::uint32_t piece_next = 0;
        std::uint32_t piece_sent = 0;
        std::uint32_t piece_acked = 0;
        std::uint64_t tick_next = 0;
        std::uint64_t tick_sent = 0;
        std::uint64_t tick_acked = 0;
        std::uint64_t verified = 0;
        // The avatar exists, and its inputs come from this connection.
        bool in_world = false;
        bool driven = false;
        bool departing = false;
        std::uint32_t epoch = 0;
        std::uint32_t sequence = 0;
        std::vector<std::uint8_t> input;
        std::optional<std::uint64_t> input_tick;
    };
    struct History {
        std::uint64_t tick = 0;
        std::optional<std::uint64_t> hash;
        SessionFrame frame;
    };
    using Members = std::map<std::uint64_t, Member>;

    void Admit(Connection& connection, const SessionJoinRequest& request);
    void Receive(Member& member);
    [[nodiscard]] bool Handle(Member& member, const SessionFrame& frame, SessionJoinRefusal& why);
    void Refuse(ILockstepTransport& link, SessionJoinRefusal reason);
    void Drop(Member& member, SessionJoinRefusal reason);
    void ServeCheckpoints();
    void StartTransfer(std::uint64_t player, Member& member, const JoinCheckpoint& source);
    void Restart(Member& member);
    void Pump(Member& member);
    void Sweep();
    [[nodiscard]] bool Covered(std::uint64_t completed) const;
    [[nodiscard]] const History* Find(std::uint64_t tick) const;
    [[nodiscard]] std::size_t Joining() const;

    SessionJoinHostConfig m_config;
    SessionJoinHostHooks m_hooks;
    std::uint64_t m_completed = 0;
    std::uint64_t m_nextPlayer = 0;
    bool m_open = false;
    SessionTickRecord m_record;
    std::vector<Connection> m_connections;
    Members m_members;
    std::deque<History> m_history;
    std::size_t m_historyBytes = 0;
    struct HeldCheckpoint {
        std::uint64_t tick = 0;
        std::weak_ptr<const std::string> bytes;
    };
    std::vector<HeldCheckpoint> m_checkpoints;
    std::uint64_t m_ignoredInputs = 0;
    SessionJoinRefusal m_lastRefusal = SessionJoinRefusal::None;
};

struct SessionJoinClientHooks {
    // Polled until it leaves Pending, so it may restore on a worker. Restores into a world
    // apart from the one in use. Another tick than before replaces the earlier work.
    std::function<JoinWork(std::uint64_t tick, const std::string& bytes)> restore;
    // Applies one record and steps the world by one tick. Fills hash with the authority
    // hash after the tick when verify is set. False ends the join.
    std::function<bool(
        const SessionTickRecord& record, bool verify, std::optional<std::uint64_t>& hash)>
        apply;
};

struct SessionJoinClientConfig {
    std::uint64_t fingerprint = 0;
    std::size_t checkpoint_bytes = kMaxJoinCheckpointBytes;
    // Records applied per Poll. More than one lets a joiner catch up.
    std::size_t ticks_per_poll = 8;
    std::size_t buffered_ticks = 128;
    // Counted in Poll calls.
    std::uint64_t resend_polls = 30;
    std::uint64_t stall_polls = 900;
};

enum class SessionJoinPhase {
    Requesting,
    Transferring,
    Restoring,
    CatchingUp,
    Active,
    Failed,
};

class SessionJoinClient {
public:
    SessionJoinClient(std::shared_ptr<ILockstepTransport> link,
                      const SessionJoinClientConfig& config,
                      SessionJoinClientHooks hooks);

    void Poll();
    // False unless the player's avatar is active. The host repeats the newest input for a
    // short time, then uses neutral input.
    bool SendInput(std::span<const std::uint8_t> bytes);
    // Gives up the join, or leaves the session.
    void Leave();

    [[nodiscard]] SessionJoinPhase phase() const {
        return m_phase;
    }
    [[nodiscard]] SessionJoinRefusal refusal() const {
        return m_refusal;
    }
    [[nodiscard]] std::uint64_t player() const {
        return m_request.player;
    }
    [[nodiscard]] std::uint64_t completed_tick() const {
        return m_completed;
    }
    [[nodiscard]] std::size_t staged_bytes() const {
        return m_staged.size();
    }

private:
    void Handle(const SessionFrame& frame);
    void OnAccept(const SessionJoinAccept& accept);
    void OnPiece(SessionJoinPiece&& piece);
    void FinishTransfer();
    void Apply();
    void Acknowledge();
    void Fail(SessionJoinRefusal reason);

    std::shared_ptr<ILockstepTransport> m_link;
    SessionJoinClientConfig m_config;
    SessionJoinClientHooks m_hooks;
    SessionJoinRequest m_request;
    SessionJoinPhase m_phase = SessionJoinPhase::Requesting;
    SessionJoinRefusal m_refusal = SessionJoinRefusal::None;
    SessionJoinAccept m_accept;
    std::string m_staged;
    std::uint32_t m_nextPiece = 0;
    // Pieces that arrived ahead of m_nextPiece.
    std::map<std::uint32_t, std::vector<std::uint8_t>> m_early;
    std::map<std::uint64_t, SessionTickFrame> m_ticks;
    std::uint64_t m_completed = 0;
    std::optional<SessionTickAck> m_verified;
    std::uint32_t m_epoch = 0;
    std::uint32_t m_sequence = 0;
    std::uint64_t m_polls = 0;
    std::uint64_t m_heard = 0;
};

} // namespace Luminumbra::Net
