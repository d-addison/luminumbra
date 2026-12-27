#pragma once

// Admits first-time and returning players to a running session. Every world, host and client,
// applies the same tick records. A joiner restores a checkpoint and replays the records since it in
// its own process. The host then puts an Activate event into one tick record, so the avatar appears
// in every world at the same tick. The host never waits for a joiner.
//
// A player that is lost keeps its avatar, with neutral input, for a limited time. It comes
// back by proving that it knows its credential, catches up, proves its hash and gets the same
// avatar again. Each join brings the credential for the next one. The link is encrypted.
//
// Single-threaded: call each object from the thread that steps its world. Protocol and
// content admission (ReplicationAdmission) can wrap the transports passed in here.

#include "BodyPrediction.h"
#include "LockstepSession.h"
#include "SessionJoinProtocol.h"
#include "SessionLink.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Net {

struct SessionJoinLimits {
    // Includes the players that the host created itself.
    std::size_t players = 8;
    std::size_t joining = 2;
    // Connections that belong to no player yet.
    std::size_t connections = 8;
    std::size_t checkpoint_bytes = kMaxJoinCheckpointBytes;
    std::size_t piece_bytes = 16u * 1024u;
    // Pieces in flight. A host serves a link once per tick, so this sets the transfer rate.
    // With 8 pieces an 80 MiB world used up all of the tick records below.
    // One joining player costs the host at most kMaxJoinWindowBytes (1 MiB) in flight plus
    // the resent pieces, beside the checkpoint that all joiners share. A player holds at
    // most 1 MiB of early pieces beside the bytes it has already put in order.
    std::size_t piece_window = 64;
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
    // How long a lost player keeps its avatar and its place. Zero keeps nothing.
    std::uint64_t reserve_ticks = 9000;
    // The same for a player that came back with a saved world, from the start of the host.
    std::uint64_t restart_reserve_ticks = 54000;
    // How long a refused connection stays open so that its peer can read the reason.
    std::uint64_t close_ticks = 30;
    // Accepts links outside the local network without protection of their own. The session is
    // encrypted, but nothing shows the player who the host is.
    bool allow_public_plaintext = false;
    // The longest wait for a connection that has not encrypted its link, if below stall_ticks.
    std::uint64_t unsealed_ticks = 150;
    // From one network address. The players of one home can share an address, and all players on
    // the computer of the host do. Links that cannot tell their address are not counted.
    std::size_t connections_per_address = 4;
    std::size_t players_per_address = 4;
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

// A player with an avatar, as a saved world remembers it. The credential is not in it: the host
// makes it again from its secret and the salt.
struct SessionSavedMember {
    std::uint64_t player = 0;
    std::uint32_t epoch = 0;
    bool suspended = false;
    bool departing = false;
    SessionCredential salt{};
    // See SessionJoinRequest. No two members have the same one, except none.
    SessionIdentity identity{};
    // The oldest of its credentials that still works.
    std::uint32_t credential_number = 1;
};
struct SessionSavedMembers {
    // Ids are never given twice, so a stale credential cannot name another player.
    std::uint64_t next_player = 0;
    // Ascending by player.
    std::vector<SessionSavedMember> members;
};

struct SessionJoinHostConfig {
    std::uint64_t fingerprint = 0;
    std::uint64_t rock_kit = 0;
    std::vector<luminumbra::mods::PackageIdentity> packages = {};
    // Players below this id belong to the host. Joining players get ids from here on.
    std::uint64_t first_player = 2;
    std::size_t host_players = 1;
    std::uint64_t completed_tick = 0;
    SessionJoinLimits limits;
    // With a secret the members can be saved and return to a later host with the same one.
    std::optional<SessionCredential> secret = std::nullopt;
    SessionSavedMembers saved = {};
    // Told to anybody who asks. It is what discovery announces too.
    SessionWorldInfo world = {};
};

struct SessionJoinStatus {
    std::size_t connections = 0;
    std::size_t joining = 0;
    // Avatars created through this host that are still in the world.
    std::size_t in_world = 0;
    // Those among them that wait for their player to return.
    std::size_t suspended = 0;
    // False when every place is taken or kept for a player who may return.
    bool accepting_new = false;
    std::size_t history_ticks = 0;
    std::size_t history_bytes = 0;
    // Distinct checkpoints still held for a transfer.
    std::size_t checkpoints = 0;
    std::uint64_t ignored_inputs = 0;
    // Those among them that named another epoch than the one of their player. Only a frame
    // from an earlier link can do that, so a peer with no such frame sees none.
    std::uint64_t other_epoch_inputs = 0;
    SessionJoinRefusal last_refusal = SessionJoinRefusal::None;
};

// How long a host waits after a tick that ended `late` past the start of the next one. A
// joining player needs about the host's own time per tick, so it never reaches a host that
// runs without a pause. Waiting one tick's cost lets it gain a tick for each one it follows.
[[nodiscard]] constexpr std::chrono::nanoseconds SessionJoinPause(std::size_t joining,
                                                                  std::chrono::nanoseconds late,
                                                                  std::chrono::nanoseconds cost) {
    constexpr std::chrono::nanoseconds kLongest = std::chrono::milliseconds(100);
    if (joining == 0 || late <= std::chrono::nanoseconds::zero())
        return std::chrono::nanoseconds::zero();
    return std::clamp(cost, std::chrono::nanoseconds::zero(), kLongest);
}

enum class SessionJoinPhase {
    Requesting,
    Transferring,
    Restoring,
    CatchingUp,
    Active,
    // Tells the host. Keep polling until Failed, or the host may only see a lost player.
    Leaving,
    Failed,
};

// How long a joining player goes on without progress. A lost link always gets a whole window
// for its retry, even after a load that showed no progress for longer than the window. It gets
// only one until progress shows again, so that a host that is gone ends the attempt.
class SessionJoinPatience {
public:
    using Time = std::chrono::steady_clock::time_point;

