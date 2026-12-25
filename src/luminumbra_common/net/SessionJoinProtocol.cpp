#include "SessionJoinProtocol.h"

#include <algorithm>
#include <concepts>
#include <utility>

namespace Luminumbra::Net {
namespace {
using Bytes = std::span<const std::uint8_t>;
constexpr std::size_t kHeader = 5;

class Writer {
public:
    explicit Writer(SessionJoinTag tag) {
        put(static_cast<std::uint8_t>(tag));
        put(std::uint32_t{0});
    }

    template<std::unsigned_integral T>
    void put(T value) {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            m_frame.push_back(static_cast<std::uint8_t>(std::uint64_t{value} >> (8 * i)));
    }

    void bytes(Bytes value) {
        m_frame.insert(m_frame.end(), value.begin(), value.end());
    }

    void text(std::string_view value) {
        for (const char c : value)
            put(static_cast<std::uint8_t>(c));
    }

    SessionFrame finish() {
        const auto size = static_cast<std::uint32_t>(m_frame.size() - kHeader);
        for (std::size_t i = 0; i < 4; ++i)
            m_frame[1 + i] = static_cast<std::uint8_t>(size >> (8 * i));
        return std::move(m_frame);
    }

private:
    SessionFrame m_frame;
};

// A failed read latches, so a decoder checks once at the end.
class Reader {
public:
    Reader(Bytes frame, SessionJoinTag tag)
        : m_rest(frame) {
        const auto type = get<std::uint8_t>();
        const auto size = get<std::uint32_t>();
        m_ok = m_ok && type == static_cast<std::uint8_t>(tag) && size == m_rest.size();
    }

    template<std::unsigned_integral T>
    T get() {
        std::uint64_t value = 0;
        const auto source = take(sizeof(T));
        for (std::size_t i = 0; i < source.size(); ++i)
            value |= std::uint64_t{source[i]} << (8 * i);
        return static_cast<T>(value);
    }

    Bytes take(std::size_t count) {
        if (!m_ok || count > m_rest.size()) {
            m_ok = false;
            return {};
        }
        const auto result = m_rest.first(count);
        m_rest = m_rest.subspan(count);
        return result;
    }

    std::vector<std::uint8_t> field(std::size_t size, std::size_t maximum) {
        require(size <= maximum);
        const auto source = take(size);
        return {source.begin(), source.end()};
    }

    std::string text(std::size_t size) {
        const auto source = take(size);
        return {source.begin(), source.end()};
    }

    // Credentials, nonces, proofs, identities and signatures.
    template<std::size_t Size>
    void secret(std::array<std::uint8_t, Size>& out) {
        const auto source = take(out.size());
        std::copy(source.begin(), source.end(), out.begin());
    }

