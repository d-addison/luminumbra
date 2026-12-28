#include "SessionJoin.h"

#include "../core/IntegerPrimitives.h"
#include "SessionProof.h"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Net {
namespace {
constexpr std::size_t kLiveCheckpoints = 2;
// A waiting connection gives way to a newer one after this. An honest one is done by then.
constexpr std::uint64_t kSafeWaitTicks = 30;
// Nothing that a player sends is larger, before it is admitted or after: a request is the largest
// frame, and an input adds only its numbers to its bytes.
constexpr std::size_t kLargestPlayerFrame =
    std::max(kMaxSessionJoinRequestBytes, kMaxSessionInputBytes + 64) + kSessionSealBytes;

std::uint64_t Digest(const std::string& bytes) {
    return Core::Fnv1a64(bytes.data(), bytes.size(), Core::kFnv1a64StandardBasis);
}

template<typename Visitor>
bool Drain(ILockstepTransport& link, const Visitor& visit) {
    FrameReceiveBudget budget;
    SessionFrame frame;
    FrameDelivery delivery{};
    while (true) {
        const auto result = link.TryReceiveFrameWithDeliveryBounded(frame, delivery, budget);
        if (result == FrameReceiveResult::Yield)
            return true;
        if (result == FrameReceiveResult::Empty)
            return link.IsPeerConnected();
        const bool more = visit(frame);
        // It brought a credential.
        if (PeekSessionJoinTag(frame) == SessionJoinTag::Accept)
            WipeSecret(frame);
        if (!more)
            return true;
    }
}
} // namespace

SessionJoinHost::SessionJoinHost(const SessionJoinHostConfig& config, SessionJoinHostHooks hooks)
    : m_config(config)
    , m_hooks(std::move(hooks))
    , m_completed(config.completed_tick)
    , m_nextPlayer(config.first_player) {
    const auto& limits = m_config.limits;
    if (!m_hooks.checkpoint || !m_hooks.spawn || config.first_player == 0 || limits.players == 0 ||
        limits.players > kMaxSessionPlayers || config.host_players > limits.players ||
        limits.checkpoint_bytes > kMaxJoinCheckpointBytes || limits.piece_bytes == 0 ||
        limits.piece_bytes > kMaxJoinPieceBytes || limits.piece_window == 0 ||
        limits.piece_window > kMaxJoinPieceWindow ||
        limits.piece_window * limits.piece_bytes > kMaxJoinWindowBytes || limits.tick_window == 0 ||
        limits.history_ticks == 0 || limits.resend_ticks == 0 || limits.attempts == 0 ||
        limits.connections_per_address == 0 || limits.players_per_address == 0)
        throw std::invalid_argument("Invalid session join limits");
    RestoreMembers();
    // Without a lasting secret the places end with this host.
    m_credentials = m_config.secret ? *m_config.secret : MakeSessionSecret();
}

SessionJoinHost::SessionJoinHost(SessionJoinHostConfig&& config, SessionJoinHostHooks hooks)
    : SessionJoinHost(static_cast<const SessionJoinHostConfig&>(config), std::move(hooks)) {
    if (config.secret)
        WipeSecret(*config.secret);
}

SessionJoinHost::~SessionJoinHost() {
    WipeSecret(m_credentials);
    if (m_config.secret)
        WipeSecret(*m_config.secret);
}

void SessionJoinHost::RestoreMembers() {
    const auto& saved = m_config.saved;
    if (saved.members.empty() && saved.next_player == 0)
        return;
    // A smaller session than before still keeps every place. It only takes nobody new.
    bool valid = m_config.secret && saved.next_player >= m_config.first_player &&
                 m_config.host_players + saved.members.size() <= kMaxSessionPlayers;
    std::uint64_t previous = m_config.first_player - 1;
    for (const auto& entry : saved.members) {
        valid = valid && entry.player > previous && entry.player < saved.next_player &&
                entry.credential_number != 0 &&
                entry.credential_number != std::numeric_limits<std::uint32_t>::max();
        previous = entry.player;
        valid =
            valid &&
            (entry.identity == SessionIdentity{} ||
             std::ranges::count(saved.members, entry.identity, &SessionSavedMember::identity) == 1);
    }
    if (!valid)
        throw std::invalid_argument("The saved session players are invalid");
    m_nextPlayer = saved.next_player;
    for (const auto& entry : saved.members) {
        Member member;
        member.salt = entry.salt;
        member.identity = entry.identity;
        member.issued = member.oldest = entry.credential_number;
        member.reserve = m_config.limits.restart_reserve_ticks;
        member.lost = m_completed;
        member.epoch = entry.epoch;
        member.in_world = true;
        member.departing = entry.departing || member.reserve == 0;
        member.suspended = entry.suspended;
        member.suspending = !entry.suspended;
        m_members.emplace(entry.player, std::move(member));
    }
}

SessionSavedMembers SessionJoinHost::Save() const {
    SessionSavedMembers saved;
    if (!m_config.secret)
        return saved;
    saved.next_player = m_nextPlayer;
    for (const auto& [player, member] : m_members)
        if (member.in_world)
            saved.members.push_back({player,
                                     member.epoch,
                                     member.suspended,
                                     member.departing,
                                     member.salt,
                                     // Its player can already have joined again.
                                     member.departing ? SessionIdentity{} : member.identity,
                                     member.oldest});
    return saved;
}

SessionCredential SessionJoinHost::MakeCredential(std::uint64_t player,
                                                  const SessionCredential& salt,
                                                  std::uint32_t number) const {
    std::array<std::uint8_t, std::tuple_size_v<SessionCredential> + sizeof(player) + sizeof(number)>
        label{};
    std::ranges::copy(salt, label.begin());
    for (std::size_t i = 0; i < sizeof(player); ++i)
        label[salt.size() + i] = static_cast<std::uint8_t>(player >> (8 * i));
    for (std::size_t i = 0; i < sizeof(number); ++i)
        label[salt.size() + sizeof(player) + i] = static_cast<std::uint8_t>(number >> (8 * i));
    return HmacSha256(m_credentials, label);
}

