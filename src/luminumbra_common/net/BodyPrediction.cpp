#include "net/BodyPrediction.h"

#include "body/BodyCodec.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace Luminumbra::Net {
namespace {
constexpr std::uint8_t kCorrectionVersion = 1;
constexpr std::uint8_t kPoseVersion = 1;
// IntentLedger checks the forward window and adds the verb window to receipt ticks.
constexpr auto kLastTick = std::numeric_limits<std::uint64_t>::max() - body::kMaxCommandLeadTicks;
constexpr auto kRenew = std::numeric_limits<std::uint32_t>::max();

template<typename T>
void Put(std::vector<std::uint8_t>& out, T value) {
    const auto word = static_cast<std::make_unsigned_t<T>>(value);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<std::uint8_t>(word >> (8 * i)));
}

template<typename T>
bool Get(std::span<const std::uint8_t>& bytes, T& out) {
    if (bytes.size() < sizeof(T))
        return false;
    std::uint64_t word = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        word |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    bytes = bytes.subspan(sizeof(T));
    out = static_cast<T>(word);
    return true;
}

bool ValidRevision(BodyProxyRevision revision) {
    return revision.terrain != 0 && revision.supports != 0 && revision.fields != 0;
}

bool ValidState(const body::BodyState& state) {
    if (state.tick > kLastTick || state.action_start_tick > state.tick ||
        state.ledger.last_command_sequence == kRenew || state.ledger.receipt_cursor == kRenew)
        return false;
    for (const auto p : state.position_mm) {
        if (p < -body::kSweepWorldRangeMm || p > body::kSweepWorldRangeMm)
            return false;
    }
    for (const auto seq : state.ledger.terminal_ahead) {
        if (seq == kRenew || seq - state.ledger.receipt_cursor > body::kEdgeSequenceWindow)
            return false;
    }
    std::set<std::uint32_t> seen;
    for (const auto& q : state.ledger.queue) {
        const auto* spec = body::FindVerbSpec(q.edge.verb_namespace, q.edge.verb);
        if (!spec || q.window_ticks != spec->window_ticks || q.receipt_tick > state.tick ||
            q.edge.direction != body::EdgeDirection::Down || q.edge.sequence == kRenew ||
            body::HasTerminalResult(state.ledger, q.edge.sequence) ||
            q.edge.sequence - state.ledger.receipt_cursor > body::kEdgeSequenceWindow ||
            !seen.insert(q.edge.sequence).second)
            return false;
    }
    return true;
}

bool ReadMember(std::span<const std::uint8_t>& bytes,
                body::BodyEntry& entry,
                std::uint64_t tick,
                const body::BodyProfile* profile) {
    std::uint16_t length = 0;
    if (!Get(bytes, length) || length > bytes.size() ||
        (profile && length > profile->limits.state_bytes))
        return false;
    const auto& expected = entry.ledger.state();
    body::BodyState state;
    if (!body::DecodeState(bytes.first(length), state).ok() || !ValidState(state) ||
        state.key != expected.key || state.tick != tick ||
        state.session_epoch != expected.session_epoch ||
        state.control_epoch != expected.control_epoch ||
        state.ledger.queue.size() > entry.ledger.verb_support().QueueLimit() ||
        (profile && state.modules.size() > profile->limits.modules))
        return false;
    bytes = bytes.subspan(length);
    std::uint8_t count = 0;
    constexpr std::size_t impulse_bytes = body::kEncodedKeyBytes + 3 * sizeof(std::int32_t);
    if (!Get(bytes, count) || count > body::kSweepPairBudget ||
        count > bytes.size() / impulse_bytes)
        return false;
    entry.pending.clear();
    for (std::size_t i = 0; i < count; ++i) {
        body::BodyImpulse impulse;
        impulse.tick = tick;
        std::uint8_t kind = 0;
        if (!Get(bytes, kind) || !Get(bytes, impulse.source.id) ||
            !Get(bytes, impulse.source.generation))
            return false;
        impulse.source.kind = static_cast<body::BodyKind>(kind);
        if (!impulse.valid_source())
            return false;
        for (auto& component : impulse.delta_mm_s) {
            if (!Get(bytes, component))
                return false;
        }
        entry.pending.push_back(impulse);
    }
    entry.ledger = body::IntentLedger(std::move(state), entry.ledger.verb_support());
    return true;
}

