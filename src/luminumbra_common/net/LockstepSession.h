#pragma once

// delay-based lockstep transport (engine-generic; NO client/game deps).
//
// WHY DELAY-BASED, NOT ROLLBACK (binding decision -- the deterministic runtime contract section 8,
// research worldgen-lockstep-sdfrt.md Area 2 takeaway 1, and decision 9):
//   Rollback netcode exists to hide input latency in reaction-critical COMPETITIVE
//   play; its price is N-tick re-simulation + a full world snapshot/restore every
//   frame. Our world tick includes chunk streaming, water, and physics, so rollback
//   re-simulation would be brutal -- and this is a co-op survival and exploration
//   game with no competitive latency demands. Rollback is therefore REJECTED,
//   permanently, for this title. We adopt the 1500-Archers delay-based model on the
//   30 Hz SimulationClock: a client's input for tick T is scheduled AHEAD and applied
//   at tick T+horizon; the session does not advance a tick until every peer's input
//   for it has arrived. The perceived-latency mitigations that make delay-based feel
//   good (render-side camera look, adaptive input horizon, server-paced speed control)
//   live elsewhere -- this transport carries only the quantized movement/action input
//   stream and the desync-oracle hash exchange.
//
// DETERMINISM INVARIANT (the load-bearing one -- documented design):
//   The ENTIRE adaptive-horizon / latency machinery is OUTSIDE what feeds the world
//   hash. Horizon adaptation is measured in TICKS (how many ticks an input arrived
//   late by), never in wall-clock; no std::chrono / RTT measurement is in the
//   tick-affecting path. The simulation a peer runs depends only on (seed, preset,
//   the ordered set of per-tick inputs) -- the same three inputs the LREC1 replay
//   reconstructs from. Two peers fed identical inputs converge to identical hashes;
//   the horizon only decides WHEN a tick is allowed to run, never WHAT it computes.
//
// DESYNC ORACLE: peers exchange world_hash + authoritative sub-hashes at the 30-tick
// checkpoint cadence (the same cadence the LREC1 replay uses). On a mismatch the
// session HALTS and finalizes the automatic bounded disk recording (via ReplayStream).
// Long recordings carry an explicit elided-prefix digest and diagnostic suffix.
// The dump's checkpoints carry the LOCAL hashes, and the divergent
// tick + section (terrain/water/entities) is recorded. This is the desync-repro
// artifact. Complete dumps can be re-run by --replay; rolled suffixes are explicitly
// diagnostic and cannot reconstruct the world from the seed alone.
//
// CLEAN DISCONNECT (regression review): a peer Bye or a socket close ENDS the session
// cleanly -- no hang, no crash, no infinite wait. The surviving side records the
// disconnect tick and stops; a clean disconnect is NOT a desync (there is no rejoin
// in v1).
//
// The transport is engine-generic: it knows about ticks, peers, opaque per-tick input
// blobs, and hash checkpoints. It knows NOTHING about voxels, biomes, cameras, or any
// game concept. The opaque input blob is exactly the InputRecord payload of LREC1.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../HashCheckpoint.h"
#include "ProtocolNegotiation.h"

namespace Luminumbra::Replay {
class QueuedReplayRecorder;
struct ReplayHeader;
struct BodyTickRecord;
struct BodyReplayBoot;
} // namespace Luminumbra::Replay