bool SessionJoinHost::AddConnection(std::shared_ptr<ILockstepTransport> link) {
    if (!link)
        return false;
    const auto& limits = m_config.limits;
    auto address = link->PeerAddress();
    if (!address.empty() &&
        std::cmp_greater_equal(std::ranges::count(m_connections, address, &Connection::address),
                               limits.connections_per_address) &&
        !Evict(&address))
        return false;
    if (m_connections.size() >= limits.connections && !Evict(nullptr))
        return false;
    const bool open = link->IsPublicPlaintext() && !limits.allow_public_plaintext;
    auto sealed = std::make_shared<SessionLink>(std::move(link), SessionProofSide::Host);
    // The sealed link holds the limit too, for a transport that has none of its own.
    sealed->LimitReceiveFrames(kLargestPlayerFrame);
    if (open)
        Refuse(std::move(sealed), SessionJoinRefusal::Unprotected);
    else
        m_connections.push_back(
            {std::move(sealed), m_completed, std::nullopt, {}, std::move(address)});
    return true;
}

bool SessionJoinHost::Evict(const std::string* address) {
    auto worst = m_connections.end();
    for (auto it = m_connections.begin(); it != m_connections.end(); ++it) {
        if (m_completed - it->since < kSafeWaitTicks || (address && it->address != *address))
            continue;
        // They are in the order in which they came.
        if (worst == m_connections.end() || (worst->link->sealed() && !it->link->sealed()))
            worst = it;
    }
    if (worst == m_connections.end())
        return false;
    worst->link->Close();
    m_lastRefusal = SessionJoinRefusal::Busy;
    m_connections.erase(worst);
    return true;
}

// TCP loses unsent and unread bytes at once when a socket closes, so the peer closes first.
void SessionJoinHost::Refuse(std::shared_ptr<SessionLink> link,
                             SessionJoinRefusal reason,
                             std::string_view detail) {
    m_lastRefusal = reason;
    Finish(std::move(link), EncodeSessionJoinRefuse(reason, detail));
}

void SessionJoinHost::Finish(std::shared_ptr<SessionLink> link, const SessionFrame& frame) {
    const bool sent = link->IsPeerConnected() && link->SendFrame(frame);
    if (sent && m_closing.size() < m_config.limits.connections)
        m_closing.push_back({std::move(link), m_completed, std::nullopt, {}, {}});
    else
        link->Close();
}

void SessionJoinHost::Detach(Member& member, SessionJoinRefusal reason) {
    if (member.link)
        Refuse(std::exchange(member.link, {}), reason);
    member.source = {};
    member.input_tick.reset();
}

void SessionJoinHost::Drop(Member& member, SessionJoinRefusal reason) {
    Detach(member, reason);
    member.departing = true;
}

void SessionJoinHost::Lose(Member& member, SessionJoinRefusal reason) {
    if (!member.in_world || m_config.limits.reserve_ticks == 0)
        return Drop(member, reason);
    Detach(member, reason);
    // A failed return does not start the reserved time again.
    if (std::exchange(member.driven, false)) {
        member.suspending = true;
        member.lost = m_completed;
    }
}

void SessionJoinHost::Remove(std::uint64_t player, SessionJoinRefusal reason) {
    if (const auto found = m_members.find(player); found != m_members.end())
        Drop(found->second, reason);
    Sweep();
}

// A member without an avatar leaves nothing behind. The others stay until their event.
void SessionJoinHost::Sweep() {
    std::erase_if(m_members, [](const auto& entry) {
        return entry.second.departing && !entry.second.in_world;
    });
}

void SessionJoinHost::Poll() {
    std::erase_if(m_closing, [&](const Connection& connection) {
        const bool open = Drain(*connection.link, [](const SessionFrame&) { return true; });
        if (open && m_completed - connection.since < m_config.limits.close_ticks)
            return false;
        connection.link->Close();
        return true;
    });
    // Closed members first, so that a player that gave up and joins again finds its place free.
    for (auto& [player, member] : m_members) {
        (void)player;
        if (member.link)
            Receive(member);
    }
    Sweep();
    auto waiting = std::exchange(m_connections, {});
    for (auto& connection : waiting) {
        bool taken = false;
        auto& link = *connection.link;
        const bool open = Drain(link, [&](const SessionFrame& frame) {
            taken = !Challenge(connection, frame);
            return !taken;
        });
        if (taken)
            continue;
        const auto waited = m_completed - connection.since;
        if (!open) {
            link.Close();
        } else if (!link.sealed() && waited >= m_config.limits.unsealed_ticks) {
            m_lastRefusal = SessionJoinRefusal::Timeout;
            link.Close();
        } else if (waited >= m_config.limits.stall_ticks) {
            Refuse(connection.link, SessionJoinRefusal::Timeout);
        } else {
            m_connections.push_back(std::move(connection));
        }
    }
}

// One frame of a connection that has no player yet.
bool SessionJoinHost::Challenge(Connection& connection, const SessionFrame& frame) {
    const auto refuse = [&](SessionJoinRefusal reason) {
        Refuse(connection.link, reason);
        return false;
    };
    // The link takes the Hello of this version itself, so this is something else.
    if (!connection.link->sealed()) {
        if (PeekSessionJoinTag(frame) == SessionJoinTag::Ask) {
            const auto world = EncodeSessionWorld(m_config.world);
            if (!DecodeSessionAsk(frame) || world.empty())
                return refuse(SessionJoinRefusal::Protocol);
            Finish(connection.link, world);
            return false;
        }
        SessionHello hello;
        return refuse(DecodeSessionHello(frame, hello) && hello.version != kSessionJoinVersion
                          ? SessionJoinRefusal::Version
                          : SessionJoinRefusal::Protocol);
    }
    const SessionProofContext context{connection.link->binding(), connection.nonce, m_config.world};
    if (connection.request && PeekSessionJoinTag(frame) == SessionJoinTag::Proof) {
        SessionProof proof;
        if (!DecodeSessionProof(frame, proof))
            return refuse(SessionJoinRefusal::Protocol);
        Readmit(connection, *connection.request, proof, context);
        return false;
    }
    if (connection.request && PeekSessionJoinTag(frame) == SessionJoinTag::Signature) {
        SessionSignature signature;
        const auto& request = *connection.request;
        if (request.player != 0 || !DecodeSessionSignature(frame, signature))
            return refuse(SessionJoinRefusal::Protocol);
        if (!CheckSessionSignature(signature, request, context))
            return refuse(SessionJoinRefusal::Credential);
        Admit(connection, request.identity, request.character);
        return false;
    }
    SessionJoinRequest request;
    if (!DecodeSessionJoinRequest(frame, request))
        return refuse(SessionJoinRefusal::Protocol);
    if (request.version != kSessionJoinVersion)
        return refuse(SessionJoinRefusal::Version);
    if (request.rock_kit != m_config.rock_kit)
        return refuse(SessionJoinRefusal::RockKit);
    // The player reads the answer, so it is written from the player's side.
    if (const auto mismatch =
            luminumbra::mods::DescribePackageMismatch(request.packages, m_config.packages);
        !mismatch.empty()) {
        Refuse(connection.link, SessionJoinRefusal::Package, mismatch);
        return false;
    }
    if (request.fingerprint != m_config.fingerprint)
        return refuse(SessionJoinRefusal::Incompatible);
    if (request.player == 0 && request.identity == SessionIdentity{}) {
        Admit(connection, {}, request.character);
        return false;
    }
    // The player repeats its request until it sees the challenge. Unknown players get one too.
    if (!connection.request) {
        const auto nonce = TryMakeSessionSecret();
        if (!nonce)
            return refuse(SessionJoinRefusal::Busy);
        connection.request = request;
        connection.nonce = *nonce;
    }
    (void)connection.link->SendFrame(EncodeSessionChallenge(connection.nonce));
    return true;
}

