#include "replay/BodyTickRecord.h"

#include "ai/BodyWish.h"
#include "animation/RigCompanion.h"
#include "body/BodyProfile.h"
#include "body/BodyStep.h"
#include "body/CollisionView.h"
#include "net/BodyCommands.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Replay {
namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr std::uint8_t kTickVersion = 1;
constexpr std::size_t kMaxLateReceipts =
    2 * Net::kBodyEnvelopeCommands * body::kMaxNewEdgesPerCommand;
static_assert(kBodyReplayOwners == body::kViewOwnerBudget);
static_assert(14 + kBodyReplayOwners *
                       (31 + Net::kBodyEnvelopeCommands * (2 + body::kMaxCommandBytes) + 5 +
                        kMaxLateReceipts * body::kEncodedReceiptBytes) <=
              kMaxBodyTickBytes);

template<typename T>
void Put(Bytes& out, T value) {
    const auto bits = static_cast<std::uint64_t>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
}

// Writes into bytes the caller already sized. GCC 15 for UCRT64 reports a false
// stringop-overflow when push_back is inlined into a freshly emplaced, empty vector.
template<typename T>
std::size_t PutAt(Bytes& out, std::size_t at, T value) {
    const auto bits = static_cast<std::uint64_t>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out[at + i] = static_cast<std::uint8_t>(bits >> (8 * i));
    return at + sizeof(T);
}

void PutKey(Bytes& out, body::BodyKey key) {
    Put(out, key.kind);
    Put(out, key.id);
    Put(out, key.generation);
}

struct Reader {
    std::span<const std::uint8_t> bytes;

    template<typename T>
    bool Get(T& out) {
        if (bytes.size() < sizeof(T))
            return false;
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
        bytes = bytes.subspan(sizeof(T));
        out = static_cast<T>(value);
        return true;
    }
    bool Key(body::BodyKey& key) {
        return Get(key.kind) && Get(key.id) && Get(key.generation) && key.valid();
    }
    bool Block(std::span<const std::uint8_t>& block, std::size_t limit) {
        std::uint16_t size = 0;
        if (!Get(size) || size > limit || bytes.size() < size)
            return false;
        block = bytes.first(size);
        bytes = bytes.subspan(size);
        return true;
    }
};

// Only the explicitly installed neutral biped can be reconstructed by this
// host. Pin its actual compiled authority and geometry, never visual metadata.
std::shared_ptr<const body::BodyProfile> CompileNeutralProfile() {
    body::RigGeometry rig;
    rig.envelope = {1800000, 300000, 350000};
    rig.capabilities = body::kCapBipedGait;
    const auto digest = body::Sha256Hex("biped.v1:capsule_mm(300,1500,300):step_mm(350)");
    // Ordinary literals: doxygen misparses multi-line raw strings here.
    const auto document =
        "{\"schema\":\"luminumbra.body_profile.v1\",\"id\":\"replay.biped\",\"revision\":1,\n"
        "        \"rig\":{\"plan\":\"biped\",\"authority\":\"" +
        digest +
        std::string(
            "\"},\n"
            "        \"physical\":{\"mass_g\":70000,\"media\":[\"ground\"],\"materials\":[1]},\n"
            "        \"capabilities\":[\"biped_gait\"],\n"
            "        "
            "\"features\":[{\"id\":\"neutral\",\"module\":1,\"api\":{\"major\":1,\"minor\":0},\n"
            "        "
            "\"state\":{\"schema\":1,\"bytes\":24},\"phase\":\"motion\",\"writes\":[\"root\"],"
            "\"capabilities\":[\"biped_gait\"],\n"
            "        "
            "\"verbs\":[\"core.jump\",\"core.traverse\",\"handling.use\",\"handling.guard\","
            "\"handling.melee\"]}]}");
    body::ProfileInputs in{};
    in.profile = document;
    in.rig = &rig;
    in.rig_authority = digest;
    std::shared_ptr<const body::BodyProfile> profile;
    body::ProfileError error;
    if (!body::CompileBodyProfile(in, profile, error))
        throw std::logic_error(error.rule + " " + error.message);
    return profile;
}