    constexpr SessionJoinPatience(Time now, std::chrono::steady_clock::duration window)
        : m_since(now)
        , m_window(window) {}
    constexpr void Progress(Time now) {
        m_since = now;
        m_retried = false;
    }
    constexpr void Lost(Time now) {
        if (std::exchange(m_retried, true))
            return;
        m_since = now;
        // The retry loads from the start again, and that counts once more.
        m_furthest = {};
    }
    // Loading verifies no hash, so a later phase or more of the checkpoint counts instead. Only
    // what goes further than before counts, so that a load cannot hold the attempt for ever.
    constexpr void Loading(Time now, SessionJoinPhase phase, std::size_t staged) {
        const std::pair reached{phase, staged};
        if (reached <= m_furthest)
            return;
        m_furthest = reached;
        m_since = now;
    }
    [[nodiscard]] constexpr bool Expired(Time now) const {
        return now - m_since >= m_window;
    }

private:
    Time m_since;
    std::chrono::steady_clock::duration m_window;
    bool m_retried = false;
    std::pair<SessionJoinPhase, std::size_t> m_furthest{};
};

// Per fixed tick: Poll, BeginTick, apply the record and step the world, EndTick.
class SessionJoinHost {
public:
    // Throws std::invalid_argument for limits outside the protocol's own.
    SessionJoinHost(const SessionJoinHostConfig& config, SessionJoinHostHooks hooks);
    // Leaves no secret in the config.
    SessionJoinHost(SessionJoinHostConfig&& config, SessionJoinHostHooks hooks);
    ~SessionJoinHost();
    SessionJoinHost(const SessionJoinHost&) = delete;
    SessionJoinHost& operator=(const SessionJoinHost&) = delete;

    // Encrypts the link; see SessionLink.h.
    // False when too many connections wait already, in all or from this address, and none of them
    // has had the time to join. The caller closes the transport.
    [[nodiscard]] bool AddConnection(std::shared_ptr<ILockstepTransport> link);
    void Poll();
    // The record for the next tick. local holds the inputs of the host's own players.
    // The reference stays valid until EndTick.
    const SessionTickRecord& BeginTick(std::span<const SessionInput> local = {});
    // Publishes the tick. Pass the authority hash on the ticks that joiners must verify.
    void EndTick(std::optional<std::uint64_t> hash);
    // Refuses one player. An avatar in the world departs in the next tick.
    void Remove(std::uint64_t player, SessionJoinRefusal reason = SessionJoinRefusal::Closed);