bool SessionJoinHost::HasFreePlace() const {
    return m_config.host_players + m_members.size() < m_config.limits.players;
}

bool SessionJoinHost::Recognise(Connection& connection, SessionIdentity& identity) {
    const auto find = [&] {
        return std::ranges::find_if(m_members, [&](const auto& entry) {
            return entry.second.identity == identity && !entry.second.departing;
        });
    };
    auto found = find();
    if (found != m_members.end() && found->second.link) {
        // The player may have closed the game and started it again within this tick.
        Receive(found->second);
        Sweep();
        found = find();
    }
    if (found == m_members.end())
        return false;
    auto& member = found->second;
    if (member.link) {
        // A second copy of the game. It plays as somebody else, whom nobody will remember.
        identity = {};
        return false;
    }
    if (!HasJoiningSlot(connection.address)) {
        Refuse(connection.link, SessionJoinRefusal::Busy);
        return true;
    }
    // Its key proved it, so the answer looks like that to a first join.
    member.proof.reset();
    ++member.issued;
    Attach(member, connection);
    return true;
}

void SessionJoinHost::Admit(Connection& connection,
                            SessionIdentity identity,
                            std::string character) {
    if (identity != SessionIdentity{} && Recognise(connection, identity))
        return;
    const auto& limits = m_config.limits;
    const auto& link = connection.link;
    // A starting host finds old connections of players that gave up waiting and dialled again.
    // They may have just taken places in this Poll, so drop closed members before refusing.
    if (!HasFreePlace() || Joining() >= limits.joining) {
        for (auto& [player, member] : m_members) {
            (void)player;
            if (member.link)
                Receive(member);
        }
        Sweep();
    }
    if (!HasFreePlace())
        return Refuse(link, SessionJoinRefusal::Full);
    const auto here = std::ranges::count_if(m_members, [&](const auto& entry) {
        return !connection.address.empty() && entry.second.address == connection.address;
    });
    if (std::cmp_greater_equal(here, limits.players_per_address))
        return Refuse(link, SessionJoinRefusal::Full);
    if (!HasJoiningSlot(connection.address))
        return Refuse(link, SessionJoinRefusal::Busy);
    const auto salt = TryMakeSessionSecret();
    if (!salt)
        return Refuse(link, SessionJoinRefusal::Busy);
    Member member;
    member.salt = *salt;
    member.identity = identity;
    member.character = std::move(character);
    member.issued = 1;
    member.reserve = limits.reserve_ticks;
    Attach(member, connection);
    m_members.emplace(m_nextPlayer++, std::move(member));
}

std::string_view SessionJoinHost::RequestedCharacter(std::uint64_t player) const {
    const auto found = m_members.find(player);
    return found == m_members.end() ? std::string_view{}
                                    : std::string_view{found->second.character};
}

void SessionJoinHost::Attach(Member& member, Connection& connection) {
    member.link = std::move(connection.link);
    member.address = std::move(connection.address);
    member.started = member.heard = m_completed;
    member.phase = Phase::AwaitCheckpoint;
    member.attempt = 0;
    member.verified = 0;
}

void SessionJoinHost::Readmit(Connection& connection,
                              const SessionJoinRequest& request,
                              const SessionProof& proof,
                              const SessionProofContext& context) {
    const auto found = m_members.find(request.player);
    const bool known = found != m_members.end() && !found->second.departing;
    // An unknown player costs the same work and gets the same answer.
    auto credential = MakeCredential(request.player,
                                     known ? found->second.salt : SessionCredential{},
                                     request.credential_number);
    const bool same =
        SameProof(proof, ProveSession(credential, SessionProofSide::Player, request, context));
    const auto answer = ProveSession(credential, SessionProofSide::Host, request, context);
    WipeSecret(credential);
    // A higher number than the host gave is one that it forgot in a crash. Only it can make them.
    if (!same || !known || request.credential_number < found->second.oldest)
        return Refuse(connection.link, SessionJoinRefusal::Credential);
    auto& member = found->second;
    const bool counted = member.link && !member.driven;
    if (!counted && !HasJoiningSlot(connection.address))
        return Refuse(connection.link, SessionJoinRefusal::Busy);
    // The host can still have the old connection when its player already lost it.
    if (member.driven)
        Lose(member, SessionJoinRefusal::Closed);
    else
        Detach(member, SessionJoinRefusal::Closed);
    // Without reserved time the old avatar is gone, and so is the right to return.
    if (member.departing)
        return Refuse(connection.link, SessionJoinRefusal::Credential);
    member.proof = answer;
    member.issued = std::max(member.issued, request.credential_number) + 1;
    Attach(member, connection);
    const auto* history = Find(request.completed_tick);
    const bool differs = request.completed_hash != 0 && history && history->hash &&
                         *history->hash != request.completed_hash;
    // A tick without a hash is fine: the replayed records are verified before the Resume.
    if (member.in_world && request.completed_tick != 0 && !differs &&
        Covered(request.completed_tick))
        StartReplay(request.player, member, request.completed_tick);
}

std::size_t SessionJoinHost::Joining() const {
    return static_cast<std::size_t>(std::ranges::count_if(
        m_members, [](const auto& entry) { return entry.second.link && !entry.second.driven; }));
}