bool DecodeGroup(std::span<const std::uint8_t> bytes,
                 body::BodyRegistry& group,
                 std::uint64_t tick,
                 std::uint32_t epoch,
                 const body::BodyProfile* profile,
                 BodyProxyRevision& revision,
                 std::uint32_t& relocation) {
    std::uint8_t version = 0;
    std::uint32_t encoded_epoch = 0;
    std::uint8_t count = 0;
    if (bytes.size() > kMaxBodyOwnerStateBytes || !Get(bytes, version) ||
        version != kCorrectionVersion || !Get(bytes, encoded_epoch) || encoded_epoch != epoch ||
        !Get(bytes, revision.terrain) || !Get(bytes, revision.supports) ||
        !Get(bytes, revision.fields) || !ValidRevision(revision) || !Get(bytes, relocation) ||
        !Get(bytes, count) || count != group.size())
        return false;
    for (auto index : group.SortedIndices()) {
        if (!ReadMember(bytes, group.entries()[index], tick, profile))
            return false;
    }
    return bytes.empty();
}

// Only edges absent from the settled ledger may cross a gap. Preserve their
// original tick, order and window. Admit(late) ignores axes and look deltas.
void KeepUnresolved(body::BodyIntentV1& command,
                    const body::BodyState& settled,
                    const std::set<std::uint32_t>& terminal) {
    std::erase_if(command.edges, [&](const body::BodyEdge& edge) {
        const auto* spec = body::FindVerbSpec(edge.verb_namespace, edge.verb);
        return !spec || settled.tick - command.tick >= spec->window_ticks - 1u ||
               terminal.contains(edge.sequence) ||
               body::HasTerminalResult(settled.ledger, edge.sequence) ||
               std::any_of(settled.ledger.queue.begin(),
                           settled.ledger.queue.end(),
                           [&](const auto& q) { return q.edge.sequence == edge.sequence; });
    });
}

void Count(body::WorkCounter& counter, bool accepted, std::size_t depth) {
    ++counter.attempted;
    if (accepted) {
        ++counter.accepted;
        counter.peak = std::max(counter.peak, static_cast<std::uint32_t>(depth));
    } else {
        ++counter.rejected;
    }
}

// Only the local bootstrap boundary has no recorded proxy read point.
std::vector<std::uint8_t> EncodeGroup(const body::BodyRegistry& group,
                                      std::uint32_t profile_epoch,
                                      BodyProxyRevision revision,
                                      std::uint32_t relocation,
                                      const body::BodyProfile* profile) {
    if (group.empty() || group.size() > kMaxBodyPageRecords)
        return {};
    std::vector<std::uint8_t> bytes;
    Put(bytes, kCorrectionVersion);
    Put(bytes, profile_epoch);
    Put(bytes, revision.terrain);
    Put(bytes, revision.supports);
    Put(bytes, revision.fields);
    Put(bytes, relocation);
    Put(bytes, static_cast<std::uint8_t>(group.size()));
    const auto tick = group.entries().front().ledger.state().tick;
    for (auto index : group.SortedIndices()) {
        const auto& entry = group.entries()[index];
        const auto& state = entry.ledger.state();
        std::vector<std::uint8_t> record;
        if (state.tick != tick || entry.pending.size() > body::kSweepPairBudget ||
            !body::EncodeState(state, record).ok() || !ValidState(state) ||
            state.ledger.queue.size() > entry.ledger.verb_support().QueueLimit() ||
            (profile && (record.size() > profile->limits.state_bytes ||
                         state.modules.size() > profile->limits.modules)) ||
            bytes.size() + 3 + record.size() +
                    entry.pending.size() * (body::kEncodedKeyBytes + 12) >
                kMaxBodyOwnerStateBytes)
            return {};
        Put(bytes, static_cast<std::uint16_t>(record.size()));
        bytes.insert(bytes.end(), record.begin(), record.end());
        Put(bytes, static_cast<std::uint8_t>(entry.pending.size()));
        for (const auto& impulse : entry.pending) {
            if (impulse.tick != tick || !impulse.valid_source())
                return {};
            Put(bytes, static_cast<std::uint8_t>(impulse.source.kind));
            Put(bytes, impulse.source.id);
            Put(bytes, impulse.source.generation);
            for (auto v : impulse.delta_mm_s)
                Put(bytes, v);
        }
    }
    return bytes;
}

} // namespace