const std::shared_ptr<const body::BodyProfile>& Profile() {
    static const auto compiled = CompileNeutralProfile();
    return compiled;
}

Net::BodyWireIdentity Identity(std::uint32_t rules) {
    const auto& profile = *Profile();
    Net::BodyWireIdentity id;
    id.rules_revision = rules;
    id.body_digest = profile.authority_sha256;
    id.rig_digest = profile.rig_authority;
    id.item_digest = body::Sha256Hex("empty-items.v1");
    id.module_digest = body::Sha256Hex("neutral.v1:grants.v1:patrol.v1:events.v1");
    id.plugin_features = profile.caps.plugin_features;
    id.state_bytes = profile.caps.state_bytes;
    id.id_length = profile.caps.id_length;
    id.events = profile.caps.events;
    id.core_handling_mask = profile.verbs.core_handling_mask;
    id.modules = profile.verbs.modules;
    id.policy_epoch = 1;
    return id;
}

const BodySpawn* Owner(const BodyReplayBoot& boot, body::BodyKey key) {
    const auto it = std::ranges::find(boot.roster, key, &BodySpawn::key);
    return it == boot.roster.end() ? nullptr : &*it;
}

Bytes BootFields(const BodyReplayBoot& boot) {
    if (boot.roster.empty() || boot.roster.size() > kBodyReplayOwners || !boot.session_epoch ||
        !boot.identity.rules_revision || boot.identity != Identity(boot.identity.rules_revision))
        return {};
    auto out = Net::EncodeBodyHello(boot.identity);
    if (out.empty())
        return {};
    Put(out, boot.session_epoch);
    Put(out, static_cast<std::uint8_t>(boot.roster.size()));
    std::uint32_t previous = 0;
    for (const auto& member : boot.roster) {
        if (member.source <= previous || !member.key.valid() ||
            Owner(boot, member.key) != &member ||
            (member.ai && member.key.kind != body::BodyKind::Creature))
            return {};
        previous = member.source;
        Put(out, member.source);
        PutKey(out, member.key);
        Put(out, static_cast<std::uint8_t>(member.ai));
        for (auto offset : member.offset_mm) {
            if (offset < -body::kSweepLocalRangeMm || offset > body::kSweepLocalRangeMm)
                return {};
            Put(out, offset);
        }
        Put(out, static_cast<std::uint8_t>(member.parent.has_value()));
        if (member.parent) {
            PutKey(out, *member.parent);
            const auto* node = &member;
            std::size_t depth = 0;
            while (node->parent) {
                node = Owner(boot, *node->parent);
                if (!node || ++depth >= boot.roster.size())
                    return {};
            }
        }
    }
    return out;
}

bool ValidCommands(const BodySourceTick& source, std::uint64_t tick) {
    if (!source.source || !source.key.valid() || !source.control_epoch)
        return false;
    if (source.ai_digest)
        return source.commands.empty() && !source.gap_run && source.late_receipts.empty();
    std::uint64_t previous = 0;
    for (const auto& command : source.commands) {
        if (command.key != source.key || command.control_epoch != source.control_epoch ||
            !command.session_epoch || !command.command_sequence || command.tick <= previous ||
            command.tick > tick || (command.tick < tick && command.edges.empty()))
            return false;
        previous = command.tick;
    }
    return (previous != tick) == (source.gap_run != 0);
}

} // namespace

BodyReplayBoot MakeBodyReplayBoot(std::uint32_t rules, std::vector<BodySpawn> roster) {
    if (roster.size() > kBodyReplayOwners)
        return {};
    std::ranges::sort(roster, {}, &BodySpawn::source);
    BodyReplayBoot boot{Identity(rules), 1, std::move(roster), 0};
    boot.roster_digest = body::HashBytes(BootFields(boot));
    return boot;
}