bool SessionJoinHost::HasJoiningSlot(const std::string& address) {
    const auto limit = m_config.limits.joining;
    if (Joining() < limit)
        return true;
    const auto joins = [](const Member& member) {
        return member.link && !member.driven;
    };
    const auto from = [&](const std::string& other) {
        return std::ranges::count_if(m_members, [&](const auto& entry) {
            return joins(entry.second) && entry.second.address == other;
        });
    };
    if (address.empty() || from(address) != 0)
        return false;
    Member* latest = nullptr;
    // A player that returns to its avatar has proven itself and stays.
    for (auto& [player, member] : m_members) {
        (void)player;
        if (joins(member) && !member.in_world && !member.address.empty() &&
            from(member.address) > 1 && (!latest || member.started >= latest->started))
            latest = &member;
    }
    if (!latest)
        return false;
    Drop(*latest, SessionJoinRefusal::Busy);
    Sweep();
    return Joining() < limit;
}

void SessionJoinHost::Receive(Member& member) {
    auto why = SessionJoinRefusal::None;
    const bool open =
        Drain(*member.link, [&](const SessionFrame& frame) { return Handle(member, frame, why); });
    if (why != SessionJoinRefusal::None)
        Lose(member, why);
    else if (!open)
        Lose(member, SessionJoinRefusal::Closed);
}

// False stops reading from this peer. why then says whether it stays.
bool SessionJoinHost::Handle(Member& member, const SessionFrame& frame, SessionJoinRefusal& why) {
    const auto invalid = [&] {
        why = SessionJoinRefusal::Protocol;
        return false;
    };
    const auto tag = PeekSessionJoinTag(frame);
    if (!tag)
        return invalid();
    switch (*tag) {
        case SessionJoinTag::Request: {
            // The client repeats its request until it sees the answer.
            SessionJoinRequest request;
            if (!DecodeSessionJoinRequest(frame, request))
                return invalid();
            member.heard = m_completed;
            return true;
        }
        case SessionJoinTag::Proof: {
            // An answer to a repeated challenge. The first one already counted.
            SessionProof proof;
            return DecodeSessionProof(frame, proof) || invalid();
        }
        case SessionJoinTag::Signature: {
            SessionSignature signature;
            return DecodeSessionSignature(frame, signature) || invalid();
        }
        case SessionJoinTag::PieceAck: {
            SessionPieceAck ack;
            if (!DecodeSessionPieceAck(frame, ack))
                return invalid();
            if (ack.attempt != member.attempt || member.phase == Phase::AwaitCheckpoint)
                return true;
            if (ack.next > member.piece_sent)
                return invalid();
            member.oldest = member.issued;
            member.heard = m_completed;
            if (ack.next > member.piece_acked) {
                member.piece_acked = ack.next;
                member.piece_probe = false;
                member.piece_next = std::max(member.piece_next, ack.next);
                member.progress = member.advanced = m_completed;
            }
            if (member.phase == Phase::Transfer && member.piece_acked == member.pieces) {
                member.phase = Phase::Stream;
                member.source = {};
            }
            return true;
        }
        case SessionJoinTag::TickAck: {
            SessionTickAck ack;
            if (!DecodeSessionTickAck(frame, ack))
                return invalid();
            if (ack.attempt != member.attempt || member.phase == Phase::AwaitCheckpoint)
                return true;
            // A joiner that applies ticks has every piece, even if it never said so.
            if (member.phase == Phase::Transfer && member.piece_sent == member.pieces) {
                member.phase = Phase::Stream;
                member.source = {};
            }
            if (member.phase != Phase::Stream || ack.tick < member.accept.base_tick ||
                ack.tick > member.tick_sent)
                return invalid();
            member.oldest = member.issued;
            member.heard = m_completed;
            if (!std::exchange(member.restored, true))
                member.advanced = m_completed;
            if (ack.tick > member.tick_acked) {
                member.tick_acked = ack.tick;
                member.tick_next = std::max(member.tick_next, ack.tick + 1);
                member.progress = member.advanced = m_completed;
            }
            const auto* history = Find(ack.tick);
            if (!ack.hash || !history || !history->hash)
                return true;
            if (*history->hash != *ack.hash) {
                // The player's own world was wrong. A checkpoint can still replace it.
                if (member.accept.checkpoint_bytes == 0 && !member.driven) {
                    member.phase = Phase::AwaitCheckpoint;
                    return true;
                }
                why = SessionJoinRefusal::Diverged;
                return false;
            }
            member.verified = std::max(member.verified, ack.tick);
            return true;
        }
        case SessionJoinTag::Input: {
            SessionInputMsg input;
            if (!DecodeSessionInput(frame, input))
                return invalid();
            if (input.epoch != member.epoch)
                ++m_otherEpochInputs;
            if (!member.driven || input.epoch != member.epoch ||
                input.sequence <= member.sequence) {
                ++m_ignoredInputs;
                return true;
            }
            member.sequence = input.sequence;
            member.input = std::move(input.bytes);
            member.input_tick = m_completed;
            return true;
        }
        case SessionJoinTag::Leave:
            if (!DecodeSessionLeave(frame))
                return invalid();
            Drop(member, SessionJoinRefusal::Closed);
            return false;
        case SessionJoinTag::Accept:
        case SessionJoinTag::Refuse:
        case SessionJoinTag::Piece:
        case SessionJoinTag::Tick:
        case SessionJoinTag::Challenge:
        case SessionJoinTag::Ask:
        case SessionJoinTag::World:
        // The link itself takes these. Inside it they mean nothing.
        case SessionJoinTag::Hello:
        case SessionJoinTag::LinkKey:
        case SessionJoinTag::Sealed:
            break;
    }
    return invalid();
}