std::vector<std::uint8_t> EncodeBodyCorrection(const body::BodyRegistry& group,
                                               std::uint32_t profile_epoch,
                                               BodyProxyRevision revision,
                                               std::uint32_t relocation) {
    if (!ValidRevision(revision))
        return {};
    return EncodeGroup(group, profile_epoch, revision, relocation, nullptr);
}

body::SweepFault BodyPredictionProxy::Gather(const body::BodyState& state,
                                             body::CandidateSet& set,
                                             body::WorkBudget& budget) const {
    bool covered = state.support.kind == body::SupportKind::None;
    for (const auto& candidate : candidates) {
        covered |= body::TargetDigest(candidate.target) == state.support.support_id;
        const auto fault = body::AddCandidate(set, candidate, budget);
        if (fault != body::SweepFault::None)
            return fault;
    }
    return covered ? body::SweepFault::None : body::SweepFault::UnknownGeometry;
}

BodyPrediction::BodyPrediction(body::BodyRegistry initial,
                               body::BodyKey owner,
                               std::uint32_t profile_epoch,
                               BodyProxySource source,
                               std::shared_ptr<const body::BodyProfile> profile)
    : m_group(std::move(initial))
    , m_owner(owner)
    , m_profile_epoch(profile_epoch)
    , m_source(std::move(source))
    , m_profile(std::move(profile)) {
    if (!m_group.Find(m_owner) || !m_source || m_group.size() > kMaxBodyPageRecords)
        throw std::invalid_argument("invalid prediction roster");
    for (auto& member : m_group.entries()) {
        if (member.shapes.count == 0 || member.shapes.count > body::kSweepShapeBudget)
            throw std::invalid_argument("invalid prediction shapes");
        // Never bring transport buffers or a lifetime receipt log into the ring.
        // Only the owner uses the input profile. Linked participants already
        // have their own press limits, which must survive correction replay.
        auto support = member.ledger.verb_support();
        if (m_profile && member.ledger.state().key == m_owner) {
            support = m_profile->verbs;
            support.queued_edges = m_profile->limits.queued_edges;
        }
        member.ledger = body::IntentLedger(member.ledger.state(), support);
    }
    m_confirmed = this->owner().tick;
    m_last_command = this->owner().ledger.last_command_sequence;
    m_last_edge = this->owner().ledger.receipt_cursor;
    // Bootstrap is a settled local boundary. It has no read-point dependencies.
    m_oldest_pre = EncodeGroup(m_group, profile_epoch, {}, 0, m_profile.get());
    if (m_oldest_pre.empty())
        throw std::invalid_argument("invalid prediction baseline");
}

const body::BodyState& BodyPrediction::owner() const {
    return m_group.Find(m_owner)->ledger.state();
}

PredictionStatus BodyPrediction::Advance(body::BodyRegistry& world,
                                         Entry& entry,
                                         std::span<const body::BodyIntentV1> late,
                                         std::optional<std::uint32_t> replay_relocation) const {
    const auto proxy = m_source(entry.tick);
    if (!proxy || !ValidRevision(proxy->revision) ||
        (replay_relocation && proxy->revision != entry.revision) ||
        proxy->candidates.size() > body::kSweepCandidateBudget)
        return PredictionStatus::MissingProxy;
    entry.revision = proxy->revision;
    auto& ledger = world.Find(m_owner)->ledger;
    for (const auto& pending : late) {
        auto admission = ledger.Admit(pending);
        if (admission.status != body::AdmitStatus::Accepted || admission.resync_requested)
            return PredictionStatus::StepRefused;
    }
    body::BodyIntentV1 command;
    if (!body::DecodeIntent(entry.command, command).ok() ||
        ledger.Admit(command).status != body::AdmitStatus::Accepted)
        return PredictionStatus::StepRefused;
    body::StepHooks hooks;
    hooks.candidates = [&](const body::BodyKey&,
                           const body::BodyState& proposed,
                           body::CandidateSet& set,
                           body::WorkBudget& budget) {
        return proxy->Gather(proposed, set, budget);
    };
    const body::BodyStepResult result = body::StepBodies(world, entry.tick, hooks);
    if (result.status != body::StepStatus::Published || result.published.size() != world.size() ||
        ledger.resync_requested())
        return result.fault == body::SweepFault::UnknownGeometry ? PredictionStatus::MissingProxy
                                                                 : PredictionStatus::StepRefused;
    // A body held back because the proxy lacks its geometry did not move: the
    // host, which has the geometry, moved it. That is missing data here, not a
    // prediction. Every other isolation (a budget, an overflow) is decided by
    // the same inputs on the host, so it is predicted exactly as the host ends it.
    if (std::ranges::any_of(result.outcomes, [](const body::BodyOutcome& outcome) {
            return outcome.fault == body::SweepFault::UnknownGeometry;
        }))
        return PredictionStatus::MissingProxy;
    entry.events.clear();
    for (const auto& receipt : ledger.history()) {
        if (receipt.status == body::EdgeStatus::Started)
            entry.events.push_back(
                {m_owner, command.session_epoch, command.control_epoch, receipt.sequence});
    }
    // Receipt history is diagnostic and append-only in IntentLedger. Retain
    // just this tick's event identities and the canonical cursor instead.
    for (auto& member : world.entries()) {
        const auto& state = member.ledger.state();
        member.ledger = body::IntentLedger(state, member.ledger.verb_support());
    }
    entry.post = EncodeGroup(world,
                             m_profile_epoch,
                             entry.revision,
                             replay_relocation.value_or(m_relocation),
                             m_profile.get());
    if (entry.post.empty())
        return PredictionStatus::StepRefused;
    return PredictionStatus::Predicted;
}