namespace Luminumbra::Net {

// --- On-wire protocol (fixed-width little-endian; mirrors ReplayStream's discipline:
// explicit per-byte shifts, length-prefixed strings/blobs, NO struct padding on the
// wire, NO float bit-twiddling -- hashes travel as their hex strings). ------------

inline constexpr char kLockstepMagic[5] = {'L', 'S', 'T', 'P', '1'};
inline constexpr std::uint16_t kLockstepProtocolVersion = 5;

// Message type tags (u8 on the wire).
enum class MessageType : std::uint8_t {
    Hello = 0x01, // handshake: protocol/version/seed/preset/tick-rate + client id
    Input = 0x02, // per-tick input: tick, client id, opaque input blob (empty ok)
    Hash = 0x03,  // periodic desync oracle: tick + world_hash + sub-hashes
    Bye = 0x04,   // clean disconnect: the disconnect tick
    // See LockstepResume.h. A peer that does not know a type ignores it.
    Ticket = 0x05,        // half of the key that a reconnect proves
    ResumeRequest = 0x06, // first on a new link: where this side stands
    ResumeProof = 0x07,   // answers the other side's ResumeRequest
};

// Handshake. Both peers send a Hello first; mismatched protocol/version/seed/preset/
// tick-rate/config identity is REJECTED LOUDLY before simulation begins.
struct HelloMsg {
    std::uint16_t protocol_version = kLockstepProtocolVersion;
    std::uint64_t seed = 0;
    std::string preset;
    std::uint16_t tick_rate_hz = 30;
    std::uint32_t client_id = 0; // the sender's id (0 = host, 1 = first remote)
    std::string system_config_identity;
    // Canonical resolved preset plus sorted data_root-relative dependency paths
    // and exact-byte file hashes (TerrainPresetLoadResult::preset_content_hash).
    std::string preset_content_hash;
    // Lockstep pacing/admission settings. Replication uses the defaults.
    std::uint32_t horizon_start = 3;
    std::uint32_t horizon_min = 3;
    std::uint32_t horizon_max = 10;
    std::uint64_t hash_cadence_ticks = 30;
    std::uint64_t max_frame_bytes = std::uint64_t{64} * 1024 * 1024;
    std::uint64_t retained_byte_limit = 0;
    std::uint64_t retained_message_limit = 0;
    SessionProtocol protocol = CurrentSessionProtocol();
};

// Shared admission check for lockstep and TCP remote replication.
// Client ids are validated separately by each host's slot policy.
[[nodiscard]] inline bool HelloMatches(const HelloMsg& local, const HelloMsg& peer) {
    return local.protocol_version == kLockstepProtocolVersion &&
           peer.protocol_version == local.protocol_version && peer.seed == local.seed &&
           peer.preset == local.preset && peer.tick_rate_hz == local.tick_rate_hz &&
           !local.system_config_identity.empty() && !peer.system_config_identity.empty() &&
           peer.system_config_identity == local.system_config_identity &&
           !local.preset_content_hash.empty() && !peer.preset_content_hash.empty() &&
           peer.preset_content_hash == local.preset_content_hash &&
           NegotiateSessionProtocol(local.protocol, peer.protocol).accepted;
}

// One client's input for one tick. The blob is OPAQUE (the game's per-tick input set's
// wire form; empty is valid and compact -- the headless server has none today).
struct InputMsg {
    std::uint64_t tick = 0;
    std::uint32_t client_id = 0;
    std::vector<std::uint8_t> inputs;
};

// The desync oracle exchange: a peer's authoritative hashes at a checkpoint tick. Mesh
// is excluded (derived render artifact); authoritative = terrain/water/entities, with
// the combined world_hash for the top-level compare.
// Replay and wire checkpoints have the same value contract. Sharing the immutable
// value lets the recorder retain it without copying potentially large strings.
using HashMsg = HashCheckpoint;

// Clean disconnect marker carrying the tick the sender stopped at.
struct ByeMsg {
    std::uint64_t tick = 0;
};

// Encode/decode helpers -- a message is [u8 type][u32 payload-len][payload]. Decoders
// return false on a short/garbled frame (truncation-robust, like the LREC1 cursor).
std::vector<std::uint8_t> EncodeHello(const HelloMsg& m);
std::vector<std::uint8_t> EncodeInput(const InputMsg& m);
std::vector<std::uint8_t> EncodeHash(const HashMsg& m);
std::vector<std::uint8_t> EncodeBye(const ByeMsg& m);

// Peeks the type of a framed message (false if the frame is too short to hold a tag).
bool PeekMessageType(const std::vector<std::uint8_t>& frame, MessageType& out_type);
// Refusal text when `frame` is a Hello of another lockstep version. It reads only the magic
// and the version, since every later byte belongs to a layout this build does not know.
// Empty for this version and for frames too damaged to name one.
[[nodiscard]] std::string UnsupportedHelloVersion(const std::vector<std::uint8_t>& frame);
bool DecodeHello(const std::vector<std::uint8_t>& frame, HelloMsg& out);
bool DecodeInput(const std::vector<std::uint8_t>& frame, InputMsg& out);
bool DecodeHash(const std::vector<std::uint8_t>& frame, HashMsg& out);
bool DecodeBye(const std::vector<std::uint8_t>& frame, ByeMsg& out);

// --- Transport seam ----------------------------------------------------------------
// A thin byte-stream abstraction over framed messages. Two impls: an in-process
// LoopbackTransport (gates/tests -- no real networking, no ports, no firewall flakiness)
// and a winsock2 TcpTransport (loopback + LAN). Framing is the transport's concern:
// SendMessage frames a complete message; TryReceiveMessage returns ONE complete framed
// message or false if none is currently available (non-blocking -- the session pumps it
// every tick rather than blocking the loop).
//  a per-frame delivery
// selector. State replication (Usercmd/Snapshot/Ack) sends UNRELIABLE (most-recent-
// wins; a dropped datagram is superseded); events/handshake/world-edits/chat send
// RELIABLE. The shared NetSocketsTransport used by GNS and Steam honours BOTH
// on one connection (k_nSteamNetworkingSend_Unreliable / _Reliable). Loopback/Tcp
// are always-reliable (a safe superset), so they ignore the flag. CI builds the
// GNS implementation; live GNS/Steam sessions require separate transport testing.
enum class FrameDelivery {
    Unreliable,
    Reliable
};

// Wire-protocol maximum for a single frame payload, enforced on send and receive.
inline constexpr std::size_t kMaxFramePayloadBytes = 64u * 1024u * 1024u;

// Remote receive queues admit only below this payload budget, so each direction holds
// less than 256 KiB + one maximum frame. Cap entries too, including empty frames.
inline constexpr std::size_t kReceiveQueueByteBudget = 256u * 1024u;
inline constexpr std::size_t kReceiveQueueFrameLimit = 1024;
static_assert(kMaxFramePayloadBytes <=
              (std::numeric_limits<std::size_t>::max)() - kReceiveQueueByteBudget);

[[nodiscard]] inline bool HasReceiveQueueCapacity(std::size_t queued_bytes,
                                                  std::size_t queued_frames) {
    return queued_bytes < kReceiveQueueByteBudget && queued_frames < kReceiveQueueFrameLimit;
}

// Protocol receive work shared through adapters. Backend read-ahead keeps its
// separate existing bounds. Count empty polls and stop after 256 KiB plus one
// frame bounded by kMaxFramePayloadBytes, with at most 1024 polls in all.
struct FrameReceiveBudget {
    std::size_t polls_left = kReceiveQueueFrameLimit;
    std::size_t payload_bytes = 0;

    [[nodiscard]] bool CanPoll() const {
        return polls_left != 0 && payload_bytes < kReceiveQueueByteBudget;
    }
};

enum class FrameReceiveResult {
    Frame,
    Empty,
    Yield
};

class ILockstepTransport {
public:
    virtual ~ILockstepTransport() = default;