const SessionTickRecord& SessionJoinHost::BeginTick(std::span<const SessionInput> local) {
    if (m_open)
        throw std::logic_error("Session tick is already open");
    m_record = {};
    m_record.tick = m_completed + 1;
    const auto valid = [&](const SessionInput& input) {
        return input.player != 0 && input.player < m_config.first_player &&
               input.bytes.size() <= kMaxSessionInputBytes;
    };
    if (local.size() > m_config.host_players || !std::ranges::all_of(local, valid))
        throw std::invalid_argument("Invalid host player input");
    m_record.inputs.assign(local.begin(), local.end());
    std::ranges::sort(m_record.inputs, {}, &SessionInput::player);
    if (std::ranges::adjacent_find(m_record.inputs, {}, &SessionInput::player) !=
        m_record.inputs.end())
        throw std::invalid_argument("Duplicate host player input");
    m_open = true;

    const auto& limits = m_config.limits;
    // Members are ordered by player id, and each one gets at most one event per tick.
    for (auto& [player, member] : m_members) {
        if (member.departing) {
            m_record.events.push_back({SessionEventKind::Depart, player, member.epoch, {}});
            member.in_world = member.driven = false;
            continue;
        }
        if (member.suspending) {
            m_record.events.push_back({SessionEventKind::Suspend, player, member.epoch, {}});
            member.suspending = false;
            member.suspended = true;
            continue;
        }
        if (member.suspended && !member.link && m_completed - member.lost >= member.reserve) {
            m_record.events.push_back({SessionEventKind::Depart, player, member.epoch, {}});
            member.in_world = false;
            member.departing = true;
            continue;
        }
        if (member.driven) {
            if (member.input_tick && m_completed - *member.input_tick < limits.input_hold_ticks)
                m_record.inputs.push_back({player, member.input});
            continue;
        }
        if (!member.link || member.phase != Phase::Stream || member.verified == 0 ||
            m_completed - member.verified > limits.activation_lag)
            continue;
        std::vector<std::uint8_t> spawn;
        if (!member.suspended && !m_hooks.spawn(player, spawn))
            continue;
        if (spawn.size() > kMaxSpawnBytes)
            throw std::logic_error("Session spawn data is too long");
        member.reserve = limits.reserve_ticks;
        const auto kind = std::exchange(member.suspended, false) ? SessionEventKind::Resume
                                                                 : SessionEventKind::Activate;
        member.in_world = member.driven = true;
        member.sequence = 0;
        member.input_tick.reset();
        m_record.events.push_back({kind, player, ++member.epoch, std::move(spawn)});
    }
    Sweep();
    return m_record;
}

void SessionJoinHost::EndTick(std::optional<std::uint64_t> hash) {
    if (!m_open)
        throw std::logic_error("Session tick is not open");
    m_open = false;
    m_completed = m_record.tick;
    auto frame = EncodeSessionTick({hash.has_value(), m_record});
    if (frame.empty())
        throw std::logic_error("Session tick record broke its own limits");
    m_historyBytes += frame.size();
    m_history.push_back({m_completed, hash, std::move(frame)});
    const auto& limits = m_config.limits;
    while (m_history.size() > 1 &&
           (m_history.size() > limits.history_ticks || m_historyBytes > limits.history_bytes)) {
        m_historyBytes -= m_history.front().frame.size();
        m_history.pop_front();
    }
    ServeCheckpoints();
    for (auto& [player, member] : m_members) {
        (void)player;
        if (!member.link)
            continue;
        if (Stalled(member))
            Lose(member, SessionJoinRefusal::Timeout);
        else if (!member.driven && m_completed - member.started >= limits.join_ticks)
            Lose(member, SessionJoinRefusal::Timeout);
        else
            Pump(member);
    }
    Sweep();
}

// True for a player that says nothing, or only repeats what it already has.
bool SessionJoinHost::Stalled(const Member& member) const {
    if (member.phase == Phase::AwaitCheckpoint)
        return false;
    const auto limit = m_config.limits.stall_ticks;
    if (m_completed - member.heard >= limit)
        return true;
    // Having every piece, a player shows no progress until its restore ends. join_ticks limits it.
    const bool restoring = member.phase == Phase::Stream && !member.restored;
    return !restoring && m_completed - member.advanced >= limit;
}

// True when the records after that tick can still be streamed.
bool SessionJoinHost::Covered(std::uint64_t completed) const {
    return completed == m_completed || (completed < m_completed && !m_history.empty() &&
                                        completed + 1 >= m_history.front().tick);
}

const SessionJoinHost::History* SessionJoinHost::Find(std::uint64_t tick) const {
    if (m_history.empty() || tick < m_history.front().tick || tick > m_history.back().tick)
        return nullptr;
    return &m_history[static_cast<std::size_t>(tick - m_history.front().tick)];
}

void SessionJoinHost::ServeCheckpoints() {
    std::erase_if(m_checkpoints, [](const auto& held) { return held.bytes.expired(); });
    const auto waits = [](const auto& entry) {
        return entry.second.link && entry.second.phase == Phase::AwaitCheckpoint;
    };
    if (std::ranges::none_of(m_members, waits))
        return;
    JoinCheckpoint source;
    if (!m_checkpoints.empty()) {
        const auto& held = m_checkpoints.back();
        if (m_completed - held.tick <= m_config.limits.history_ticks / 2 && Covered(held.tick))
            source = {held.tick, held.bytes.lock()};
    }
    if (!source.bytes) {
        // Slow transfers can keep old checkpoints alive. Do not add a third.
        if (m_checkpoints.size() >= kLiveCheckpoints)
            return;
        const auto work = m_hooks.checkpoint(source);
        if (work == JoinWork::Pending)
            return;
        if (work == JoinWork::Failed || !source.bytes || source.bytes->empty() ||
            source.bytes->size() > m_config.limits.checkpoint_bytes || source.tick > m_completed) {
            for (auto& entry : m_members) {
                if (waits(entry))
                    Lose(entry.second, SessionJoinRefusal::CheckpointUnavailable);
            }
            return;
        }
        // Work that outlived its request can be too old. Ask again at the next tick.
        if (!Covered(source.tick))
            return;
        m_checkpoints.push_back({source.tick, source.bytes});
    }
    for (auto& entry : m_members) {
        if (waits(entry))
            StartTransfer(entry.first, entry.second, source);
    }
}

SessionJoinAccept SessionJoinHost::Answer(std::uint64_t player, const Member& member) const {
    SessionJoinAccept accept{.attempt = member.attempt, .player = player};
    accept.returning = member.proof.has_value();
    accept.proof = member.proof.value_or(SessionProof{});
    accept.credential_number = member.issued;
    return accept;
}

void SessionJoinHost::StartTransfer(std::uint64_t player,
                                    Member& member,
                                    const JoinCheckpoint& source) {
    const auto piece = m_config.limits.piece_bytes;
    ++member.attempt;
    member.source = source;
    member.pieces = static_cast<std::uint32_t>((source.bytes->size() + piece - 1) / piece);
    member.piece_next = member.piece_sent = member.piece_acked = 0;
    member.piece_probe = false;
    member.accept = Answer(player, member);
    member.accept.base_tick = source.tick;
    member.accept.checkpoint_bytes = static_cast<std::uint32_t>(source.bytes->size());
    member.accept.piece_bytes = static_cast<std::uint32_t>(piece);
    member.accept.checkpoint_digest = Digest(*source.bytes);
    member.accept_sent = false;
    member.tick_next = source.tick + 1;
    member.tick_sent = member.tick_acked = source.tick;
    member.verified = 0;
    member.heard = member.progress = member.advanced = m_completed;
    member.restored = false;
    member.phase = Phase::Transfer;
}