PredictionStatus BodyPrediction::RecordInput(const body::BodyIntentV1& command) {
    m_events.clear();
    const auto refused = [&](PredictionStatus status) {
        Count(m_counts.history, false, 0);
        return status;
    };
    Entry entry;
    entry.tick = command.tick;
    if (command.key != m_owner || command.session_epoch != owner().session_epoch ||
        command.control_epoch != owner().control_epoch ||
        (!m_suspended && command.tick != owner().tick + 1) || command.tick == 0 ||
        command.tick > kLastTick || command.command_sequence <= m_last_command ||
        command.command_sequence == kRenew || !body::EncodeIntent(command, entry.command).ok() ||
        (m_profile && (entry.command.size() > m_profile->limits.command_bytes ||
                       command.edges.size() > m_profile->limits.edges_per_command)))
        return refused(PredictionStatus::Invalid);
    auto sequence = m_last_edge;
    for (const auto& edge : command.edges) {
        if (edge.sequence <= sequence || edge.sequence == kRenew)
            return refused(PredictionStatus::Invalid);
        sequence = edge.sequence;
    }
    if (m_suspended) {
        if (!m_history.empty() && entry.tick <= m_history.back().tick)
            return refused(PredictionStatus::Invalid);
        // Capture continues during a refresh. A missing pin here requires a
        // replacement at or beyond this tick, even if the view appears later.
        if (const auto proxy = m_source(entry.tick);
            proxy && proxy->candidates.size() <= body::kSweepCandidateBudget)
            entry.revision = proxy->revision;
        if (m_history.size() == kBodyHistoryTicks)
            m_history.pop_front();
        m_history.push_back(std::move(entry));
        m_last_command = command.command_sequence;
        m_last_edge = sequence;
        return refused(PredictionStatus::Suspended);
    }
    auto scratch = m_group;
    const auto status =
        Advance(scratch,
                entry,
                m_history.empty() ? std::span(m_late) : std::span<body::BodyIntentV1>{},
                std::nullopt);
    if (status != PredictionStatus::Predicted) {
        Suspend(status);
        return refused(status);
    }
    m_last_command = command.command_sequence;
    m_last_edge = sequence;
    m_group = std::move(scratch);
    if (m_history.size() == kBodyHistoryTicks) {
        m_oldest_pre = std::move(m_history.front().post);
        m_history.pop_front();
    }
    // An edge first presented before a correction may start again on a
    // later live tick after a gap. Suppress it even outside the replay loop.
    for (const auto& event : entry.events) {
        if (!m_terminal.contains(event.sequence) && m_presented.insert(event.sequence).second)
            m_events.push_back(event);
        if (m_presented.size() > body::kEdgeSequenceWindow)
            m_presented.erase(m_presented.begin());
    }
    m_history.push_back(std::move(entry));
    Count(m_counts.history, true, m_history.size());
    return status;
}