    // Sends one complete message frame. Refusal classes:
    // - Oversized for this transport: terminal, rejected before writing any bytes.
    // - Permanent backend failure or disconnection: terminal; closes after draining.
    // - Temporary capacity: transient, accepts no bytes; retry the same bytes.
    // After false, check min(kMaxFramePayloadBytes, MaxFramePayloadBytes()), drain
    // received frames, then check IsPeerConnected(): an in-limit frame with a still
    // connected peer can be retried unchanged. In-process transports never refuse
    // for capacity. Buffered received frames precede closure reporting.
    // NOTE: named SendFrame (not SendMessage) deliberately -- <windows.h> #defines
    // SendMessage to SendMessageA/W, which would rename this virtual under the macro.
    // `delivery` defaults to Reliable so existing callers (lockstep) are unchanged.
    virtual bool SendFrame(const std::vector<std::uint8_t>& frame,
                           FrameDelivery delivery = FrameDelivery::Reliable) = 0;

    [[nodiscard]] virtual std::size_t MaxFramePayloadBytes() const {
        return kMaxFramePayloadBytes;
    }

    // Receive/reconstruction capacity. Backends use the same cap in both
    // directions by default; adapters with directional limits must forward both.
    [[nodiscard]] virtual std::size_t MaxReceiveFramePayloadBytes() const {
        return MaxFramePayloadBytes();
    }

    // Non-blocking: pops ONE complete framed message into `out` and returns true, or
    // returns false if none is available right now. A clean peer close is reported via
    // IsPeerConnected==false (NOT via a thrown error / hang).
    virtual bool TryReceiveFrame(std::vector<std::uint8_t>& out) = 0;

    // Always-reliable transports retain compatibility with the original receive seam.
    virtual bool TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                             FrameDelivery& delivery) {
        delivery = FrameDelivery::Reliable;
        return TryReceiveFrame(out);
    }

    // Adapters that consume control frames override this method and pass the
    // same budget to their source. Yield preserves queued data and is not EOF.
    virtual FrameReceiveResult TryReceiveFrameWithDeliveryBounded(std::vector<std::uint8_t>& out,
                                                                  FrameDelivery& delivery,
                                                                  FrameReceiveBudget& budget) {
        if (!budget.CanPoll())
            return FrameReceiveResult::Yield;
        --budget.polls_left;
        if (!TryReceiveFrameWithDelivery(out, delivery))
            return FrameReceiveResult::Empty;
        // Cap the final frame charge to avoid overflow from a broken transport.
        budget.payload_bytes += (std::min)(out.size(), kReceiveQueueByteBudget);
        return FrameReceiveResult::Frame;
    }

    virtual void CloseWithReason(const std::string&) {
        Close();
    }

    // True while the peer end is still attached. A clean disconnect flips this false.
    [[nodiscard]] virtual bool IsPeerConnected() const = 0;

    // Marks this end disconnected (so the peer observes IsPeerConnected==false).
    virtual void Close() = 0;

    // True when reliable frames arrive once each and in the order they were sent. Wrappers
    // forward it.
    [[nodiscard]] virtual bool KeepsFrameOrder() const {
        return true;
    }

    // True when others can read the frames: no encryption, and a peer outside this machine
    // and the local network. Wrappers forward it.
    [[nodiscard]] virtual bool IsPublicPlaintext() const {
        return false;
    }

    // From now on a longer frame from the peer closes this end, before any room is made for it.
    // Wrappers forward it. A transport that bounds its frames in another way can ignore it.
    virtual void LimitReceiveFrames(std::size_t payload_bytes) {
        (void)payload_bytes;
    }

    // The network address of the peer without its port, so that one address cannot take every
    // connection. Empty when it is unknown. Wrappers forward it.
    [[nodiscard]] virtual std::string PeerAddress() const {
        return {};
    }
};

// --- Single-listen-socket connection acceptor ( dedicated-server shape) --------
// A server that hosts N players on ONE port needs ONE listen socket that accepts N
// incoming connections, fanning EACH into its own transport (which the caller then
// registers via ReplicationServer::AddClient with a distinct client id). This is the
// real dedicated-server accept shape, replacing the old "one port per client, one
// connection per Listen" scheme. The concrete impl is TcpListener; the seam is
// abstract so the test/gate (and a future GNS/Steam listener) share it.
class IConnectionAcceptor {
public:
    virtual ~IConnectionAcceptor() = default;

    // Non-blocking: accepts ONE pending inbound connection and returns a transport
    // owning JUST that connection, or nullptr if none is pending right now (the caller
    // polls each tick). A returned transport is independent of every other accepted one
    // and of the listen socket -- closing/destroying it never touches the listener.
    virtual std::unique_ptr<ILockstepTransport> AcceptOne() = 0;
};

// In-process loopback: a pair of transports sharing two byte-queues (A->B, B->A). No
// sockets. Created via MakeLoopbackPair so the two ends share the same backing queues.
class LoopbackTransport final : public ILockstepTransport {
public:
    struct Channel {
        // Both ends are in-process, so no untrusted peer can enqueue frames here.
        // Remote receive bounds do not apply to this queue.
        std::deque<std::vector<std::uint8_t>> queue; // complete framed messages
        bool open = true;
    };

    // Constructs one end: it SENDS into `tx` and RECEIVES from `rx` (the peer is the
    // mirror image). Channels are shared_ptr so both ends see the same queues/open flag.
    LoopbackTransport(std::shared_ptr<Channel> tx, std::shared_ptr<Channel> rx);

    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override;
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override;
    [[nodiscard]] bool IsPeerConnected() const override;
    void Close() override;

private:
    std::shared_ptr<Channel> m_tx;
    std::shared_ptr<Channel> m_rx;
};