// The player has its own world at that tick and only needs the records since then.
void SessionJoinHost::StartReplay(std::uint64_t player, Member& member, std::uint64_t completed) {
    member.pieces = member.piece_next = member.piece_sent = member.piece_acked = 0;
    member.piece_probe = false;
    ++member.attempt;
    member.accept = Answer(player, member);
    member.accept.base_tick = completed;
    member.accept_sent = false;
    member.tick_next = completed + 1;
    member.tick_sent = member.tick_acked = completed;
    member.progress = member.advanced = m_completed;
    member.restored = true;
    member.phase = Phase::Stream;
}

void SessionJoinHost::Restart(Member& member) {
    if (member.driven || member.attempt >= m_config.limits.attempts)
        return Lose(member, SessionJoinRefusal::HistoryExpired);
    member.source = {};
    member.phase = Phase::AwaitCheckpoint;
}

void SessionJoinHost::Pump(Member& member) {
    if (member.phase == Phase::AwaitCheckpoint)
        return;
    const auto& limits = m_config.limits;
    if (!Covered(member.tick_acked))
        return Restart(member);
    auto& link = *member.link;
    const bool transfer = member.phase == Phase::Transfer;
    const bool outstanding = transfer ? member.piece_next > member.piece_acked
                                      : member.tick_next > member.tick_acked + 1;
    if ((outstanding || member.accept_sent) &&
        m_completed - member.progress >= limits.resend_ticks) {
        member.piece_next = member.piece_acked;
        // A whole window each time would fill the send queue of a player that stopped reading,
        // and a full queue makes the host's tick wait.
        member.piece_probe = true;
        member.tick_next = member.tick_acked + 1;
        member.progress = m_completed;
        // The answer itself may be what got lost.
        if (member.piece_acked == 0 && member.tick_acked == member.accept.base_tick)
            member.accept_sent = false;
    }
    // A refused send keeps its place and goes out at a later tick.
    if (!member.accept_sent) {
        // Only now, so that the host keeps no credential.
        auto accept = member.accept;
        accept.credential = MakeCredential(accept.player, member.salt, member.issued);
        auto frame = EncodeSessionJoinAccept(accept);
        const bool sent = link.SendFrame(frame);
        WipeSecret(accept.credential);
        WipeSecret(frame);
        if (!sent)
            return;
        member.accept_sent = true;
    }
    if (transfer) {
        const auto& bytes = *member.source.bytes;
        const std::span<const std::uint8_t> all(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                                bytes.size());
        const std::size_t window = member.piece_probe ? 1 : limits.piece_window;
        while (member.piece_next < member.pieces &&
               member.piece_next - member.piece_acked < window) {
            const auto offset = std::size_t{member.piece_next} * limits.piece_bytes;
            const auto piece =
                all.subspan(offset, std::min(limits.piece_bytes, all.size() - offset));
            if (!link.SendFrame(EncodeSessionJoinPiece(member.attempt, member.piece_next, piece)))
                return;
            member.piece_sent = std::max(member.piece_sent, ++member.piece_next);
        }
        return;
    }
    while (member.tick_next <= m_completed &&
           member.tick_next - member.tick_acked <= limits.tick_window) {
        const auto* history = Find(member.tick_next);
        if (!history || !link.SendFrame(history->frame))
            return;
        member.tick_sent = std::max(member.tick_sent, member.tick_next++);
    }
}

SessionJoinStatus SessionJoinHost::status() const {
    SessionJoinStatus result;
    result.connections = m_connections.size();
    result.joining = Joining();
    result.in_world = static_cast<std::size_t>(
        std::ranges::count_if(m_members, [](const auto& entry) { return entry.second.in_world; }));
    result.suspended =
        static_cast<std::size_t>(std::ranges::count_if(m_members, [](const auto& entry) {
            return entry.second.in_world && !entry.second.driven;
        }));
    result.accepting_new = HasFreePlace();
    result.history_ticks = m_history.size();
    result.history_bytes = m_historyBytes;
    result.checkpoints = static_cast<std::size_t>(std::ranges::count_if(
        m_checkpoints, [](const auto& held) { return !held.bytes.expired(); }));
    result.ignored_inputs = m_ignoredInputs;
    result.other_epoch_inputs = m_otherEpochInputs;
    result.last_refusal = m_lastRefusal;
    return result;
}

SessionJoinClient::SessionJoinClient(std::shared_ptr<ILockstepTransport> link,
                                     const SessionJoinClientConfig& config,
                                     SessionJoinClientHooks hooks)
    : SessionJoinClient(
          link ? std::make_shared<SessionLink>(std::move(link), SessionProofSide::Player) : nullptr,
          config,
          std::move(hooks)) {}

SessionJoinClient::SessionJoinClient(std::shared_ptr<SessionLink> link,
                                     const SessionJoinClientConfig& config,
                                     SessionJoinClientHooks hooks)
    : m_link(std::move(link))
    , m_config(config)
    , m_hooks(std::move(hooks)) {
    if (!m_link || !m_hooks.restore || !m_hooks.apply || config.ticks_per_poll == 0 ||
        config.buffered_ticks == 0 || config.resend_polls == 0)
        throw std::invalid_argument("Invalid session join client");
    m_request.fingerprint = config.fingerprint;
    m_request.rock_kit = config.rock_kit;
    m_request.packages = config.packages;
    bool no_random = false;
    if (config.resume) {
        m_request.player = config.resume->player;
        const auto nonce = TryMakeSessionSecret();
        no_random = !nonce;
        m_request.nonce = nonce.value_or(SessionNonce{});
        m_credential = config.resume->credential;
        m_request.credential_number = m_credentialNumber = config.resume->credential_number;
        WipeSecret(m_config.resume->credential);
        m_request.completed_tick = m_completed = config.resume->completed_tick;
        m_request.completed_hash = config.resume->completed_hash;
        m_hasWorld = m_completed != 0;
        m_entered = config.resume->entered;
    } else {
        if (config.identity)
            m_request.identity = PublicIdentity(*config.identity);
        if (ValidSessionCharacter(config.character))
            m_request.character = config.character;
    }
    if (m_link->IsPublicPlaintext() && !config.allow_public_plaintext)
        Fail(SessionJoinRefusal::Unprotected);
    else if (no_random)
        Fail(SessionJoinRefusal::Busy); // the player keeps what it needs to try again
}