Bytes EncodeBodyBoot(const BodyReplayBoot& boot) {
    auto out = BootFields(boot);
    if (out.empty() || boot.roster_digest != body::HashBytes(out))
        return {};
    Put(out, boot.roster_digest);
    return out;
}

bool DecodeBodyBoot(std::span<const std::uint8_t> bytes, BodyReplayBoot& out) {
    constexpr auto hello = 5 + Net::kBodyIdentityPayloadBytes;
    if (bytes.size() < hello || bytes.size() > kMaxBodyBootBytes)
        return false;
    BodyReplayBoot boot;
    Reader reader{bytes.subspan(hello)};
    const auto frame = bytes.first(hello);
    std::uint8_t count = 0;
    if (!Net::DecodeBodyHello({frame.begin(), frame.end()}, boot.identity) ||
        !reader.Get(boot.session_epoch) || !reader.Get(count) || count > kBodyReplayOwners)
        return false;
    for (std::uint8_t i = 0; i < count; ++i) {
        BodySpawn spawn;
        std::uint8_t ai = 0;
        std::uint8_t parent = 0;
        if (!reader.Get(spawn.source) || !reader.Key(spawn.key) || !reader.Get(ai) || ai > 1)
            return false;
        spawn.ai = ai != 0;
        for (auto& x : spawn.offset_mm)
            if (!reader.Get(x))
                return false;
        if (!reader.Get(parent) || parent > 1 || (parent && !reader.Key(spawn.parent.emplace())))
            return false;
        boot.roster.push_back(spawn);
    }
    if (!reader.Get(boot.roster_digest) || !reader.bytes.empty() || EncodeBodyBoot(boot).empty())
        return false;
    out = std::move(boot);
    return true;
}

Bytes EncodeBodyTick(const BodyTickRecord& record) {
    if (!record.tick || !record.policy_epoch || !record.WithinLimits())
        return {};
    Bytes out;
    Put(out, kTickVersion);
    Put(out, record.tick);
    Put(out, record.policy_epoch);
    Put(out, static_cast<std::uint8_t>(record.sources.size()));
    std::uint32_t previous = 0;
    Bytes block;
    const auto append = [&] {
        Put(out, static_cast<std::uint16_t>(block.size()));
        out.insert(out.end(), block.begin(), block.end());
    };
    for (const auto& source : record.sources) {
        if (source.source <= previous || !ValidCommands(source, record.tick) ||
            std::ranges::count(record.sources, source.key, &BodySourceTick::key) != 1)
            return {};
        previous = source.source;
        Put(out, source.source);
        PutKey(out, source.key);
        Put(out, source.control_epoch);
        Put(out, source.gap_run);
        Put(out, source.ai_digest);
        Put(out, static_cast<std::uint8_t>(source.commands.size()));
        for (const auto& command : source.commands) {
            if (!body::EncodeIntent(command, block).ok())
                return {};
            append();
        }
        if (!body::EncodeReceipts(source.late_receipts, block).ok())
            return {};
        append();
    }
    return out;
}

bool DecodeBodyTick(std::span<const std::uint8_t> bytes, BodyTickRecord& out) {
    if (bytes.size() > kMaxBodyTickBytes)
        return false;
    Reader reader{bytes};
    BodyTickRecord result;
    std::uint8_t version = 0;
    std::uint8_t count = 0;
    if (!reader.Get(version) || version != kTickVersion || !reader.Get(result.tick) ||
        !reader.Get(result.policy_epoch) || !reader.Get(count) || count > kBodyReplayOwners)
        return false;
    for (std::uint8_t i = 0; i < count; ++i) {
        BodySourceTick source;
        std::uint8_t commands = 0;
        if (!reader.Get(source.source) || !reader.Key(source.key) ||
            !reader.Get(source.control_epoch) || !reader.Get(source.gap_run) ||
            !reader.Get(source.ai_digest) || !reader.Get(commands) ||
            commands > Net::kBodyEnvelopeCommands)
            return false;
        std::span<const std::uint8_t> block;
        for (std::uint8_t n = 0; n < commands; ++n) {
            if (!reader.Block(block, body::kMaxCommandBytes) ||
                !body::DecodeIntent(block, source.commands.emplace_back()).ok())
                return false;
        }
        if (!reader.Block(block, 3 + kMaxLateReceipts * body::kEncodedReceiptBytes) ||
            !body::DecodeReceipts(block, source.late_receipts).ok())
            return false;
        result.sources.push_back(std::move(source));
    }
    if (!reader.bytes.empty() || EncodeBodyTick(result).empty())
        return false;
    out = std::move(result);
    return true;
}