// Builds two LoopbackTransports wired back-to-back (a's tx is b's rx and vice versa).
std::pair<std::unique_ptr<LoopbackTransport>, std::unique_ptr<LoopbackTransport>>
MakeLoopbackPair();

// --- Outbound backpressure queue ---------------------------------------------------
// A bounded outbound byte buffer that REPLACES the old WSAEWOULDBLOCK busy-spin in
// TcpTransport::SendFrame. Framed bytes are appended whole and NEVER dropped. DrainOnce
// pushes the queued bytes through a non-blocking `send_some` sink, advancing only while
// the sink makes progress and STOPPING (not spinning) the moment it would-blocks -- the
// unsent remainder stays queued for a later drain. A high-water mark signals when the
// producer should apply backpressure (a bounded blocking wait on writability) rather
// than let the queue grow without bound; it NEVER causes a drop.
struct OutboundByteQueue {
    static constexpr std::size_t kDefaultHighWaterBytes = 4u * 1024u * 1024u; // 4 MiB

    std::vector<std::uint8_t> buf; // pending bytes; the live window is [off, buf.size())
    std::size_t off = 0;           // consumed-prefix offset (compacted away on Append)
    std::size_t high_water = kDefaultHighWaterBytes;

    [[nodiscard]] bool Empty() const {
        return off >= buf.size();
    }
    [[nodiscard]] std::size_t PendingBytes() const {
        return buf.size() - off;
    }
    [[nodiscard]] bool OverHighWater() const {
        return PendingBytes() >= high_water;
    }

    // Appends one complete frame's bytes (caller has already length-prefixed). Compacts
    // the consumed prefix first so the buffer never accumulates already-sent bytes.
    void Append(const std::uint8_t* data, std::size_t n) {
        if (off > 0) {
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(off));
            off = 0;
        }
        buf.insert(buf.end(), data, data + n);
    }

    // Drains via `send_some(data, len) -> int`:  >0 bytes accepted (progress; keep
    // going), 0 would-block (STOP -- no busy-spin -- remainder retained), <0 fatal.
    // Returns 1 fully drained, 0 would-block (bytes remain), -1 fatal. NEVER drops.
    template<typename SendSome>
    int DrainOnce(SendSome&& send_some) {
        while (off < buf.size()) {
            const int n = send_some(buf.data() + off, buf.size() - off);
            if (n < 0)
                return -1;
            if (n == 0)
                return 0;
            off += static_cast<std::size_t>(n);
        }
        buf.clear();
        off = 0;
        return 1;
    }
};

// Real TCP transport (loopback + LAN scope, ONE remote). Length-prefixed frames over a
// blocking-but-polled stream socket: SendFrame writes [u32 LE frame-len][frame] and
// TryReceiveFrame non-blockingly reassembles one complete frame from a receive buffer.
// Uses Winsock on Windows and POSIX sockets elsewhere. The public framing and polling
// contract is identical on every supported platform.
class TcpTransport final : public ILockstepTransport {
public:
    TcpTransport();
    ~TcpTransport() override;

    TcpTransport(const TcpTransport&) = delete;
    TcpTransport& operator=(const TcpTransport&) = delete;

    // Client: connect to host:port (blocking up to timeout_ms).
    bool Connect(const std::string& host, std::uint16_t port, int timeout_ms = 10000);

    // wraps an already-accepted connection socket (handed out by TcpListener's
    // single-listen-socket fan-out) as a ready transport -- adopts the socket, sets it
    // non-blocking, and owns ONLY that connection (no listen socket). Returns nullptr if
    // `sock` is invalid. `sock` is a native SOCKET cast to intptr_t (-1 = none).
    static std::unique_ptr<TcpTransport>
    FromAcceptedSocket(std::intptr_t sock, std::size_t first_frame_limit = kMaxFramePayloadBytes);

    // Diagnostics only: read-only buffer accounting, with no polling or I/O.
    // receive_bytes includes the consumed prefix until compaction or full drain.
    struct BufferDiagnostics {
        std::size_t receive_bytes;
        std::size_t receive_capacity;
        std::size_t consumed_receive_bytes;
        std::size_t pending_send_bytes;
    };
    [[nodiscard]] BufferDiagnostics GetBufferDiagnostics() const {
        return {
            m_recv_buffer.size(), m_recv_buffer.capacity(), m_recv_offset, m_send_q.PendingBytes()};
    }

    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override;
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override;
    [[nodiscard]] bool IsPeerConnected() const override;
    void Close() override;
    [[nodiscard]] bool IsPublicPlaintext() const override;
    void LimitReceiveFrames(std::size_t payload_bytes) override;
    [[nodiscard]] std::string PeerAddress() const override;
    // Loopback, private and link-local IPv4 addresses, in host byte order.
    [[nodiscard]] static bool IsLocalAddress(std::uint32_t address);

private:
    std::size_t ReceiveBytesNeeded(); // validates the prefix; closes on an oversized frame
    void CompactReceiveBuffer();      // discard consumed bytes only before another socket read
    bool PumpRecv();                  // bounded read-ahead; stops at a complete frame or EOF/error
    int FlushSendNonBlocking();       // drains m_send_q via non-blocking send; -1 = fatal/peer-gone

