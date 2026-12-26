#pragma once

// Wire frames for joining and rejoining a running session. Engine-generic: the checkpoint
// and the per-player inputs are opaque bytes. Every decoder refuses truncated, oversized,
// trailing and out-of-range input before it allocates from a received length.

#include "../mods/PackageIdentity.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Net {

// Changes whenever a join frame or its meaning changes.
// 7: the 64-bit world check (SessionTickAck::hash, the history hashes and the completed
// hash) uses a binary digest including item state in hands, visitor inventories and stores.
// The frame layouts did not change. A peer on 6 would report incompatible text hashes.
inline constexpr std::uint16_t kSessionJoinVersion = 7;
// No request is larger, even with the most packages. A host can refuse a larger first frame
// before it buffers anything.
inline constexpr std::size_t kMaxSessionJoinRequestBytes =
    256 + luminumbra::mods::PackageIdentity::kMaxCount *
              (1 + luminumbra::mods::PackageIdentity::kMaxIdBytes + sizeof(std::uint64_t));
// Announced instead of a lockstep version, so only players of this protocol pick the host.
inline constexpr std::uint16_t kSessionDiscoveryProtocol = 0x100 + kSessionJoinVersion;
inline constexpr std::size_t kMaxSessionPlayers = 64;
inline constexpr std::size_t kMaxJoinPieceBytes = 64u * 1024u;
// Checkpoint pieces a host may have in flight to one player, and a player may hold early.
inline constexpr std::size_t kMaxJoinPieceWindow = 64;
inline constexpr std::size_t kMaxJoinWindowBytes = 1024u * 1024u;
inline constexpr std::size_t kMaxJoinCheckpointBytes = 128u * 1024u * 1024u;
inline constexpr std::size_t kMaxRefusalDetailBytes = 256;
inline constexpr std::size_t kMaxSpawnBytes = 64;
// The character a player asks to begin as: an id of 1 to this many lowercase letters, digits and
// underscores, or empty for the host's default. Nothing in the net layer knows what it means.
inline constexpr std::size_t kMaxCharacterBytes = 16;
[[nodiscard]] bool ValidSessionCharacter(std::string_view id);
inline constexpr std::size_t kMaxSessionInputBytes = 256;
inline constexpr std::size_t kMaxWorldPresetBytes = 64;
inline constexpr std::size_t kMaxTickRecordBytes = 32u * 1024u;
static_assert(kMaxSessionPlayers * (14 + kMaxSpawnBytes + 10 + kMaxSessionInputBytes) + 16 <=
              kMaxTickRecordBytes);

// Tags 0x01-0x08 and 0x10-0x17 belong to the replication protocol.
enum class SessionJoinTag : std::uint8_t {
    // The first frame of every version, so that two versions can name the difference.
    Hello = 0x20,
    Accept = 0x21,
    Refuse = 0x22,
    Piece = 0x23,
    PieceAck = 0x24,
    Tick = 0x25,
    TickAck = 0x26,
    Input = 0x27,
    Leave = 0x28,
    Challenge = 0x29,
    Proof = 0x2A,
    Ask = 0x2B,
    World = 0x2C,
    Signature = 0x2D,
    LinkKey = 0x2E,
    // A number, a code that shows it is unchanged, and one of the frames above. See SessionLink.h.
    Sealed = 0x2F,
    Request = 0x30,
};

enum class SessionJoinRefusal : std::uint8_t {
    None = 0,
    Version,
    Incompatible,
    Full,
    // Too many other joins are running. A later attempt can succeed.
    Busy,
    // An unknown player and a wrong credential give the same answer.
    Credential,
    CheckpointUnavailable,
    HistoryExpired,
    Timeout,
    Diverged,
    Protocol,
    Closed,
    // The link has no encryption and reaches beyond the local network.
    Unprotected,
    // One side has another rock content pack, or none.
    RockKit,
    // The two sides do not run the same packages. The refusal carries a sentence that names one.
    Package,
};
[[nodiscard]] const char* DescribeSessionJoinRefusal(SessionJoinRefusal refusal);

// Shows that a player owns its place in the session. Keep it out of logs. Every accepted join
// brings a new one, always encrypted, and ends the one before it. A return only proves it (see
// SessionProof.h).
using SessionCredential = std::array<std::uint8_t, 32>;
// Random bytes that are new for every connection.
using SessionNonce = std::array<std::uint8_t, 32>;
using SessionProof = std::array<std::uint8_t, 32>;
// The public half of a key pair that a player keeps for one world, all zero for none. It is random
// and says nothing about the player. The signature shows that its sender has the other half.
using SessionIdentity = std::array<std::uint8_t, 32>;
using SessionSignature = std::array<std::uint8_t, 64>;
// One X25519 key, public or secret, that serves for a single connection.
using SessionLinkKey = std::array<std::uint8_t, 32>;
// Names one encrypted connection. See SessionLink.h.
using SessionBinding = std::array<std::uint8_t, 32>;