void BodyPrediction::NoteResults(std::span<const body::EdgeReceipt> receipts) {
    for (const auto& receipt : receipts) {
        if (body::IsTerminal(receipt.status) && receipt.sequence > 0 &&
            receipt.sequence <= m_last_edge)
            m_terminal.insert(receipt.sequence);
        if (m_terminal.size() > body::kEdgeSequenceWindow)
            m_terminal.erase(m_terminal.begin());
    }
    // Results can arrive between a frontier correction and the next input.
    for (auto& pending : m_late)
        std::erase_if(pending.edges,
                      [&](const auto& e) { return m_terminal.contains(e.sequence); });
    std::erase_if(m_late, [](const auto& cmd) { return cmd.edges.empty(); });
}

void BodyPrediction::Suspend(PredictionStatus reason) {
    if (!m_suspended) {
        ++m_counts.resets;
        m_history.clear();
    }
    m_suspended = true;
    m_oldest_pre.clear();
    m_late.clear();
    m_events.clear();
    m_last.status = reason;
}

bool BodyPrediction::BeginSession(std::uint32_t session_epoch) {
    if (session_epoch <= owner().session_epoch)
        return false;
    Suspend(PredictionStatus::Discontinuity);
    // An earlier suspension kept its inputs for replay. They belong to the old epoch.
    m_history.clear();
    m_terminal.clear();
    m_presented.clear();
    auto& ledger = m_group.Find(m_owner)->ledger;
    auto state = ledger.state();
    state.session_epoch = session_epoch;
    ledger = body::IntentLedger(std::move(state), ledger.verb_support());
    return true;
}

BodyCorrectionResult BodyPrediction::Reconcile(std::uint64_t server_tick,
                                               std::span<const std::uint8_t> canonical,
                                               bool full) {
    m_events.clear();
    auto result = Restore(server_tick, canonical, full);
    if (result.status != PredictionStatus::Matched && result.status != PredictionStatus::Replayed &&
        result.status != PredictionStatus::Baseline && result.status != PredictionStatus::Stale)
        Suspend(result.status);
    m_last = result;
    return result;
}