    std::intptr_t m_socket = -1; // SOCKET (winsock) / fd; -1 = none
    bool m_peer_closed = false;
    std::size_t m_first_frame_limit = kMaxFramePayloadBytes;
    // For every frame, until the transport closes.
    std::size_t m_frame_limit = kMaxFramePayloadBytes;
    [[nodiscard]] std::size_t FrameLimit() const {
        return m_first_frame_limit < m_frame_limit ? m_first_frame_limit : m_frame_limit;
    }
    std::vector<std::uint8_t> m_recv_buffer; // accumulates partial frames and bounded read-ahead
    std::size_t m_recv_offset = 0;           // first unread byte; consuming a frame moves no bytes
    OutboundByteQueue m_send_q;              // bounded outbound queue; no busy-spin
};

// Real TCP acceptor: ONE listen socket, N accepted connections -- the actual
// dedicated-server shape. Bind+listen ONCE on a single port with a backlog for N pending
// clients, then AcceptOne each into its OWN TcpTransport (which the caller registers
// via ReplicationServer::AddClient with a distinct id). This REPLACES the old
// one-port-per-client scheme where every client needed its own listening transport on a
// separate base_port+K port. The listen socket is non-blocking so AcceptOne never stalls
// the server tick; AcceptOneBlocking waits (select-bounded) for the next connection for a
// startup/test accept loop. Uses Winsock on Windows and POSIX sockets elsewhere.
class TcpListener final : public IConnectionAcceptor {
public:
    TcpListener();
    ~TcpListener() override;

    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    // Bind+listen on `port` (0 = OS-assigned ephemeral; read back via port), with a
    // backlog sized for the expected concurrent client count. Returns false on failure.
    bool Listen(std::uint16_t port, int backlog, const std::string& address);

    // Non-blocking: accepts ONE pending connection into its own transport, or nullptr if
    // none is pending right now. Returned as the IConnectionAcceptor base.
    std::unique_ptr<ILockstepTransport> AcceptOne() override;
    // Reject oversized first frames at the TCP prefix, before buffering the payload.
    std::unique_ptr<TcpTransport> AcceptOne(std::size_t first_frame_limit);

    // Blocks (bounded by timeout_ms via select) for the next inbound connection, then
    // accepts it. Returns nullptr on timeout / error. Convenience for accept loops/tests.
    std::unique_ptr<TcpTransport> AcceptOneBlocking(int timeout_ms);

    [[nodiscard]] bool IsListening() const {
        return m_listen_socket >= 0;
    }
    // The actual bound port (host byte order). Meaningful after a successful Listen,
    // including when Listen(0) picked an ephemeral port.
    [[nodiscard]] std::uint16_t port() const {
        return m_port;
    }
    void Close();

private:
    std::intptr_t m_listen_socket = -1; // SOCKET (winsock) / fd; -1 = none
    std::uint16_t m_port = 0;           // actual bound port (host byte order)
};

// --- Session configuration ---------------------------------------------------------

struct LockstepConfig {
    std::uint64_t seed = 0;
    std::string preset = "default";
    std::uint16_t tick_rate_hz = 30;
    std::uint32_t local_client_id = 0; // 0 = host, 1 = the one remote (v1 scope: <= 2)
    std::uint32_t peer_client_id = 1;
    std::string system_config_identity;
    std::string preset_content_hash;

    // Adaptive input horizon (in TICKS -- never wall-clock). Input for tick T is applied
    // at T+horizon. Starts at kStart; GROWS by 1 (up to kMax) when a peer input for the
    // tick the session wants to run is not yet present (a late/slow peer), and SHRINKS by
    // 1 (down to kMin) after kSlackTicksToShrink consecutive ticks where the peer input
    // was already buffered ahead (slack returned). Beyond kMax the session PAUSES visibly
    // (WaitingForPeer) rather than desyncing -- a hard ceiling, never a guess. The horizon
    // affects only WHEN a tick runs, never WHAT it computes, so it is hash-neutral.
    std::uint32_t horizon_start = 3;
    std::uint32_t horizon_min = 3;
    std::uint32_t horizon_max = 10;
    std::uint32_t slack_ticks_to_shrink = 30; // ~1s of comfortable slack before shrinking

    // Desync-oracle hash exchange cadence (ticks). Reuses the LREC1 30-tick checkpoint
    // cadence so the dump's checkpoints line up with the recorded replay's.
    std::uint64_t hash_cadence_ticks = 30;

    // Maximum encoded Input/Hash frame size to negotiate with the transport and
    // remote. Smaller values allow a smaller derived retention budget.
    std::size_t max_frame_payload_bytes = kMaxFramePayloadBytes;

    // Zero derives the budget from the negotiated frame size, both input horizons,
    // and checkpoint window. Nonzero budgets must fit ALL permitted messages or
    // Handshake fails. One remote means per-peer and aggregate bounds are identical.
    std::size_t peer_retained_byte_limit = 0;
    std::size_t peer_retained_message_limit = 0;
    // Immutable fresh boot captured by the authority owner before tick one.
    // Omission retains legacy diagnostics for engine-generic callers.
    std::shared_ptr<const Replay::ReplayHeader> replay_header = nullptr;
    SessionProtocol protocol = CurrentSessionProtocol();
    // Pause on a lost link, until Reconnect, instead of ending. Both sides must ask for it.
    // Has no effect over a link that would show the key to the internet.
    bool reconnect = false;
};

// Construct the same negotiated Hello for sessions and single-process drivers.
HelloMsg MakeLockstepHello(const LockstepConfig& config,
                           std::size_t transport_frame_limit = kMaxFramePayloadBytes);

// Outcome of a tick-advance attempt.
enum class TickOutcome {
    Advanced,         // a tick ran (all peer inputs present); world advanced by one tick
    WaitingForPeer,   // input, receive work or closure is pending -- caller pumps again
    Desync,           // a hash mismatch was detected -- session HALTED, dump emitted
    PeerDisconnected, // a clean Bye/close -- session ENDED cleanly (not a desync)
    Finished,         // tick budget reached, pending sends accepted and receive drain empty
    Suspended,        // the link is lost; no tick runs until Reconnect (LockstepConfig::reconnect)
};