SessionJoinClient::~SessionJoinClient() {
    WipeSecret(m_credential);
    if (m_config.identity)
        WipeSecret(*m_config.identity);
}

std::optional<SessionResume> SessionJoinClient::resume() const {
    if (m_request.player == 0 || m_left || m_forgotten)
        return std::nullopt;
    SessionResume result{m_request.player, m_credential, 0, 0, m_entered, m_credentialNumber};
    if (m_hasWorld) {
        result.completed_tick = m_completed;
        if (m_verified && m_verified->tick == m_completed)
            result.completed_hash = m_verified->hash.value_or(0);
        else if (m_request.completed_tick == m_completed)
            result.completed_hash = m_request.completed_hash;
    }
    return result;
}

void SessionJoinClient::BindPrediction(std::weak_ptr<BodyPrediction> prediction) {
    m_prediction = std::move(prediction);
    UpdatePrediction();
}

void SessionJoinClient::SetEpoch(std::uint32_t epoch) {
    if (epoch == m_epoch)
        return;
    m_epoch = epoch;
    UpdatePrediction();
}

void SessionJoinClient::UpdatePrediction() {
    const auto prediction = m_prediction.lock();
    if (!prediction)
        return;
    if (m_epoch == 0)
        prediction->Suspend(PredictionStatus::Discontinuity);
    else
        prediction->BeginSession(m_epoch);
}

void SessionJoinClient::Fail(SessionJoinRefusal reason) {
    if (m_phase == SessionJoinPhase::Failed)
        return;
    m_phase = SessionJoinPhase::Failed;
    m_refusal = reason;
    m_staged = {};
    m_early.clear();
    m_ticks.clear();
    SetEpoch(0);
    m_link->Close();
}

void SessionJoinClient::Leave() {
    m_left = true;
    if (m_phase == SessionJoinPhase::Failed || m_phase == SessionJoinPhase::Leaving)
        return;
    // The host has not heard of this player yet.
    if (!m_link->sealed())
        return Fail(SessionJoinRefusal::Closed);
    m_phase = SessionJoinPhase::Leaving;
    SetEpoch(0);
    m_staged = {};
    m_early.clear();
    m_ticks.clear();
    m_heard = m_polls;
    (void)m_link->SendFrame(EncodeSessionLeave());
}

SessionProofContext SessionJoinClient::Context() const {
    return {m_link->binding(), m_challenge.value_or(SessionNonce{}), m_config.world};
}

void SessionJoinClient::Ask() {
    m_asked = m_link->sealed();
    if (m_asked)
        (void)m_link->SendFrame(EncodeSessionJoinRequest(m_request));
    else
        m_link->Greet();
}

void SessionJoinClient::Poll() {
    if (m_phase == SessionJoinPhase::Failed)
        return;
    if (m_phase == SessionJoinPhase::Requesting && m_polls % m_config.resend_polls == 0)
        Ask();
    ++m_polls;
    if (m_phase == SessionJoinPhase::Leaving) {
        bool answered = false;
        const bool open = Drain(*m_link, [&](const SessionFrame& frame) {
            answered = PeekSessionJoinTag(frame) == SessionJoinTag::Refuse;
            return !answered;
        });
        if (answered || !open || m_polls - m_heard >= m_config.stall_polls)
            return Fail(SessionJoinRefusal::Closed);
        if ((m_polls - m_heard) % m_config.resend_polls == 0)
            (void)m_link->SendFrame(EncodeSessionLeave());
        return;
    }
    const bool open = Drain(*m_link, [&](const SessionFrame& frame) {
        m_heard = m_polls;
        Handle(frame);
        return m_phase != SessionJoinPhase::Failed;
    });
    if (m_phase == SessionJoinPhase::Failed)
        return;
    if (!open)
        return Fail(SessionJoinRefusal::Closed);
    if (m_phase == SessionJoinPhase::Requesting && !m_asked && m_link->sealed()) {
        m_heard = m_polls;
        Ask();
    }
    if (m_polls - m_heard >= m_config.stall_polls)
        return Fail(SessionJoinRefusal::Timeout);
    if (m_phase == SessionJoinPhase::Restoring) {
        const auto work = m_hooks.restore(m_accept.base_tick, m_staged);
        if (work == JoinWork::Failed)
            return Fail(SessionJoinRefusal::Incompatible);
        if (work == JoinWork::Ready) {
            m_staged = {};
            m_completed = m_accept.base_tick;
            m_hasWorld = true;
            m_phase = SessionJoinPhase::CatchingUp;
        }
    }
    if (m_phase == SessionJoinPhase::CatchingUp || m_phase == SessionJoinPhase::Active)
        Apply();
    if (m_phase != SessionJoinPhase::Failed)
        Acknowledge();
}

void SessionJoinClient::Handle(const SessionFrame& frame) {
    const auto tag = PeekSessionJoinTag(frame);
    if (tag == SessionJoinTag::Refuse) {
        SessionJoinRefusal reason{};
        std::string detail;
        if (!DecodeSessionJoinRefuseDetail(frame, reason, detail))
            return Fail(SessionJoinRefusal::Protocol);
        m_refusalDetail = std::move(detail);
        // The host drops a join that ends before its avatar, so nothing is left to return to.
        // Anybody on the way can refuse before the link is encrypted. That costs no place.
        m_forgotten = m_config.resume && !m_entered && m_link->sealed() &&
                      reason == SessionJoinRefusal::Credential;
        return Fail(reason);
    }
    if (tag == SessionJoinTag::Challenge) {
        SessionNonce nonce;
        // Only one question belongs to a connection, and a player that named nobody gets none.
        const bool signs = m_request.identity != SessionIdentity{};
        if (!DecodeSessionChallenge(frame, nonce) || (!m_config.resume && !signs) ||
            (m_challenge && *m_challenge != nonce))
            return Fail(SessionJoinRefusal::Protocol);
        m_challenge = nonce;
        if (m_phase == SessionJoinPhase::Requesting)
            (void)m_link->SendFrame(
                signs && m_config.identity
                    ? EncodeSessionSignature(SignSession(*m_config.identity, m_request, Context()))
                    : EncodeSessionProof(ProveSession(
                          m_credential, SessionProofSide::Player, m_request, Context())));
        return;
    }
    if (tag == SessionJoinTag::Accept) {
        SessionJoinAccept accept;
        if (!DecodeSessionJoinAccept(frame, accept))
            return Fail(SessionJoinRefusal::Protocol);
        OnAccept(accept);
        return WipeSecret(accept.credential);
    }
    if (tag == SessionJoinTag::Piece) {
        SessionJoinPiece piece;
        if (!DecodeSessionJoinPiece(frame, piece))
            return Fail(SessionJoinRefusal::Protocol);
        return OnPiece(std::move(piece));
    }
    if (tag == SessionJoinTag::Tick) {
        SessionTickFrame tick;
        if (!DecodeSessionTick(frame, tick))
            return Fail(SessionJoinRefusal::Protocol);
        const auto completed =
            m_phase == SessionJoinPhase::CatchingUp || m_phase == SessionJoinPhase::Active
                ? m_completed
                : m_accept.base_tick;
        // Records are the same in every attempt. The host sends again what is not kept.
        if (m_accept.attempt != 0 && tick.record.tick > completed &&
            tick.record.tick - completed <= m_config.buffered_ticks)
            m_ticks.try_emplace(tick.record.tick, std::move(tick));
        return;
    }
    Fail(SessionJoinRefusal::Protocol);
}