BodyCorrectionResult
BodyPrediction::Restore(std::uint64_t tick, std::span<const std::uint8_t> bytes, bool full) {
    BodyCorrectionResult result;
    result.tick = tick;
    auto finish = [&](PredictionStatus status) {
        result.status = status;
        return result;
    };
    if (tick < m_confirmed || (tick == m_confirmed && !m_suspended))
        return finish(PredictionStatus::Stale);
    if (m_suspended && !full)
        return finish(PredictionStatus::Suspended);
    auto scratch = m_group;
    BodyProxyRevision revision;
    std::uint32_t relocation = 0;
    if (!DecodeGroup(bytes, scratch, tick, m_profile_epoch, m_profile.get(), revision, relocation))
        return finish(PredictionStatus::Invalid);
    if (relocation < m_relocation)
        return finish(PredictionStatus::Invalid);
    if (relocation != m_relocation && !m_suspended)
        return finish(PredictionStatus::Discontinuity);
    const auto& settled = scratch.Find(m_owner)->ledger.state();
    // Both a fresh full and an ordinary correction must reach the frontier
    // using every intervening read point before publishing any part of it.
    const auto replay = [&](auto next, std::span<const body::BodyIntentV1> late) {
        for (auto it = next; it != m_history.end(); ++it) {
            if (it->tick != scratch.Find(m_owner)->ledger.next_tick())
                return PredictionStatus::MissingHistory;
            const auto status = Advance(scratch, *it, late, relocation);
            Count(m_counts.replay, status == PredictionStatus::Predicted, result.replayed + 1);
            if (status != PredictionStatus::Predicted)
                return status;
            ++result.replayed;
            late = {};
        }
        return PredictionStatus::Predicted;
    };
    if (m_suspended) {
        const auto proxy = m_source(tick);
        if (!proxy || proxy->revision != revision ||
            proxy->candidates.size() > body::kSweepCandidateBudget)
            return finish(PredictionStatus::MissingProxy);
        for (const auto& member : scratch.entries()) {
            const auto& support = member.ledger.state().support;
            if (support.kind != body::SupportKind::None &&
                std::ranges::none_of(proxy->candidates, [&](const auto& candidate) {
                    return body::TargetDigest(candidate.target) == support.support_id;
                }))
                return finish(PredictionStatus::MissingProxy);
        }
        const auto next = std::find_if(
            m_history.begin(), m_history.end(), [tick](const Entry& e) { return e.tick > tick; });
        const auto status = replay(next, {});
        if (status != PredictionStatus::Predicted)
            return finish(status);
        m_history.erase(m_history.begin(), next);
        m_relocation = relocation;
        m_confirmed = tick;
        m_last_command = std::max(m_last_command, settled.ledger.last_command_sequence);
        m_last_edge = std::max(m_last_edge, settled.ledger.receipt_cursor);
        m_oldest_pre.assign(bytes.begin(), bytes.end());
        m_group = std::move(scratch);
        m_suspended = false;
        return finish(PredictionStatus::Baseline);
    }

    const auto found = std::find_if(m_history.begin(), m_history.end(), [tick](const Entry& entry) {
        return entry.tick == tick;
    });
    if (found == m_history.end())
        return finish(PredictionStatus::MissingHistory);
    auto predicted = m_group;
    BodyProxyRevision saved;
    std::uint32_t serial = 0;
    if (!DecodeGroup(found->post, predicted, tick, m_profile_epoch, m_profile.get(), saved, serial))
        return finish(PredictionStatus::MissingHistory);
    const auto& before = predicted.Find(m_owner)->ledger.state();
    for (std::size_t i = 0; i < result.error_mm.size(); ++i)
        result.error_mm[i] = before.position_mm[i] - settled.position_mm[i];
    m_counts.recent_error_mm[m_counts.comparisons % kPredictionErrorRing] = result.error_mm;
    ++m_counts.comparisons;
    if (revision != saved || serial != relocation)
        return finish(PredictionStatus::MissingProxy);

    std::vector<body::BodyIntentV1> late;
    const auto limit = scratch.Find(m_owner)->ledger.verb_support().QueueLimit();
    std::size_t presses = 0;
    const auto collect = [&](body::BodyIntentV1 command) {
        KeepUnresolved(command, settled, m_terminal);
        if (!command.edges.empty()) {
            result.reinserted += command.edges.size();
            presses +=
                static_cast<std::size_t>(std::ranges::count_if(command.edges, body::UsesQueueSlot));
            if (presses <= limit && result.reinserted <= body::kMaxQueuedEdges)
                late.push_back(std::move(command));
        }
    };
    for (const auto& previous : m_late)
        collect(previous);
    const auto next = std::next(found);
    for (auto it = m_history.begin(); it != next; ++it) {
        body::BodyIntentV1 command;
        if (!body::DecodeIntent(it->command, command).ok())
            return finish(PredictionStatus::MissingHistory);
        collect(std::move(command));
    }
    if (presses > limit || result.reinserted > body::kMaxQueuedEdges)
        return finish(PredictionStatus::StepRefused);
    const bool match = std::ranges::equal(bytes, found->post);
    if (!match) {
        const auto status = replay(next, late);
        if (status != PredictionStatus::Predicted)
            return finish(status);
        m_group = std::move(scratch);
    }
    m_late = std::move(late);
    m_confirmed = tick;
    m_oldest_pre.assign(bytes.begin(), bytes.end());
    m_history.erase(m_history.begin(), next);
    return finish(match ? PredictionStatus::Matched : PredictionStatus::Replayed);
}

PredictionCounts BodyPrediction::counts() const {
    auto totals = m_counts;
    totals.oldest_pre_bytes = m_oldest_pre.size();
    for (const auto& entry : m_history) {
        totals.state_bytes += entry.post.size();
        totals.input_bytes += entry.command.size();
        totals.proxy_bytes += sizeof(entry.revision);
        totals.event_bytes += entry.events.size() * sizeof(BodyEventId);
    }
    for (const auto& pending : m_late)
        totals.input_bytes += body::EncodedIntentSize(pending);
    return totals;
}