struct SessionHello {
    std::uint16_t version = kSessionJoinVersion;
    SessionLinkKey key{};
};

struct SessionJoinRequest {
    std::uint16_t version = kSessionJoinVersion;
    // Covers the build, content and configuration that the checkpoint depends on.
    std::uint64_t fingerprint = 0;
    // Digest of the rock content pack, zero without one. The fingerprint covers it too;
    // the separate value lets the host name the cause.
    std::uint64_t rock_kit = 0;
    // Named one by one for the same reason.
    std::vector<luminumbra::mods::PackageIdentity> packages = {};
    // Zero for a first join. The rest only applies to a reconnect.
    // The host answers it with a Challenge, and the player that with a Proof.
    std::uint64_t player = 0;
    // Which of its credentials the player proves. Not zero in a reconnect.
    std::uint32_t credential_number = 0;
    SessionNonce nonce{};
    // Last tick the player's own world completed, and its hash. Zero if there is none.
    std::uint64_t completed_tick = 0;
    std::uint64_t completed_hash = 0;
    // Lets a host recognise somebody who was there before, only in a first join. The host answers
    // it with a Challenge too, and the player that with a Signature.
    SessionIdentity identity{};
    // The character the player asks to begin as, in a first join only. The host decides what it
    // gets and may give another. See kMaxCharacterBytes.
    std::string character = {};
};

// The answer to Ask, for a player that has only an address. A player needs it to prepare the same
// world before it joins. Both frames keep their layout in every version, so that two versions can
// still name the difference.
struct SessionWorldInfo {
    std::uint16_t version = kSessionJoinVersion;
    std::uint64_t seed = 0;
    // Printable ASCII, 1 to kMaxWorldPresetBytes.
    std::string preset;
};

struct SessionJoinAccept {
    // Grows with every restarted transfer. Frames of an older attempt are ignored.
    std::uint32_t attempt = 0;
    std::uint64_t player = 0;
    // A return also carries the host's proof.
    bool returning = false;
    // For the next return.
    SessionCredential credential{};
    std::uint32_t credential_number = 1;
    SessionProof proof{};
    // Tick records start at base_tick + 1.
    std::uint64_t base_tick = 0;
    // Zero bytes: the player continues its own world from base_tick.
    std::uint32_t checkpoint_bytes = 0;
    std::uint32_t piece_bytes = 0;
    std::uint64_t checkpoint_digest = 0;
};

struct SessionJoinPiece {
    std::uint32_t attempt = 0;
    std::uint32_t index = 0;
    std::vector<std::uint8_t> bytes;
};

struct SessionPieceAck {
    std::uint32_t attempt = 0;
    // Every piece before this index has arrived.
    std::uint32_t next = 0;
};

enum class SessionEventKind : std::uint8_t {
    // Create the player's avatar from the spawn bytes.
    Activate = 1,
    // Keep the avatar in the world with neutral input.
    Suspend = 2,
    // Give the retained avatar back to its player.
    Resume = 3,
    // Remove the avatar.
    Depart = 4,
};

struct SessionEvent {
    SessionEventKind kind = SessionEventKind::Activate;
    std::uint64_t player = 0;
    // Counts activations and resumptions. Inputs name the epoch they belong to.
    std::uint32_t epoch = 0;
    std::vector<std::uint8_t> spawn;
};

struct SessionInput {
    std::uint64_t player = 0;
    std::vector<std::uint8_t> bytes;
};

// Everything from outside the simulation that decides one tick. A player without an entry
// in inputs has neutral input. Every world applies the same records in the same order.
struct SessionTickRecord {
    std::uint64_t tick = 0;
    std::vector<SessionEvent> events;
    std::vector<SessionInput> inputs;
};

struct SessionTickFrame {
    // The receiver reports the authority hash after this tick.
    bool verify = false;
    SessionTickRecord record;
};

struct SessionTickAck {
    std::uint32_t attempt = 0;
    std::uint64_t tick = 0;
    std::optional<std::uint64_t> hash;
};