    void require(bool condition) {
        m_ok = m_ok && condition;
    }
    [[nodiscard]] bool ok() const {
        return m_ok;
    }
    [[nodiscard]] std::size_t remaining() const {
        return m_rest.size();
    }
    [[nodiscard]] bool end() const {
        return m_ok && m_rest.empty();
    }

private:
    Bytes m_rest;
    bool m_ok = true;
};

bool ValidRecord(const SessionTickRecord& record) {
    const auto valid_event = [](const SessionEvent& event) {
        return event.player != 0 && event.epoch != 0 && event.spawn.size() <= kMaxSpawnBytes &&
               event.kind >= SessionEventKind::Activate && event.kind <= SessionEventKind::Depart &&
               (event.kind == SessionEventKind::Activate || event.spawn.empty());
    };
    const auto valid_input = [](const SessionInput& input) {
        return input.player != 0 && input.bytes.size() <= kMaxSessionInputBytes;
    };
    const auto ordered = [](const auto& entries) {
        return std::ranges::adjacent_find(entries, [](const auto& left, const auto& right) {
                   return left.player >= right.player;
               }) == entries.end();
    };
    return record.tick != 0 && record.events.size() <= kMaxSessionPlayers &&
           record.inputs.size() <= kMaxSessionPlayers &&
           std::ranges::all_of(record.events, valid_event) &&
           std::ranges::all_of(record.inputs, valid_input) && ordered(record.events) &&
           ordered(record.inputs);
}

bool ValidAccept(const SessionJoinAccept& message) {
    if (message.attempt == 0 || message.player == 0 ||
        message.checkpoint_bytes > kMaxJoinCheckpointBytes)
        return false;
    return message.checkpoint_bytes == 0
               ? message.piece_bytes == 0
               : message.piece_bytes != 0 && message.piece_bytes <= kMaxJoinPieceBytes;
}

bool ValidPreset(std::string_view preset) {
    return !preset.empty() && preset.size() <= kMaxWorldPresetBytes &&
           std::ranges::all_of(preset, [](char c) { return c >= ' ' && c <= '~'; });
}
} // namespace

bool ValidSessionCharacter(std::string_view id) {
    return id.empty() || (id.size() <= kMaxCharacterBytes &&
                          std::ranges::all_of(id, [](char c) {
                              return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                          }));
}

const char* DescribeSessionJoinRefusal(SessionJoinRefusal refusal) {
    switch (refusal) {
        case SessionJoinRefusal::None:
            return "no refusal";
        case SessionJoinRefusal::Version:
            return "the session uses another join protocol version";
        case SessionJoinRefusal::Incompatible:
            return "the build, content or configuration does not match the session";
        case SessionJoinRefusal::Full:
            return "the session is full";
        case SessionJoinRefusal::Busy:
            return "the session is handling other joins";
        case SessionJoinRefusal::Credential:
            return "the session does not recognise this player";
        case SessionJoinRefusal::CheckpointUnavailable:
            return "the session could not produce a checkpoint";
        case SessionJoinRefusal::HistoryExpired:
            return "the player fell too far behind the session";
        case SessionJoinRefusal::Timeout:
            return "the player stopped responding";
        case SessionJoinRefusal::Diverged:
            return "the player's world does not match the session";
        case SessionJoinRefusal::Protocol:
            return "the peer sent an invalid frame";
        case SessionJoinRefusal::Closed:
            return "the connection closed";
        case SessionJoinRefusal::Unprotected:
            return "the connection has no encryption and leaves the local network";
        case SessionJoinRefusal::RockKit:
            return "the rock content pack does not match the session";
        case SessionJoinRefusal::Package:
            return "the packages do not match the session";
    }
    return "unknown refusal";
}

std::optional<SessionJoinTag> PeekSessionJoinTag(Bytes frame) {
    if (frame.empty() || frame[0] < static_cast<std::uint8_t>(SessionJoinTag::Hello) ||
        frame[0] > static_cast<std::uint8_t>(SessionJoinTag::Request))
        return std::nullopt;
    return static_cast<SessionJoinTag>(frame[0]);
}

SessionFrame EncodeSessionJoinRequest(const SessionJoinRequest& message) {
    Writer out(SessionJoinTag::Request);
    out.put(message.version);
    out.put(message.fingerprint);
    out.put(message.rock_kit);
    out.put(static_cast<std::uint8_t>(message.packages.size()));
    for (const auto& package : message.packages) {
        out.put(static_cast<std::uint8_t>(package.id.size()));
        out.text(package.id);
        out.put(package.digest);
    }
    out.put(message.player);
    out.put(message.credential_number);
    out.bytes(message.nonce);
    out.put(message.completed_tick);
    out.put(message.completed_hash);
    out.bytes(message.identity);
    out.put(static_cast<std::uint8_t>(message.character.size()));
    out.text(message.character);
    return out.finish();
}

bool DecodeSessionJoinRequest(Bytes frame, SessionJoinRequest& out) {
    Reader in(frame, SessionJoinTag::Request);
    out.version = in.get<std::uint16_t>();
    // A later version may have another layout. Its number alone is enough to refuse it.
    if (in.ok() && out.version != kSessionJoinVersion)
        return true;
    out.fingerprint = in.get<std::uint64_t>();
    out.rock_kit = in.get<std::uint64_t>();
    const auto packages = in.get<std::uint8_t>();
    in.require(packages <= luminumbra::mods::PackageIdentity::kMaxCount);
    out.packages.clear();
    for (std::size_t i = 0; in.ok() && i < packages; ++i) {
        auto& package = out.packages.emplace_back();
        package.id = in.text(in.get<std::uint8_t>());
        package.digest = in.get<std::uint64_t>();
    }
    in.require(luminumbra::mods::ValidPackageIdentities(out.packages));
    out.player = in.get<std::uint64_t>();
    out.credential_number = in.get<std::uint32_t>();
    in.require((out.player == 0) == (out.credential_number == 0));
    in.secret(out.nonce);
    out.completed_tick = in.get<std::uint64_t>();
    out.completed_hash = in.get<std::uint64_t>();
    in.secret(out.identity);
    in.require(out.player == 0 || out.identity == SessionIdentity{});
    const auto character = in.get<std::uint8_t>();
    in.require(character <= kMaxCharacterBytes);
    out.character = in.text(character);
    in.require(ValidSessionCharacter(out.character) && (out.player == 0 || out.character.empty()));
    return in.end();
}

SessionFrame EncodeSessionJoinAccept(const SessionJoinAccept& message) {
    Writer out(SessionJoinTag::Accept);
    out.put(message.attempt);
    out.put(message.player);
    out.put(static_cast<std::uint8_t>(message.returning));
    if (message.returning)
        out.bytes(message.proof);
    out.bytes(message.credential);
    out.put(message.credential_number);
    out.put(message.base_tick);
    out.put(message.checkpoint_bytes);
    out.put(message.piece_bytes);
    out.put(message.checkpoint_digest);
    return out.finish();
}

bool DecodeSessionJoinAccept(Bytes frame, SessionJoinAccept& out) {
    Reader in(frame, SessionJoinTag::Accept);
    out.attempt = in.get<std::uint32_t>();
    out.player = in.get<std::uint64_t>();
    const auto returning = in.get<std::uint8_t>();
    in.require(returning <= 1);
    out.returning = returning != 0;
    if (out.returning)
        in.secret(out.proof);
    in.secret(out.credential);
    out.credential_number = in.get<std::uint32_t>();
    in.require(out.credential_number != 0);
    out.base_tick = in.get<std::uint64_t>();
    out.checkpoint_bytes = in.get<std::uint32_t>();
    out.piece_bytes = in.get<std::uint32_t>();
    out.checkpoint_digest = in.get<std::uint64_t>();
    return in.end() && ValidAccept(out);
}

SessionFrame EncodeSessionJoinRefuse(SessionJoinRefusal refusal, std::string_view detail) {
    Writer out(SessionJoinTag::Refuse);
    out.put(static_cast<std::uint8_t>(refusal));
    if (refusal == SessionJoinRefusal::Package)
        out.text(detail);
    return out.finish();
}

bool DecodeSessionJoinRefuse(Bytes frame, SessionJoinRefusal& out) {
    std::string detail;
    return DecodeSessionJoinRefuseDetail(frame, out, detail);
}

bool DecodeSessionJoinRefuseDetail(Bytes frame, SessionJoinRefusal& out, std::string& detail) {
    Reader in(frame, SessionJoinTag::Refuse);
    const auto value = in.get<std::uint8_t>();
    out = static_cast<SessionJoinRefusal>(value);
    detail.clear();
    if (out == SessionJoinRefusal::Package) {
        in.require(in.remaining() != 0 && in.remaining() <= kMaxRefusalDetailBytes);
        if (in.ok())
            detail = in.text(in.remaining());
        in.require(std::ranges::all_of(detail, [](char c) { return c >= ' ' && c <= '~'; }));
    }
    return in.end() && value != 0 &&
           value <= static_cast<std::uint8_t>(SessionJoinRefusal::Package);
}

SessionFrame EncodeSessionJoinPiece(std::uint32_t attempt, std::uint32_t index, Bytes bytes) {
    Writer out(SessionJoinTag::Piece);
    out.put(attempt);
    out.put(index);
    out.bytes(bytes);
    return out.finish();
}

bool DecodeSessionJoinPiece(Bytes frame, SessionJoinPiece& out) {
    Reader in(frame, SessionJoinTag::Piece);
    out.attempt = in.get<std::uint32_t>();
    out.index = in.get<std::uint32_t>();
    in.require(in.remaining() != 0);
    out.bytes = in.field(in.remaining(), kMaxJoinPieceBytes);
    return in.end();
}

SessionFrame EncodeSessionPieceAck(const SessionPieceAck& message) {
    Writer out(SessionJoinTag::PieceAck);
    out.put(message.attempt);
    out.put(message.next);
    return out.finish();
}

bool DecodeSessionPieceAck(Bytes frame, SessionPieceAck& out) {
    Reader in(frame, SessionJoinTag::PieceAck);
    out.attempt = in.get<std::uint32_t>();
    out.next = in.get<std::uint32_t>();
    return in.end();
}

SessionFrame EncodeSessionTick(const SessionTickFrame& message) {
    const auto& record = message.record;
    if (!ValidRecord(record))
        return {};
    Writer out(SessionJoinTag::Tick);
    out.put(static_cast<std::uint8_t>(message.verify));
    out.put(record.tick);
    out.put(static_cast<std::uint8_t>(record.events.size()));
    out.put(static_cast<std::uint8_t>(record.inputs.size()));
    for (const auto& event : record.events) {
        out.put(static_cast<std::uint8_t>(event.kind));
        out.put(event.player);
        out.put(event.epoch);
        out.put(static_cast<std::uint8_t>(event.spawn.size()));
        out.bytes(event.spawn);
    }
    for (const auto& input : record.inputs) {
        out.put(input.player);
        out.put(static_cast<std::uint16_t>(input.bytes.size()));
        out.bytes(input.bytes);
    }
    auto frame = out.finish();
    return frame.size() <= kMaxTickRecordBytes ? std::move(frame) : SessionFrame{};
}

bool DecodeSessionTick(Bytes frame, SessionTickFrame& out) {
    if (frame.size() > kMaxTickRecordBytes)
        return false;
    Reader in(frame, SessionJoinTag::Tick);
    const auto verify = in.get<std::uint8_t>();
    in.require(verify <= 1);
    out.verify = verify != 0;
    auto& record = out.record;
    record = {};
    record.tick = in.get<std::uint64_t>();
    const auto events = in.get<std::uint8_t>();
    const auto inputs = in.get<std::uint8_t>();
    in.require(events <= kMaxSessionPlayers && inputs <= kMaxSessionPlayers);
    for (std::size_t i = 0; in.ok() && i < events; ++i) {
        auto& event = record.events.emplace_back();
        event.kind = static_cast<SessionEventKind>(in.get<std::uint8_t>());
        event.player = in.get<std::uint64_t>();
        event.epoch = in.get<std::uint32_t>();
        event.spawn = in.field(in.get<std::uint8_t>(), kMaxSpawnBytes);
    }
    for (std::size_t i = 0; in.ok() && i < inputs; ++i) {
        auto& input = record.inputs.emplace_back();
        input.player = in.get<std::uint64_t>();
        input.bytes = in.field(in.get<std::uint16_t>(), kMaxSessionInputBytes);
    }
    return in.end() && ValidRecord(record);
}

SessionFrame EncodeSessionTickAck(const SessionTickAck& message) {
    Writer out(SessionJoinTag::TickAck);
    out.put(message.attempt);
    out.put(message.tick);
    out.put(static_cast<std::uint8_t>(message.hash.has_value()));
    if (message.hash)
        out.put(*message.hash);
    return out.finish();
}

bool DecodeSessionTickAck(Bytes frame, SessionTickAck& out) {
    Reader in(frame, SessionJoinTag::TickAck);
    out.attempt = in.get<std::uint32_t>();
    out.tick = in.get<std::uint64_t>();
    const auto hashed = in.get<std::uint8_t>();
    in.require(hashed <= 1);
    out.hash.reset();
    if (in.ok() && hashed == 1)
        out.hash = in.get<std::uint64_t>();
    return in.end();
}

SessionFrame EncodeSessionInput(const SessionInputMsg& message) {
    if (message.bytes.size() > kMaxSessionInputBytes)
        return {};
    Writer out(SessionJoinTag::Input);
    out.put(message.epoch);
    out.put(message.sequence);
    out.bytes(message.bytes);
    return out.finish();
}

bool DecodeSessionInput(Bytes frame, SessionInputMsg& out) {
    Reader in(frame, SessionJoinTag::Input);
    out.epoch = in.get<std::uint32_t>();
    out.sequence = in.get<std::uint32_t>();
    out.bytes = in.field(in.remaining(), kMaxSessionInputBytes);
    return in.end();
}

SessionFrame EncodeSessionLeave() {
    return Writer(SessionJoinTag::Leave).finish();
}

bool DecodeSessionLeave(Bytes frame) {
    return Reader(frame, SessionJoinTag::Leave).end();
}

SessionFrame EncodeSessionChallenge(const SessionNonce& nonce) {
    Writer out(SessionJoinTag::Challenge);
    out.bytes(nonce);
    return out.finish();
}

bool DecodeSessionChallenge(Bytes frame, SessionNonce& out) {
    Reader in(frame, SessionJoinTag::Challenge);
    in.secret(out);
    return in.end();
}

SessionFrame EncodeSessionProof(const SessionProof& proof) {
    Writer out(SessionJoinTag::Proof);
    out.bytes(proof);
    return out.finish();
}

bool DecodeSessionProof(Bytes frame, SessionProof& out) {
    Reader in(frame, SessionJoinTag::Proof);
    in.secret(out);
    return in.end();
}

SessionFrame EncodeSessionSignature(const SessionSignature& signature) {
    Writer out(SessionJoinTag::Signature);
    out.bytes(signature);
    return out.finish();
}

bool DecodeSessionSignature(Bytes frame, SessionSignature& out) {
    Reader in(frame, SessionJoinTag::Signature);
    in.secret(out);
    return in.end();
}

SessionFrame EncodeSessionHello(const SessionHello& hello) {
    Writer out(SessionJoinTag::Hello);
    out.put(hello.version);
    out.bytes(hello.key);
    return out.finish();
}

bool DecodeSessionHello(Bytes frame, SessionHello& out) {
    Reader in(frame, SessionJoinTag::Hello);
    out.version = in.get<std::uint16_t>();
    if (in.ok() && out.version != kSessionJoinVersion)
        return true;
    in.secret(out.key);
    return in.end();
}

SessionFrame EncodeSessionLinkKey(const SessionLinkKey& key) {
    Writer out(SessionJoinTag::LinkKey);
    out.bytes(key);
    return out.finish();
}

bool DecodeSessionLinkKey(Bytes frame, SessionLinkKey& out) {
    Reader in(frame, SessionJoinTag::LinkKey);
    in.secret(out);
    return in.end();
}

SessionFrame EncodeSessionAsk() {
    return Writer(SessionJoinTag::Ask).finish();
}

bool DecodeSessionAsk(Bytes frame) {
    return Reader(frame, SessionJoinTag::Ask).end();
}

SessionFrame EncodeSessionWorld(const SessionWorldInfo& world) {
    if (!ValidPreset(world.preset))
        return {};
    Writer out(SessionJoinTag::World);
    out.put(world.version);
    out.put(world.seed);
    out.put(static_cast<std::uint8_t>(world.preset.size()));
    out.text(world.preset);
    return out.finish();
}

bool DecodeSessionWorld(Bytes frame, SessionWorldInfo& out) {
    Reader in(frame, SessionJoinTag::World);
    out.version = in.get<std::uint16_t>();
    out.seed = in.get<std::uint64_t>();
    const auto size = in.get<std::uint8_t>();
    in.require(size <= kMaxWorldPresetBytes);
    out.preset = in.text(size);
    return in.end() && ValidPreset(out.preset);
}

} // namespace Luminumbra::Net