namespace {
bool ValidPose(const BodyRemotePose& p) {
    return p.yaw >= 0 && p.yaw < body::kYawUnitsPerTurn && p.pitch >= -body::kPitchMax &&
           p.pitch <= body::kPitchMax && p.lean >= -body::kAxisMax &&
           p.posture <= body::kPostureMax && p.medium <= body::kMediumMax &&
           p.gait <= body::kGaitMax;
}

bool ReadPose(const BodyRecord& record, BodyRemotePose& p) {
    std::span<const std::uint8_t> bytes(record.payload);
    p.net_id = record.net_id;
    p.generation = record.generation;
    p.parent_net_id = record.parent_net_id;
    p.position_mm = {record.px_mm, record.py_mm, record.pz_mm};
    std::uint8_t version = 0;
    std::uint8_t alive = 0;
    if (!Get(bytes, version) || version != kPoseVersion || !Get(bytes, p.session_epoch) ||
        !Get(bytes, p.control_epoch) || !Get(bytes, p.profile_epoch) || !Get(bytes, p.relocation) ||
        !Get(bytes, p.seat) || !Get(bytes, alive) || alive > 1)
        return false;
    p.alive = alive != 0;
    for (auto& component : p.velocity_mm_s) {
        if (!Get(bytes, component))
            return false;
    }
    return Get(bytes, p.yaw) && Get(bytes, p.pitch) && Get(bytes, p.lean) &&
           Get(bytes, p.posture) && Get(bytes, p.medium) && Get(bytes, p.gait) &&
           Get(bytes, p.gait_phase) && Get(bytes, p.gait_rate) && Get(bytes, p.item) &&
           Get(bytes, p.reaction) && Get(bytes, p.action_id) && Get(bytes, p.action_start_tick) &&
           bytes.empty() && ValidPose(p);
}

const BodyRemotePose* FindPose(const std::vector<BodyRemotePose>& poses, std::uint32_t id) {
    const auto it = std::ranges::lower_bound(poses, id, {}, &BodyRemotePose::net_id);
    return it != poses.end() && it->net_id == id ? &*it : nullptr;
}

bool Retired(const BodyRemotePose& old, const BodyRemotePose& next) {
    if (old.generation != next.generation)
        return next.generation < old.generation;
    if (old.session_epoch != next.session_epoch)
        return next.session_epoch < old.session_epoch;
    return next.control_epoch < old.control_epoch || next.profile_epoch < old.profile_epoch ||
           next.relocation < old.relocation;
}

// An ancestor's relocation also invalidates the rider's old trajectory.
// BodyRecordSetValid has already rejected missing parents and cycles.
bool Continuous(const std::vector<BodyRemotePose>& before,
                const std::vector<BodyRemotePose>& after,
                std::uint32_t id) {
    while (id != 0) {
        const auto* a = FindPose(before, id);
        const auto* b = FindPose(after, id);
        if (!a || !b || a->generation != b->generation || a->session_epoch != b->session_epoch ||
            a->control_epoch != b->control_epoch || a->profile_epoch != b->profile_epoch ||
            a->relocation != b->relocation || a->alive != b->alive || a->seat != b->seat ||
            a->parent_net_id != b->parent_net_id)
            return false;
        id = a->parent_net_id;
    }
    return true;
}

BodyRemotePose BlendPose(const BodyRemotePose& a,
                         const BodyRemotePose& b,
                         std::uint64_t duration,
                         std::uint32_t fraction) {
    BodyRemotePose out = a; // every discrete field stays stamped at the left boundary
    const auto blend = [fraction](std::int32_t lo, std::int32_t hi) {
        return static_cast<std::int32_t>(
            lo + body::AtFraction(static_cast<std::int64_t>(hi) - lo, fraction));
    };
    for (std::size_t i = 0; i < 3; ++i) {
        out.position_mm[i] = blend(a.position_mm[i], b.position_mm[i]);
        out.velocity_mm_s[i] = blend(a.velocity_mm_s[i], b.velocity_mm_s[i]);
    }
    out.pitch = blend(a.pitch, b.pitch);
    out.lean = static_cast<std::int16_t>(blend(a.lean, b.lean));
    constexpr auto turn = body::kYawUnitsPerTurn;
    auto yaw = (b.yaw - a.yaw + turn) % turn;
    if (yaw > turn / 2)
        yaw -= turn;
    out.yaw = (a.yaw + blend(0, yaw) + turn) % turn;
    // Forward phase, including complete cycles lost between samples. Choose
    // the nonnegative number of turns nearest the rate at the left stamp.
    if (a.gait == b.gait) {
        constexpr std::uint64_t cycle = 65536;
        std::uint64_t advance = static_cast<std::uint16_t>(b.gait_phase - a.gait_phase);
        const auto estimate = duration * a.gait_rate;
        if (estimate > advance)
            advance += ((estimate - advance + cycle / 2) / cycle) * cycle;
        const auto partial =
            (advance / cycle) * fraction + ((advance % cycle) * fraction + cycle / 2) / cycle;
        out.gait_phase = static_cast<std::uint16_t>(a.gait_phase + partial);
    }
    return out;
}
} // namespace