// The result the host/driver acts on each pump.
struct TickResult {
    TickOutcome outcome = TickOutcome::WaitingForPeer;
    std::uint64_t tick = 0; // the tick this result concerns
    std::vector<std::uint8_t>
        local_inputs; // inputs to APPLY for this tick (local + peer merged opaque set)
    bool ran_hash_exchange = false; // a HashMsg was sent/queued at this tick
};

// Snapshot of session status (telemetry only -- none of this feeds the hash).
struct LockstepStatus {
    std::uint64_t agreed_tick = 0; // last tick the session has run
    std::uint32_t horizon = 3;     // current adaptive horizon (ticks)
    bool handshaken = false;
    bool desynced = false;
    bool peer_disconnected = false;
    std::uint64_t disconnect_tick = 0;     // tick at which the peer disconnected (if any)
    std::uint64_t desync_tick = 0;         // divergence tick (if desynced)
    std::string desync_section;            // terrain/water/entities/world_hash
    std::string dump_path;                 // LREC1 dump path on desync
    std::uint64_t late_input_events = 0;   // how many times the peer input arrived late
    std::uint32_t max_horizon_reached = 3; // peak horizon over the session
    std::string handshake_error;
    std::uint64_t rejected_peer_messages = 0; // invalid, stale or conflicting
    std::string replay_error;                 // diagnostics only; never changes tick/hash outcomes
    bool resumable = false;                   // a lost link now suspends instead of ending
    bool suspended = false;
    bool reconnecting = false;   // a new link waits for the other side's proof
    std::uint32_t epoch = 0;     // links used so far; 0 before the handshake
    std::string reconnect_error; // why the last Reconnect failed; empty while it can succeed
};

// Const diagnostics for all retained session history (no polling or I/O).
struct LockstepAdmissionStatus {
    std::size_t input_ticks = 0;
    std::size_t peer_inputs = 0;
    std::size_t peer_hashes = 0;
    std::size_t retained_bytes = 0;
    std::uint64_t confirmed_hash_tick = 0;
    std::size_t frame_limit = 0;
    std::size_t message_limit = 0;
    std::size_t byte_limit = 0;
    std::size_t applied_inputs = 0;
    std::size_t applied_input_bytes = 0;
    std::size_t local_hashes = 0;
    std::uint64_t checkpoint_window = 0;
    std::size_t replay_bytes = 0;
    std::size_t replay_byte_limit = 0;
    std::size_t replay_segments = 0;
};

// Allocation-free capacity query for one additional encoded peer frame.
// Session admission uses the same check before decoding Input or Hash.
[[nodiscard]] inline bool HasPeerRetentionCapacity(const LockstepAdmissionStatus& usage,
                                                   std::size_t bytes) {
    return usage.peer_inputs < usage.message_limit &&
           usage.peer_hashes < usage.message_limit - usage.peer_inputs &&
           usage.retained_bytes <= usage.byte_limit &&
           bytes <= usage.byte_limit - usage.retained_bytes;
}

// The host side provides per-tick local inputs and applies the agreed input set. These
// simulation callbacks and optional replay sink keep the session engine-generic.
// (The headless server passes empty inputs and an apply that just steps the world.)
// The lower client ID controls the first external typed key. Source IDs
// are independent, so the confirmed replay order can differ from peer order.
[[nodiscard]] std::uint32_t LockstepBodySource(const Replay::BodyReplayBoot& boot, bool first);

struct LockstepHooks {
    // Returns the LOCAL client's opaque input blob for `tick` (empty allowed). Called
    // once when the session schedules the local input for that tick.
    std::vector<std::uint8_t> (*collect_local_input)(std::uint64_t tick, void* user) = nullptr;

    // Applies the agreed merged input set and advances the simulation by exactly one
    // tick. Returns true on success. `merged` is the concatenation of all peers' opaque
    // blobs for this tick in ascending client-id order (deterministic ordering).
    bool (*apply_and_step)(std::uint64_t tick,
                           const std::vector<std::uint8_t>& merged,
                           void* user) = nullptr;

    // Captures the LOCAL authoritative hashes at `tick` for the oracle exchange + dump.
    void (*capture_hashes)(std::uint64_t tick, HashMsg& out, void* user) = nullptr;

    void* user = nullptr;

    // Optional additional replay sink, called once per executed tick. The hash
    // pointer is nonnull at checkpoints. Append synchronously to a caller-owned,
    // bounded streaming sink; do not accumulate records in memory. Never changes
    // simulation state. Automatic bounded desync recording does not use this sink.
    void (*record_replay_tick)(std::uint64_t tick,
                               const std::vector<std::uint8_t>& merged,
                               const HashMsg* hash,
                               void* user) = nullptr;

    // Borrow the consumed tick's schedule digest; null means regions disabled.
    // The automatic recorder copies the fixed 16 bytes before returning.
    const std::string* (*region_schedule_digest)(void* user) = nullptr;

    // Body sessions only. Receives both agreed external slots. Fills the
    // committed gap, late decisions and recomputed AI before any sink runs.
    bool (*apply_body_step)(Replay::BodyTickRecord& input, void* user) = nullptr;
};

struct LockstepResumeRequest;

