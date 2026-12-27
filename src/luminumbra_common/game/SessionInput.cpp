#include "SessionInput.h"

#include "../body/BodyCodec.h"
#include "../body/BodyProfile.h"
#include "../net/SessionJoinProtocol.h"
#include "../world/GameSession.h"
#include "../world/SessionAction.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace Luminumbra::world {
namespace {
namespace body = luminumbra::body;

// Every field that the ledger itself does not check.
bool Fits(const body::BodyIntentV1& command,
          const body::BodyProfile& profile,
          const body::BodyRegistry& roster) {
    if (command.command_sequence == 0 || command.edges.size() > profile.limits.edges_per_command ||
        body::EncodedIntentSize(command) > profile.limits.command_bytes)
        return false;
    return std::ranges::all_of(command.edges, [&](const body::BodyEdge& edge) {
        // Session worlds have no seats. Only bodies of this session and items can be a
        // target. An item that is already gone is refused by the hands, not here, so a
        // late command still moves its body.
        const bool item = edge.target && edge.target->kind == body::BodyKind::Other &&
                          edge.target->valid() && edge.verb_namespace == body::verbs::kHandling &&
                          (edge.verb == body::verbs::kGrab || edge.verb == body::verbs::kThrow);
        return profile.verbs.Supports(edge) && !edge.seat &&
               (!edge.target || item || roster.Find(*edge.target) != nullptr);
    });
}
} // namespace

std::vector<std::uint8_t> EncodeSessionIntents(std::span<const body::BodyIntentV1> commands,
                                               std::size_t room) {
    if (commands.empty() || std::ranges::adjacent_find(commands, [](const auto& a, const auto& b) {
                                return a.tick >= b.tick;
                            }) != commands.end())
        return {};
    std::vector<std::vector<std::uint8_t>> parts;
    std::size_t size = 1;
    for (std::size_t i = commands.size(); i-- > 0 && parts.size() < kMaxSessionIntents;) {
        std::vector<std::uint8_t> bytes;
        if (!body::EncodeIntent(commands[i], bytes).ok() ||
            bytes.size() > std::numeric_limits<std::uint8_t>::max() ||
            size + 1 + bytes.size() > std::min(room, Net::kMaxSessionInputBytes))
            break;
        size += 1 + bytes.size();
        parts.push_back(std::move(bytes));
    }
    if (parts.empty())
        return {};
    std::vector<std::uint8_t> out{static_cast<std::uint8_t>(SessionInputKind::Body)};
    out.reserve(size);
    for (std::size_t i = parts.size(); i-- > 0;) {
        out.push_back(static_cast<std::uint8_t>(parts[i].size()));
        out.insert(out.end(), parts[i].begin(), parts[i].end());
    }
    return out;
}

std::vector<std::uint8_t> JoinSessionInput(const SessionAction& action,
                                           std::span<const std::uint8_t> body) {
    if (GuardedSessionAction(action.kind) ||
        1 + kSessionActionBytes + body.size() > Net::kMaxSessionInputBytes)
        return {};
    std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(SessionInputKind::Action)};
    const auto encoded = EncodeSessionAction(action);
    bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

std::vector<std::uint8_t> JoinSessionInput(const SessionAction& action,
                                           const SessionGuard& guard,
                                           std::span<const std::uint8_t> body) {
    if (SessionActionInputBytes(true) + body.size() > Net::kMaxSessionInputBytes)
        return {};
    const auto encoded = EncodeGuardedSessionAction(action, guard);
    if (!encoded)
        return {};
    std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(SessionInputKind::Guarded)};
    bytes.insert(bytes.end(), encoded->begin(), encoded->end());
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

std::size_t SessionActionInputBytes(bool guarded) {
    return 1 + (guarded ? kGuardedSessionActionBytes : kSessionActionBytes);
}

SplitSessionInput SplitSessionActionInput(std::span<const std::uint8_t> bytes) {
    SplitSessionInput split;
    split.body = bytes;
    if (bytes.empty())
        return split;
    const bool plain = bytes[0] == static_cast<std::uint8_t>(SessionInputKind::Action);
    const bool guarded = bytes[0] == static_cast<std::uint8_t>(SessionInputKind::Guarded);
    if (!plain && !guarded)
        return split;
    split.envelope = true;
    const auto size = guarded ? kGuardedSessionActionBytes : kSessionActionBytes;
    const auto length = std::min(size, bytes.size() - 1);
    SessionAction action;
    SessionGuard guard;
    if (guarded ? DecodeGuardedSessionAction(bytes.subspan(1, length), action, guard)
                : DecodeSessionAction(bytes.subspan(1, length), action)) {
        split.action = action;
        if (guarded)
            split.guard = guard;
    }
    split.body = bytes.subspan(1 + length);
    return split;
}

bool DecodeSessionIntents(std::span<const std::uint8_t> bytes,
                          std::vector<body::BodyIntentV1>& commands) {
    commands.clear();
    if (bytes.size() < 2 || bytes.size() > Net::kMaxSessionInputBytes ||
        bytes[0] != static_cast<std::uint8_t>(SessionInputKind::Body))
        return false;
    std::vector<body::BodyIntentV1> decoded;
    for (std::size_t at = 1; at < bytes.size();) {
        const std::size_t length = bytes[at++];
        body::BodyIntentV1 command;
        if (decoded.size() == kMaxSessionIntents || length == 0 || length > bytes.size() - at ||
            !body::DecodeIntent(bytes.subspan(at, length), command).ok() ||
            (!decoded.empty() && command.tick <= decoded.back().tick))
            return false;
        at += length;
        decoded.push_back(std::move(command));
    }
    commands = std::move(decoded);
    return true;
}

SessionInputResult AdmitSessionInput(GameSession& session,
                                     const body::BodyKey& key,
                                     std::uint64_t tick,
                                     std::span<const std::uint8_t> bytes) {
    SessionInputResult result;
    auto* entry = session.BodyRoster().Find(key);
    const auto& plan = session.BodyPlan();
    std::vector<body::BodyIntentV1> commands;
    if (!entry || !plan || !plan->profile || entry->ledger.next_tick() != tick ||
        !DecodeSessionIntents(bytes, commands)) {
        result.refused = 1;
        return result;
    }
    auto& ledger = entry->ledger;
    for (std::size_t i = 0; i < commands.size(); ++i) {
        auto& command = commands[i];
        if (!Fits(command, *plan->profile, session.BodyRoster())) {
            ++result.refused;
            continue;
        }
        if (i + 1 == commands.size() && command.tick < tick) {
            auto newest = ledger.state().ledger.last_command_sequence;
            for (const auto& [at, waiting] : ledger.pending_commands())
                newest = std::max(newest, waiting.command_sequence);
            if (command.command_sequence > newest)
                command.tick = tick;
        }
        if (command.tick >= tick &&
            command.command_sequence <= ledger.state().ledger.last_command_sequence) {
            ++result.refused;
            continue;
        }
        const auto admitted = ledger.Admit(command);
        switch (admitted.status) {
            case body::AdmitStatus::Accepted:
                // A late repeat without a new edge changes nothing.
                ++(admitted.late && admitted.receipts.empty() ? result.repeated : result.accepted);
                break;
            case body::AdmitStatus::Duplicate:
            case body::AdmitStatus::ConflictingDuplicate:
                ++result.repeated;
                break;
            default:
                ++result.refused;
        }
    }
    return result;
}

} // namespace Luminumbra::world