bool MatchesBodyControl(const BodyRecord& record, const body::BodyState& owner) {
    BodyRemotePose pose;
    return ReadPose(record, pose) && pose.session_epoch == owner.session_epoch &&
           pose.control_epoch == owner.control_epoch;
}

std::vector<std::uint8_t> EncodeBodyPose(const BodyRemotePose& p) {
    if (!ValidPose(p))
        return {};
    std::vector<std::uint8_t> out;
    Put(out, kPoseVersion);
    Put(out, p.session_epoch);
    Put(out, p.control_epoch);
    Put(out, p.profile_epoch);
    Put(out, p.relocation);
    Put(out, p.seat);
    Put(out, static_cast<std::uint8_t>(p.alive));
    for (auto component : p.velocity_mm_s)
        Put(out, component);
    Put(out, p.yaw);
    Put(out, p.pitch);
    Put(out, p.lean);
    Put(out, p.posture);
    Put(out, p.medium);
    Put(out, p.gait);
    Put(out, p.gait_phase);
    Put(out, p.gait_rate);
    Put(out, p.item);
    Put(out, p.reaction);
    Put(out, p.action_id);
    Put(out, p.action_start_tick);
    return out;
}

bool BodySnapshotInterpolator::Push(std::uint64_t tick,
                                    std::uint32_t interest_epoch,
                                    const std::vector<BodyRecord>& records) {
    const auto refuse = [&]() {
        Count(m_counts, false, 0);
        return false;
    };
    if (interest_epoch == 0 || interest_epoch < m_interest ||
        (interest_epoch == m_interest && tick <= newest_tick()) || !BodyRecordSetValid(records))
        return refuse();
    Frame frame{tick, {}};
    for (const auto& record : records) {
        BodyRemotePose pose;
        if (record.generation == 0 || !ReadPose(record, pose) || pose.action_start_tick > tick)
            return refuse();
        if (interest_epoch == m_interest) {
            const auto* old = FindPose(m_frames.back().poses, pose.net_id);
            if (old && Retired(*old, pose))
                return refuse();
        }
        frame.poses.push_back(pose);
    }
    // Extremely distant stamps form a discontinuity. This also bounds every
    // interpolation interval before converting relative ticks to Q16.
    if (interest_epoch != m_interest || tick - newest_tick() > kRenew)
        m_frames.clear();
    m_interest = interest_epoch;
    if (m_frames.size() == kBodyRemoteSamples)
        m_frames.pop_front();
    m_frames.push_back(std::move(frame));
    Count(m_counts, true, m_frames.size());
    return true;
}

std::uint64_t BodySnapshotInterpolator::newest_tick() const {
    return m_frames.empty() ? 0 : m_frames.back().tick;
}

std::vector<BodyRemotePose> BodySnapshotInterpolator::Sample() const {
    return SampleAt(newest_tick() - std::min(newest_tick(), kBodyRenderDelay));
}

std::vector<BodyRemotePose> BodySnapshotInterpolator::SampleAt(std::uint64_t tick,
                                                               std::uint16_t fraction) const {
    if (m_frames.empty())
        return {};
    std::vector<BodyRemotePose> out;
    for (const auto& newest : m_frames.back().poses) {
        // Walk only the latest uninterrupted life of this id. An old render
        // cursor clamps to the first new pose immediately on a discontinuity.
        std::size_t i = m_frames.size() - 1;
        while (i > 0 && tick < m_frames[i].tick &&
               Continuous(m_frames[i - 1].poses, m_frames[i].poses, newest.net_id))
            --i;
        const auto& left = m_frames[i];
        const auto& a = *FindPose(left.poses, newest.net_id);
        if (tick < left.tick || i + 1 == m_frames.size() || (tick == left.tick && fraction == 0)) {
            out.push_back(a);
            continue;
        }
        const auto& right = m_frames[i + 1];
        const auto duration = right.tick - left.tick;
        const auto elapsed = (tick - left.tick) * body::kToiOne + fraction;
        const auto part = static_cast<std::uint32_t>((elapsed + duration / 2) / duration);
        out.push_back(BlendPose(a, *FindPose(right.poses, newest.net_id), duration, part));
    }
    return out;
}

} // namespace Luminumbra::Net