// --- LockstepSession ---------------------------------------------------------------
// Drives one end of a 2-peer (<=2 clients, ONE remote) delay-based lockstep session
// over an ILockstepTransport. Construct, Handshake, then PumpTick in a loop until it
// returns Finished / Desync / PeerDisconnected. The host is the sim authority; both
// sides tick the same world and exchange hashes.
//
// SCOPE: lockstep is intentionally the
// determinism-ORACLE, REPLAY, and SMALL-CO-OP path only -- it is NOT a scale path.
// Shared-fate input gating (one slow peer stalls all) and the all-or-nothing desync
// HALT make lockstep-at-scale a non-goal; any headcount above the
// documented small-co-op cap routes to server-authoritative delta replication instead.
// The desync-oracle hash exchange remains the determinism oracle.
class LockstepSession {
public:
    LockstepSession(LockstepConfig config, ILockstepTransport* transport, LockstepHooks hooks);
    ~LockstepSession();

    // Exchanges Hello and validates protocol/version/seed/preset/tick-rate/config identity.
    // Returns false on a mismatch (rejected loudly) or a peer that never said Hello.
    // Connected pending/send refusals may retry; identity/protocol refusal is terminal.
    // For LoopbackTransport both ends must have sent their Hello before either completes;
    // the host typically Handshakes both sides in the gate's single-process driver.
    bool Handshake();

    // Advances the session by AT MOST one tick. Receives at most
    // kReceiveQueueFrameLimit frames/polls and less than kReceiveQueueByteBudget
    // plus one maximum frame's payload per call, shared by all nested drains.
    // Pending messages stay in the transport for later calls. Then:
    //  - if an available peer hash mismatched an executed cadence tick -> Desync (HALT + dump);
    //  - otherwise, after draining through Bye's executed tick, or when a closed
    //    transport has no buffered input for the wanted tick -> PeerDisconnected;
    //  - if the peer's input for the wanted tick is present -> Advanced (world stepped,
    //    hashes exchanged at the cadence);
    //  - else -> WaitingForPeer (horizon grows; caller pumps again after sending/recving).
    // Input/hash transient refusals retain the encoded bytes in a bounded FIFO;
    // each pump retries them before newer sends. Terminal refusals or a full FIFO
    // disconnect. Bye follows a final FIFO flush; a still-pending FIFO closes instead.
    // `budget_ticks` is the total tick count to run; returns Finished once reached
    // and all pending outbound frames have been accepted, after an empty receive poll.
    TickResult PumpTick(std::uint64_t budget_ticks);

    // Flushes pending sends, sends Bye only if flushed, then drains before closing.
    // Shares PumpTick's receive bounds. If saturated, keep the session/transport
    // alive and call Disconnect or PumpTick again until Status is terminal.
    // No further simulation runs after a local close request. Idempotent.
    // Also gives up a suspended session, which otherwise waits without limit.
    void Disconnect();

    // Takes a suspended session up again over a new link. Both sides must call it, then keep
    // calling PumpTick: ticks run again once each has proven to the other that it knows the
    // key of this session. What the old link lost is sent again, so no input is collected
    // twice and no hash goes unchecked. A link that fails the proof is closed and the session
    // stays suspended, so another can be tried. A newer call replaces an unfinished one.
    // The old link is no longer used once the session is suspended. False when it is not
    // suspended or the link is unusable. A process that lost its world cannot come back this
    // way; continuing sessions (SessionJoin.h) can admit it again.
    bool Reconnect(ILockstepTransport* transport);

    // Blocking recording barrier for explicit persistence/lifecycle boundaries.
    // PumpTick never waits for recording. Returns false for an incomplete replay.
    bool FlushReplayRecorder();

    [[nodiscard]] LockstepStatus Status() const {
        return m_status;
    }
    [[nodiscard]] std::uint64_t AgreedTick() const {
        return m_agreed_tick;
    }
    [[nodiscard]] std::uint32_t Horizon() const {
        return m_horizon;
    }
    [[nodiscard]] LockstepAdmissionStatus AdmissionStatus() const;

    // Const allocation diagnostic for a retained checkpoint; includes the four
    // strings' inline capacities. Lookup is logarithmic and never runs per frame.
    [[nodiscard]] std::optional<std::size_t> PeerHashStringCapacity(std::uint64_t tick) const;

    // Where a desync dump is written. Defaults to a temp path; set before PumpTick to
    // direct the gate's dump to a known artifact location.
    void SetDumpPath(const std::string& path);

private:
    // Public Handshake/PumpTick/Disconnect own one receive budget; nested send
    // refusals and closure never replenish it. Charge even empty/malformed frames
    // and failed polls. Byte overshoot is at most one transport-bounded frame.
    struct ReceiveWork {
        std::size_t polls_left = kReceiveQueueFrameLimit;
        std::size_t payload_bytes = 0;
    };
    ReceiveWork m_receive_work;
    bool m_receive_drain_pending = false;
    bool m_disconnect_pending = false;

    // Drains within the caller's remaining budget. A quota yield is not EOF:
    // closure and storage release wait for an actual empty poll (or desync).
    // Returns false only for a fatal state, not for saturation.
    bool DrainPeerMessages();

    struct PeerCheckpoint {
        HashMsg hash;
        bool compared = false;
    };
    // Compares once, then releases strings while keeping the confirmation marker.
    bool ComparePeerHash(PeerCheckpoint& checkpoint);

    // Bounds use subtraction to avoid overflowing near the last representable tick.
    [[nodiscard]] bool IsWithinPeerLookahead(std::uint64_t tick) const;
    [[nodiscard]] bool IsRetainedPeerCheckpoint(std::uint64_t tick) const;
    [[nodiscard]] bool CanRetainPeerFrame(std::size_t bytes) const;
    bool ConfigureRetention(const HelloMsg& mine, const HelloMsg& peer);
    void PruneDiagnosticHistory();
    void PruneConfirmedPeerHashes();
    void PruneConsumedInputs();
    void ReleaseRetainedMessages();