namespace {
// The generic module slice holds the current grant and a running fixture
// event digest. A transient guard tap must remain observable at a checkpoint
// even after the hold is released. It never includes packet metadata.
body::BodyState Initial(const BodyReplayBoot& boot, const BodySpawn& spawn) {
    body::BodyState state;
    state.key = spawn.key;
    state.session_epoch = boot.session_epoch;
    state.control_epoch = 1;
    state.stamina = 10000;
    auto& slice = state.modules.emplace_back();
    slice.module_id = 1;
    slice.version = 1;
    slice.bytes.assign(sizeof(spawn.source) + sizeof(boot.identity.policy_epoch) +
                           2 * sizeof(std::uint64_t),
                       std::uint8_t{0});
    std::size_t at = PutAt(slice.bytes, 0, spawn.source);
    at = PutAt(slice.bytes, at, boot.identity.policy_epoch);
    at = PutAt(slice.bytes, at, std::uint64_t{1}); // first tick covered by this control grant
    PutAt(slice.bytes, at, std::uint64_t{0});
    return state;
}

bool AdvanceGrant(body::BodyState& state, const BodySourceTick& input, std::uint32_t policy) {
    if (state.modules.size() != 1)
        return false;
    auto& bytes = state.modules.front().bytes;
    Reader reader{bytes};
    std::uint32_t previous = 0;
    std::uint32_t epoch = 0;
    std::uint64_t first_tick = 0;
    std::uint64_t events = 0;
    if (!reader.Get(previous) || !reader.Get(epoch) || !reader.Get(first_tick) ||
        !reader.Get(events) || !reader.bytes.empty() || policy < epoch || policy - epoch > 1)
        return false;
    if (input.control_epoch != state.control_epoch) {
        if (input.control_epoch <= state.control_epoch ||
            input.control_epoch - state.control_epoch != 1 || !state.ledger.queue.empty())
            return false;
        first_tick = state.tick + 1;
        state.control_epoch = input.control_epoch;
        state.ledger = {};
    } else if (previous != input.source) {
        return false;
    }
    bytes.clear();
    Put(bytes, input.source);
    Put(bytes, policy);
    Put(bytes, first_tick);
    std::vector<std::uint32_t> seen;
    for (const auto& command : input.commands) {
        if (command.tick < first_tick)
            return false;
        if (command.edges.empty())
            continue;
        // Record the discrete action at its actual application boundary.
        // A late packet's stale continuous values never drive the actor.
        auto action = command;
        // Mirror the ledger's idempotence. A retry can still carry fresh
        // axes, but its previously processed edge is not a new action.
        action.edges.clear();
        for (const auto& edge : command.edges) {
            if (body::HasTerminalResult(state.ledger, edge.sequence) ||
                std::ranges::find(state.ledger.queue,
                                  edge.sequence,
                                  [](const auto& queued) { return queued.edge.sequence; }) !=
                    state.ledger.queue.end() ||
                std::ranges::find(seen, edge.sequence) != seen.end())
                continue;
            seen.push_back(edge.sequence);
            action.edges.push_back(edge);
        }
        if (action.edges.empty())
            continue;
        action.axes = {};
        action.pace = action.effort = 0;
        action.look_yaw = action.look_pitch = 0;
        action.held = 0;
        Bytes event;
        if (!body::EncodeIntent(action, event).ok())
            return false;
        Put(event, state.tick + 1);
        Put(event, events);
        events = body::HashBytes(event);
    }
    Put(bytes, events);
    return true;
}

bool AdmitExternal(body::IntentLedger& ledger, BodySourceTick& input) {
    input.late_receipts.clear();
    for (const auto& command : input.commands) {
        if (command.tick == ledger.next_tick() &&
            command.command_sequence <= ledger.state().ledger.last_command_sequence)
            return false;
        const auto result = ledger.Admit(command);
        if (result.status != body::AdmitStatus::Accepted || result.resync_requested)
            return false;
        if (result.late) {
            if (result.receipts.empty())
                return false; // only a retransmission, no decision was consumed
            input.late_receipts.insert(
                input.late_receipts.end(), result.receipts.begin(), result.receipts.end());
        }
    }
    return true;
}

// Resolve is a read-only preview. StepBodies owns the one actual Commit.
// A late press may be admitted and start on this same tick. Preserve both
// its original deadline and its terminal decision at the applied tick.
body::ResolvedTick ResolveExternal(const body::IntentLedger& ledger, BodySourceTick& input) {
    auto resolved = ledger.Resolve([](const auto&) { return body::LegalityVerdict::Start(); });
    for (const auto& receipt : resolved.receipts) {
        if (body::IsTerminal(receipt.status) &&
            std::ranges::any_of(input.late_receipts, [&](const auto& admission) {
                return admission.sequence == receipt.sequence &&
                       admission.status == body::EdgeStatus::Pending;
            }))
            input.late_receipts.push_back(receipt);
    }
    return resolved;
}

} // namespace