    // The players whose avatars are in the world now. Without a secret there are none.
    [[nodiscard]] SessionSavedMembers Save() const;
    // The character that the player asked for when it first joined, empty when it asked for
    // none, did not join in this run of the host or is not known. The host's spawn hook reads it
    // and decides what the player gets.
    [[nodiscard]] std::string_view RequestedCharacter(std::uint64_t player) const;

    [[nodiscard]] SessionJoinStatus status() const;
    [[nodiscard]] std::uint64_t completed_tick() const {
        return m_completed;
    }

private:
    struct Connection {
        std::shared_ptr<SessionLink> link;
        std::uint64_t since = 0;
        // Set until the player has answered the challenge.
        std::optional<SessionJoinRequest> request;
        SessionNonce nonce{};
        std::string address;
    };
    enum class Phase {
        AwaitCheckpoint,
        Transfer,
        Stream,
    };
    struct Member {
        std::shared_ptr<SessionLink> link;
        // Where the player last came from. Empty when unknown, and after a restart.
        std::string address;
        // Its credentials are made from the salt and counted. A new one ends the older ones when
        // the player answers to the frame that brought it.
        SessionCredential salt{};
        std::uint32_t issued = 0;
        std::uint32_t oldest = 1;
        SessionIdentity identity{};
        // See RequestedCharacter.
        std::string character;
        // How long the place is kept after `lost`.
        std::uint64_t reserve = 0;
        // The answer to the latest return.
        std::optional<SessionProof> proof;
        Phase phase = Phase::AwaitCheckpoint;
        std::uint32_t attempt = 0;
        std::uint64_t started = 0;
        std::uint64_t heard = 0;
        // The last progress or resend, and the last progress alone.
        std::uint64_t progress = 0;
        std::uint64_t advanced = 0;
        // It has a world to apply ticks to.
        bool restored = false;
        bool accept_sent = false;
        JoinCheckpoint source;
        SessionJoinAccept accept;
        std::uint32_t pieces = 0;
        std::uint32_t piece_next = 0;
        std::uint32_t piece_sent = 0;
        std::uint32_t piece_acked = 0;
        // Nothing arrived for a while. Only one piece goes out until the player answers.
        bool piece_probe = false;
        std::uint64_t tick_next = 0;
        std::uint64_t tick_sent = 0;
        std::uint64_t tick_acked = 0;
        std::uint64_t verified = 0;
        // The avatar exists, and its inputs come from this connection.
        bool in_world = false;
        bool driven = false;
        bool departing = false;
        // The player is lost. The Suspend event is due, or every world has applied it.
        bool suspending = false;
        bool suspended = false;
        std::uint64_t lost = 0;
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

    void RestoreMembers();
    // The credential of a player, made from the host secret when there is one.
    [[nodiscard]] SessionCredential
    MakeCredential(std::uint64_t player, const SessionCredential& salt, std::uint32_t number) const;
    void Admit(Connection& connection, SessionIdentity identity, std::string character);
    // Gives a player that it knows its place again. True once the connection is dealt with.
    // Clears the identity when it is in use by another connection.
    [[nodiscard]] bool Recognise(Connection& connection, SessionIdentity& identity);
    // False once the connection belongs to a member or is refused.
    [[nodiscard]] bool Challenge(Connection& connection, const SessionFrame& frame);
    void Readmit(Connection& connection,
                 const SessionJoinRequest& request,
                 const SessionProof& proof,
                 const SessionProofContext& context);
    [[nodiscard]] SessionJoinAccept Answer(std::uint64_t player, const Member& member) const;
    void Attach(Member& member, Connection& connection);
    // Closes the waiting connection that did the least with its time, if one had enough of it.
    [[nodiscard]] bool Evict(const std::string* address);
    // Makes room for a joiner from this address. Several joiners from another one give way.
    [[nodiscard]] bool HasJoiningSlot(const std::string& address);
    void Receive(Member& member);
    [[nodiscard]] bool Handle(Member& member, const SessionFrame& frame, SessionJoinRefusal& why);
    void Refuse(std::shared_ptr<SessionLink> link,
                SessionJoinRefusal reason,
                std::string_view detail = {});
    // Sends a last frame and gives the peer time to read it.
    void Finish(std::shared_ptr<SessionLink> link, const SessionFrame& frame);
    // Ends the membership. Lose only ends the connection of a player with an avatar.
    void Drop(Member& member, SessionJoinRefusal reason);
    void Lose(Member& member, SessionJoinRefusal reason);
    void Detach(Member& member, SessionJoinRefusal reason);
    void StartReplay(std::uint64_t player, Member& member, std::uint64_t completed);
    void ServeCheckpoints();
    [[nodiscard]] bool HasFreePlace() const;
    void StartTransfer(std::uint64_t player, Member& member, const JoinCheckpoint& source);
    void Restart(Member& member);
    void Pump(Member& member);
    void Sweep();
    [[nodiscard]] bool Covered(std::uint64_t completed) const;
    [[nodiscard]] bool Stalled(const Member& member) const;
    [[nodiscard]] const History* Find(std::uint64_t tick) const;
    [[nodiscard]] std::size_t Joining() const;