    // Schedules + sends the local input for `tick` (collect hook), buffering it locally.
    bool ScheduleLocalInput(std::uint64_t tick);

    // True means accepted by the transport or retained for ordered retry.
    bool SendOrQueueFrame(std::vector<std::uint8_t> frame);
    // Stops at the first transient refusal; false means a terminal disconnect.
    bool FlushPendingOutbound();

    // Compares available peer hashes before closing and recording a sticky disconnect.
    // With LockstepConfig::reconnect, a link that closed by itself only suspends.
    void TransportDisconnected(std::optional<std::uint64_t> stop_tick = std::nullopt);

    [[nodiscard]] bool CanResume() const;
    bool SendTicket();
    void ReceiveTicket(const std::vector<std::uint8_t>& frame);
    void Suspend();
    // Advances an unfinished Reconnect. True once ticks may run again.
    bool PumpResume();
    bool RefuseResume(const char* reason);
    // Sends again what the other side lacks. False when that is no longer kept.
    [[nodiscard]] bool HistoryCovers(const LockstepResumeRequest& peer) const;
    bool ResendTo(const LockstepResumeRequest& peer);

    // Emits the LREC1 desync dump of the local session up to `divergence_tick`.
    void EmitDesyncDump(std::uint64_t divergence_tick, const std::string& section);
    bool OpenReplayRecorder();
    void RecordReplayTick(std::uint64_t tick,
                          std::shared_ptr<const std::vector<std::uint8_t>> merged,
                          std::shared_ptr<const HashMsg> hash);

    LockstepConfig m_config;
    ILockstepTransport* m_transport = nullptr;
    LockstepHooks m_hooks;

    std::uint32_t m_horizon = 3;
    std::uint64_t m_agreed_tick = 0;                   // last tick run (0 = none yet)
    std::uint64_t m_local_input_scheduled_through = 0; // highest tick with sent/queued local input
    std::uint32_t m_consecutive_slack_ticks = 0;

    // At most 1024 frames and 64 MiB of encoded bytes, including framing overhead.
    static constexpr std::size_t kPendingOutboundFrameLimit = 1024;
    static constexpr std::size_t kPendingOutboundByteLimit = kMaxFramePayloadBytes;
    std::deque<std::vector<std::uint8_t>> m_pending_outbound;
    std::size_t m_pending_outbound_bytes = 0;

    // Buffered inputs keyed by tick: each tick holds the local + peer opaque blobs by
    // client id (ordered map => deterministic merge order). std::map (ORDERED) is used
    // deliberately so the merged-input concatenation order is stable -- an unordered_map
    // would be a hash-order desync hazard (the Factorio lesson).
    // At most horizon_max local entries plus the shared peer entry
    // budget; each tick admits only the configured local and remote client ids.
    std::map<std::uint64_t, std::map<std::uint32_t, std::vector<std::uint8_t>>> m_inputs;
    std::size_t m_peer_input_count = 0;
    std::size_t m_retained_peer_bytes = 0;
    std::uint64_t m_confirmed_peer_hash_tick = 0;
    std::uint64_t m_body_final_tick = 0;
    bool ApplyBodyInputs(std::uint64_t tick,
                         const std::map<std::uint32_t, std::vector<std::uint8_t>>& slots,
                         std::vector<std::uint8_t>& consumed);

    // Execution pauses at the checkpoint window until the oldest hash confirms.
    // Admission additionally reserves both horizons of remote lead. All limits
    // are checked for overflow before any scheduling/allocation at handshake.
    std::uint64_t m_checkpoint_window = 0;
    std::size_t m_peer_message_limit = 0;
    std::size_t m_peer_byte_limit = 0;
    std::size_t m_frame_limit = kMaxFramePayloadBytes;

    // Only unconfirmed checkpoints plus the bounded diagnostic suffix are kept.
    std::map<std::uint64_t, std::shared_ptr<const HashMsg>> m_local_hashes;
    // At most the checkpoint window plus both horizons of checkpoint lead,
    // also subject to the shared peer message-count and encoded-byte budgets.
    std::map<std::uint64_t, PeerCheckpoint> m_peer_hashes;

    // Diagnostic suffix: at most kReceiveQueueFrameLimit ticks and
    // kMaxFramePayloadBytes payload bytes, independent of session duration.
    // Before pruning, one merged tick adds at most two maximum frame payloads.
    // Automatic replay recording streams to bounded disk segments instead.
    static_assert(kMaxFramePayloadBytes <= (std::numeric_limits<std::size_t>::max)() / 3);
    std::deque<InputMsg> m_applied_inputs;
    std::size_t m_applied_input_bytes = 0;
    std::unique_ptr<Replay::QueuedReplayRecorder> m_replay;
    bool m_replay_open = false;
    bool m_replay_failed = false;

    // Reconnect only. The tickets and the key never leave this object except as described in
    // LockstepResume.h. At most two maximum horizons of sent inputs are kept: neither side
    // can lack more.
    struct ResumeState;
    std::unique_ptr<ResumeState> m_resume;

    LockstepStatus m_status;
    std::string m_dump_path;
    std::optional<std::uint64_t> m_received_bye_tick;
    std::optional<std::uint64_t> m_transport_close_admission_tick;
    std::uint64_t m_bye_admission_tick = 0;
    bool m_hello_sent = false;
    bool m_handshaken = false;
    bool m_disconnected = false; // local end issued/observed a disconnect
};

} // namespace Luminumbra::Net