bool BodyTickRecord::WithinLimits() const {
    if (sources.empty() || sources.size() > kBodyReplayOwners)
        return false;
    for (const auto& source : sources) {
        if (source.commands.size() > Net::kBodyEnvelopeCommands ||
            source.late_receipts.size() > kMaxLateReceipts)
            return false;
        for (const auto& command : source.commands)
            if (command.edges.size() > body::kMaxNewEdgesPerCommand)
                return false;
    }
    return true;
}

bool BodyTickRecord::MatchesRoster(const BodyReplayBoot& boot) const {
    if (sources.size() != boot.roster.size() || !WithinLimits())
        return false;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const auto& source = sources[i];
        const auto& member = boot.roster[i];
        const auto* target = Owner(boot, source.key);
        if (std::ranges::count(sources, source.key, &BodySourceTick::key) != 1 ||
            member.source != source.source || !target || target->ai != member.ai ||
            (member.ai && member.key != source.key))
            return false;
        for (const auto& command : source.commands)
            if (command.session_epoch != boot.session_epoch)
                return false;
    }
    return true;
}

bool BodyReplayWork::Begin(const BodyReplayBoot& boot, std::uint64_t next, std::size_t count) {
    tick = next;
    owner = {};
    profile = boot.identity.body_digest;
    sources = {.peak = sources.peak};
    return body::WorkBudget::take(sources,
                                  kBodyReplayOwners,
                                  static_cast<std::uint32_t>(std::min<std::size_t>(
                                      count, std::numeric_limits<std::uint32_t>::max())));
}

BodyTickCursor::BodyTickCursor(BodyReplayBoot boot)
    : boot_(std::move(boot)) {
    for (const auto& spawn : boot_.roster)
        states_.push_back(Initial(boot_, spawn));
}