void SessionJoinClient::OnAccept(const SessionJoinAccept& accept) {
    if (accept.attempt <= m_accept.attempt)
        return;
    // Only the first answer can continue the world that the request named.
    const bool replay = accept.checkpoint_bytes == 0;
    if ((replay && (m_accept.attempt != 0 || !m_hasWorld || accept.base_tick != m_completed)) ||
        accept.checkpoint_bytes > m_config.checkpoint_bytes ||
        (m_request.player != 0 && m_request.player != accept.player) ||
        accept.returning != m_config.resume.has_value())
        return Fail(SessionJoinRefusal::Protocol);
    // Somebody else may answer at the host's address.
    // It proves itself once. The link is sealed, so the later answers come from the same host.
    if (accept.returning && m_accept.attempt == 0 &&
        (!m_challenge ||
         !SameProof(accept.proof,
                    ProveSession(m_credential, SessionProofSide::Host, m_request, Context()))))
        return Fail(SessionJoinRefusal::Credential);
    m_accept = accept;
    WipeSecret(m_accept.credential);
    m_request.player = accept.player;
    m_credential = accept.credential;
    m_credentialNumber = accept.credential_number;
    m_staged = {};
    m_early.clear();
    m_nextPiece = 0;
    m_ticks.clear();
    m_verified.reset();
    SetEpoch(0);
    m_phase = replay ? SessionJoinPhase::CatchingUp : SessionJoinPhase::Transferring;
}

// Keeps a few pieces that arrive early. Memory grows only with bytes that arrived.
void SessionJoinClient::OnPiece(SessionJoinPiece&& piece) {
    if (m_phase != SessionJoinPhase::Transferring || piece.attempt != m_accept.attempt ||
        piece.index < m_nextPiece)
        return;
    const std::size_t early = piece.index - m_nextPiece;
    if (early >= kMaxJoinPieceWindow || (early + 1) * m_accept.piece_bytes > kMaxJoinWindowBytes)
        return;
    const auto offset = std::uint64_t{piece.index} * m_accept.piece_bytes;
    if (offset >= m_accept.checkpoint_bytes ||
        piece.bytes.size() !=
            std::min<std::uint64_t>(m_accept.piece_bytes, m_accept.checkpoint_bytes - offset))
        return Fail(SessionJoinRefusal::Protocol);
    m_early.try_emplace(piece.index, std::move(piece.bytes));
    for (auto next = m_early.begin(); next != m_early.end() && next->first == m_nextPiece;
         next = m_early.erase(next)) {
        m_staged.append(next->second.begin(), next->second.end());
        ++m_nextPiece;
    }
    if (m_staged.size() == m_accept.checkpoint_bytes)
        FinishTransfer();
}

void SessionJoinClient::FinishTransfer() {
    if (Digest(m_staged) != m_accept.checkpoint_digest)
        return Fail(SessionJoinRefusal::Protocol);
    m_phase = SessionJoinPhase::Restoring;
}

void SessionJoinClient::Apply() {
    for (std::size_t count = 0; count < m_config.ticks_per_poll; ++count) {
        const auto next = m_ticks.find(m_completed + 1);
        if (next == m_ticks.end())
            return;
        const auto frame = std::move(next->second);
        m_ticks.erase(next);
        std::optional<std::uint64_t> hash;
        if (!m_hooks.apply(frame.record, frame.verify, hash) || (frame.verify && !hash)) {
            // The world is between two ticks. A return needs a checkpoint.
            m_hasWorld = false;
            return Fail(SessionJoinRefusal::Diverged);
        }
        m_completed = frame.record.tick;
        if (frame.verify)
            m_verified = SessionTickAck{m_accept.attempt, m_completed, hash};
        for (const auto& event : frame.record.events) {
            if (event.player != m_request.player)
                continue;
            const bool active =
                event.kind == SessionEventKind::Activate || event.kind == SessionEventKind::Resume;
            m_phase = active ? SessionJoinPhase::Active : SessionJoinPhase::CatchingUp;
            m_entered = m_entered || active;
            SetEpoch(active ? event.epoch : 0);
            m_sequence = 0;
        }
    }
}

// Repeats the newest state every time, so a lost acknowledgement needs no timer, and a
// long restore still shows the host that the player is there.
void SessionJoinClient::Acknowledge() {
    if (m_accept.attempt == 0)
        return;
    if (m_phase == SessionJoinPhase::Transferring || m_phase == SessionJoinPhase::Restoring) {
        (void)m_link->SendFrame(EncodeSessionPieceAck({m_accept.attempt, m_nextPiece}));
        return;
    }
    if (m_verified)
        (void)m_link->SendFrame(EncodeSessionTickAck(*m_verified));
    if (!m_verified || m_verified->tick != m_completed)
        (void)m_link->SendFrame(
            EncodeSessionTickAck({m_accept.attempt, m_completed, std::nullopt}));
}

bool SessionJoinClient::SendInput(std::span<const std::uint8_t> bytes) {
    // The numbers of the inputs never wrap: after the last one nothing more is sent.
    if (m_phase != SessionJoinPhase::Active || bytes.size() > kMaxSessionInputBytes ||
        m_sequence == std::numeric_limits<std::uint32_t>::max())
        return false;
    return m_link->SendFrame(
        EncodeSessionInput({m_epoch, ++m_sequence, {bytes.begin(), bytes.end()}}),
        FrameDelivery::Unreliable);
}

} // namespace Luminumbra::Net