struct SessionInputMsg {
    std::uint32_t epoch = 0;
    std::uint32_t sequence = 0;
    std::vector<std::uint8_t> bytes;
};

using SessionFrame = std::vector<std::uint8_t>;

[[nodiscard]] std::optional<SessionJoinTag> PeekSessionJoinTag(std::span<const std::uint8_t> frame);

[[nodiscard]] SessionFrame EncodeSessionJoinRequest(const SessionJoinRequest& message);
[[nodiscard]] SessionFrame EncodeSessionJoinAccept(const SessionJoinAccept& message);
// Only a Package refusal has a detail, and it needs one: printable ASCII, at most
// kMaxRefusalDetailBytes.
[[nodiscard]] SessionFrame EncodeSessionJoinRefuse(SessionJoinRefusal refusal,
                                                   std::string_view detail = {});
[[nodiscard]] SessionFrame EncodeSessionJoinPiece(std::uint32_t attempt,
                                                  std::uint32_t index,
                                                  std::span<const std::uint8_t> bytes);
[[nodiscard]] SessionFrame EncodeSessionPieceAck(const SessionPieceAck& message);
// Empty when the record breaks a limit above.
[[nodiscard]] SessionFrame EncodeSessionTick(const SessionTickFrame& message);
[[nodiscard]] SessionFrame EncodeSessionTickAck(const SessionTickAck& message);
[[nodiscard]] SessionFrame EncodeSessionInput(const SessionInputMsg& message);
[[nodiscard]] SessionFrame EncodeSessionLeave();
[[nodiscard]] SessionFrame EncodeSessionChallenge(const SessionNonce& nonce);
[[nodiscard]] SessionFrame EncodeSessionProof(const SessionProof& proof);
[[nodiscard]] SessionFrame EncodeSessionSignature(const SessionSignature& signature);
[[nodiscard]] SessionFrame EncodeSessionHello(const SessionHello& hello);
[[nodiscard]] SessionFrame EncodeSessionLinkKey(const SessionLinkKey& key);
[[nodiscard]] SessionFrame EncodeSessionAsk();
// Empty when the preset breaks its limit.
[[nodiscard]] SessionFrame EncodeSessionWorld(const SessionWorldInfo& world);

// The output is only meaningful when the decoder returns true.
[[nodiscard]] bool DecodeSessionJoinRequest(std::span<const std::uint8_t> frame,
                                            SessionJoinRequest& out);
[[nodiscard]] bool DecodeSessionJoinAccept(std::span<const std::uint8_t> frame,
                                           SessionJoinAccept& out);
[[nodiscard]] bool DecodeSessionJoinRefuseDetail(std::span<const std::uint8_t> frame,
                                                 SessionJoinRefusal& out,
                                                 std::string& detail);
[[nodiscard]] bool DecodeSessionJoinRefuse(std::span<const std::uint8_t> frame,
                                           SessionJoinRefusal& out);
[[nodiscard]] bool DecodeSessionJoinPiece(std::span<const std::uint8_t> frame,
                                          SessionJoinPiece& out);
[[nodiscard]] bool DecodeSessionPieceAck(std::span<const std::uint8_t> frame, SessionPieceAck& out);
[[nodiscard]] bool DecodeSessionTick(std::span<const std::uint8_t> frame, SessionTickFrame& out);
[[nodiscard]] bool DecodeSessionTickAck(std::span<const std::uint8_t> frame, SessionTickAck& out);
[[nodiscard]] bool DecodeSessionInput(std::span<const std::uint8_t> frame, SessionInputMsg& out);
[[nodiscard]] bool DecodeSessionLeave(std::span<const std::uint8_t> frame);
[[nodiscard]] bool DecodeSessionChallenge(std::span<const std::uint8_t> frame, SessionNonce& out);
[[nodiscard]] bool DecodeSessionProof(std::span<const std::uint8_t> frame, SessionProof& out);
[[nodiscard]] bool DecodeSessionSignature(std::span<const std::uint8_t> frame,
                                          SessionSignature& out);
// Also true for another version, with only the version read.
[[nodiscard]] bool DecodeSessionHello(std::span<const std::uint8_t> frame, SessionHello& out);
[[nodiscard]] bool DecodeSessionLinkKey(std::span<const std::uint8_t> frame, SessionLinkKey& out);
[[nodiscard]] bool DecodeSessionAsk(std::span<const std::uint8_t> frame);
[[nodiscard]] bool DecodeSessionWorld(std::span<const std::uint8_t> frame, SessionWorldInfo& out);

} // namespace Luminumbra::Net