    SessionJoinHostConfig m_config;
    // Makes the credentials.
    SessionCredential m_credentials{};
    SessionJoinHostHooks m_hooks;
    std::uint64_t m_completed = 0;
    std::uint64_t m_nextPlayer = 0;
    bool m_open = false;
    SessionTickRecord m_record;
    std::vector<Connection> m_connections;
    std::vector<Connection> m_closing;
    Members m_members;
    std::deque<History> m_history;
    std::size_t m_historyBytes = 0;
    struct HeldCheckpoint {
        std::uint64_t tick = 0;
        std::weak_ptr<const std::string> bytes;
    };
    std::vector<HeldCheckpoint> m_checkpoints;
    std::uint64_t m_ignoredInputs = 0;
    std::uint64_t m_otherEpochInputs = 0;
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

// What a player needs to return to its avatar. The credential is a secret.
struct SessionResume {
    std::uint64_t player = 0;
    SessionCredential credential{};
    // The last tick of the world that the player still has. Zero asks for a checkpoint.
    std::uint64_t completed_tick = 0;
    // Authority hash after that tick. Zero when the host did not ask for one there.
    std::uint64_t completed_hash = 0;
    // The player has had its avatar. Until then a host that forgot it cost it nothing.
    bool entered = false;
    // Counts the credentials that the host gave to this player.
    std::uint32_t credential_number = 0;
};

struct SessionJoinClientConfig {
    std::uint64_t fingerprint = 0;
    std::uint64_t rock_kit = 0;
    std::vector<luminumbra::mods::PackageIdentity> packages = {};
    // Set for a return. apply then continues the player's own world when the host still has
    // the records it missed. Otherwise restore replaces that world.
    std::optional<SessionResume> resume;
    // The secret of a key pair that the player keeps for this world. A host that knows its public
    // half gives the player its avatar back, also to another process. It never crosses the link,
    // and a return above does not use it.
    std::optional<SessionCredential> identity = std::nullopt;
    // The world that the player prepared. What proves the player holds for this one alone.
    SessionWorldInfo world = {};
    // The character to begin as in a first join; see SessionJoinRequest. One that is not a valid
    // id is not sent, which asks for the host's default.
    std::string character = {};
    std::size_t checkpoint_bytes = kMaxJoinCheckpointBytes;
    // Records applied per Poll. More than one lets a joiner catch up.
    std::size_t ticks_per_poll = 8;
    std::size_t buffered_ticks = 128;
    // Counted in Poll calls.
    std::uint64_t resend_polls = 30;
    std::uint64_t stall_polls = 900;
    // As in SessionJoinLimits.
    bool allow_public_plaintext = false;
};

class SessionJoinClient {
public:
    // Encrypts the link; see SessionLink.h.
    SessionJoinClient(std::shared_ptr<ILockstepTransport> link,
                      const SessionJoinClientConfig& config,
                      SessionJoinClientHooks hooks);
    SessionJoinClient(std::shared_ptr<SessionLink> link,
                      const SessionJoinClientConfig& config,
                      SessionJoinClientHooks hooks);
    ~SessionJoinClient();
    SessionJoinClient(const SessionJoinClient&) = delete;
    SessionJoinClient& operator=(const SessionJoinClient&) = delete;