bool BodyTickCursor::Accept(std::uint64_t tick,
                            std::span<const std::uint8_t> bytes,
                            std::string& error,
                            std::uint64_t elided) {
    BodyTickRecord record;
    const auto previous = last_ ? last_ : elided;
    if (!work_.Begin(boot_, tick, bytes.size() >= 14 ? bytes[13] : 0) || !tick ||
        tick != previous + 1 || !DecodeBodyTick(bytes, record) || tick != record.tick) {
        error = "body tick sequence or encoding";
        return false;
    }
    if (!record.MatchesRoster(boot_)) {
        error = "body source roster";
        return false;
    }
    auto next = states_;
    for (std::size_t i = 0; i < record.sources.size(); ++i) {
        auto& input = record.sources[i];
        work_.owner = input.key;
        const auto& spawn = boot_.roster[i];
        if (spawn.ai != (input.ai_digest != 0)) {
            error = "body AI digest";
            return false;
        }
        if (elided)
            continue;
        auto& state = *std::ranges::find(next, input.key, &body::BodyState::key);
        if (!AdvanceGrant(state, input, record.policy_epoch)) {
            error = "body control or policy epoch";
            return false;
        }
        if (spawn.ai) {
            state.tick = tick;
            continue;
        }
        body::IntentLedger ledger(state, Profile()->verbs);
        const auto decisions = std::move(input.late_receipts);
        error = "body late edge decision or command";
        if (!AdmitExternal(ledger, input))
            return false;
        auto resolved = ResolveExternal(ledger, input);
        if (input.late_receipts != decisions)
            return false;
        if (resolved.input.gap_run != input.gap_run || resolved.resync_requested) {
            error = "body resolved gap or overflow";
            return false;
        }
        state = std::move(resolved.next);
    }
    last_ = tick;
    states_ = std::move(next);
    error.clear();
    return true;
}

body::BodyEntry detail::SpawnBody(const BodyReplayBoot& boot,
                                  const BodySpawn& member,
                                  const std::array<std::int64_t, 3>& origin) {
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes.front() = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    auto state = Initial(boot, member);
    for (std::size_t i = 0; i < origin.size(); ++i)
        state.position_mm[i] = origin[i] + member.offset_mm[i];
    body::BodyEntry entry(state, shapes);
    entry.ledger = body::IntentLedger(state, Profile()->verbs);
    return entry;
}

bool detail::StageBodyInputs(const BodyReplayBoot& boot,
                             std::uint32_t seed,
                             body::BodyRegistry& staged,
                             BodyTickRecord& record,
                             BodyReplayWork& work,
                             std::string& error) {
    std::ranges::sort(record.sources, {}, &BodySourceTick::source);
    if (!record.MatchesRoster(boot)) {
        error = "body source roster";
        return false;
    }

    for (std::size_t i = 0; i < record.sources.size(); ++i) {
        auto& input = record.sources[i];
        work.owner = input.key;
        auto* entry = staged.Find(input.key);
        if (!entry || entry->ledger.next_tick() != record.tick)
            return false;
        auto state = entry->ledger.state();
        error = "body grant source " + std::to_string(input.source);
        if (!AdvanceGrant(state, input, record.policy_epoch))
            return false;
        entry->ledger = body::IntentLedger(state, Profile()->verbs);
        if (boot.roster[i].ai) {
            // Re-evaluate the server patrol from the boot seed and committed
            // state. Only exact whole m/s values cross the A4.3 wish boundary.
            luminumbra::ai::BodyWishSource ai(input.key);
            ai.profile = Profile();
            const auto phase = (record.tick / 15 + seed + input.key.id) % 2;
            Bytes bytes;
            if (!input.commands.empty() ||
                !luminumbra::ai::SubmitBodyWish(
                    ai, phase ? 1.0f : -1.0f, 0, false, nullptr, *entry) ||
                !body::EncodeIntent(ai.sealed, bytes).ok())
                return false;
            input.ai_digest = body::HashBytes(bytes);
        } else {
            if (input.ai_digest || !AdmitExternal(entry->ledger, input))
                return false;
            const auto resolved = ResolveExternal(entry->ledger, input);
            if (resolved.resync_requested)
                return false;
            input.gap_run = resolved.input.gap_run;
        }
    }
    error = "body source encoding";
    if (EncodeBodyTick(record).empty())
        return false;
    return true;
}
} // namespace Luminumbra::Replay