    void Poll();
    // False unless the player's avatar is active. The host repeats the newest input for a
    // short time, then uses neutral input.
    bool SendInput(std::span<const std::uint8_t> bytes);
    // Gives up the join, or leaves the session for good. To return later, close the
    // transport instead.
    void Leave();

    [[nodiscard]] SessionJoinPhase phase() const {
        return m_phase;
    }
    [[nodiscard]] SessionJoinRefusal refusal() const {
        return m_refusal;
    }
    // What the host said about a Package refusal. Empty for any other.
    [[nodiscard]] const std::string& refusal_detail() const {
        return m_refusalDetail;
    }
    [[nodiscard]] std::uint64_t player() const {
        return m_request.player;
    }
    [[nodiscard]] std::uint64_t completed_tick() const {
        return m_completed;
    }
    // Zero without an active avatar. A new value makes every prediction and every input
    // from before it stale.
    [[nodiscard]] std::uint32_t epoch() const {
        return m_epoch;
    }
    // The prediction of the player's avatar. Each new epoch() resets it, so the caller
    // cannot forget to. It stays suspended while the avatar is not active, and after a
    // reset until the next full correction.
    void BindPrediction(std::weak_ptr<BodyPrediction> prediction);
    // Empty until the host has accepted the player, after Leave, and when forgotten().
    [[nodiscard]] std::optional<SessionResume> resume() const;
    // The host no longer knows a player that never had its avatar. It can join as a new one.
    [[nodiscard]] bool forgotten() const {
        return m_forgotten;
    }
    [[nodiscard]] std::size_t staged_bytes() const {
        return m_staged.size();
    }
    // Size of the checkpoint that the host sends. Zero before the answer, and for a return
    // that continues the player's own world.
    [[nodiscard]] std::size_t checkpoint_bytes() const {
        return m_accept.checkpoint_bytes;
    }

private:
    // Reaches the link, for tests that send frames that a client never would.
    friend struct SessionJoinTestPeer;
    // Opens the encrypted link first, then asks to join.
    void Ask();
    [[nodiscard]] SessionProofContext Context() const;
    void Handle(const SessionFrame& frame);
    void OnAccept(const SessionJoinAccept& accept);
    void OnPiece(SessionJoinPiece&& piece);
    void FinishTransfer();
    void Apply();
    void Acknowledge();
    void Fail(SessionJoinRefusal reason);
    void SetEpoch(std::uint32_t epoch);
    void UpdatePrediction();

    std::shared_ptr<SessionLink> m_link;
    std::weak_ptr<BodyPrediction> m_prediction;
    SessionJoinClientConfig m_config;
    SessionJoinClientHooks m_hooks;
    SessionJoinRequest m_request;
    SessionCredential m_credential{};
    std::uint32_t m_credentialNumber = 0;
    bool m_asked = false;
    // Set once this connection has answered a challenge.
    std::optional<SessionNonce> m_challenge;
    SessionJoinPhase m_phase = SessionJoinPhase::Requesting;
    SessionJoinRefusal m_refusal = SessionJoinRefusal::None;
    std::string m_refusalDetail;
    SessionJoinAccept m_accept;
    std::string m_staged;
    std::uint32_t m_nextPiece = 0;
    // Pieces that arrived ahead of m_nextPiece.
    std::map<std::uint32_t, std::vector<std::uint8_t>> m_early;
    std::map<std::uint64_t, SessionTickFrame> m_ticks;
    std::uint64_t m_completed = 0;
    // The caller has a world at m_completed.
    bool m_hasWorld = false;
    bool m_left = false;
    bool m_entered = false;
    bool m_forgotten = false;
    std::optional<SessionTickAck> m_verified;
    std::uint32_t m_epoch = 0;
    std::uint32_t m_sequence = 0;
    std::uint64_t m_polls = 0;
    std::uint64_t m_heard = 0;
};

} // namespace Luminumbra::Net
