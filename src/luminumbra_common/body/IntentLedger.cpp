#include "body/IntentLedger.h"

#include "body/BodyCodec.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

namespace luminumbra::body {

namespace {

constexpr std::uint64_t HoldBit(const BodyEdge& edge) noexcept {
    const int index = VerbIndex(edge.verb_namespace, edge.verb);
    return index < 0 ? 0 : (1ull << index);
}

bool SameVerb(const BodyEdge& a, const BodyEdge& b) noexcept {
    return a.verb_namespace == b.verb_namespace && a.verb == b.verb && a.module == b.module;
}

bool QueueLess(const QueuedEdge& a, const QueuedEdge& b) noexcept {
    return std::pair{a.receipt_tick, a.edge.sequence} < std::pair{b.receipt_tick, b.edge.sequence};
}

const QueuedEdge* FindQueued(const std::vector<QueuedEdge>& queue, std::uint32_t sequence) {
    for (const QueuedEdge& q : queue) {
        if (q.edge.sequence == sequence) {
            return &q;
        }
    }
    return nullptr;
}

// Records a terminal result and advances the contiguous receipt cursor.
void MarkTerminal(LedgerCursor& cursor, std::uint32_t sequence) {
    if (sequence <= cursor.receipt_cursor) {
        return;
    }
    if (sequence != cursor.receipt_cursor + 1) {
        const auto at =
            std::lower_bound(cursor.terminal_ahead.begin(), cursor.terminal_ahead.end(), sequence);
        if (at == cursor.terminal_ahead.end() || *at != sequence) {
            cursor.terminal_ahead.insert(at, sequence);
        }
        return;
    }
    cursor.receipt_cursor = sequence;
    while (!cursor.terminal_ahead.empty() &&
           cursor.terminal_ahead.front() == cursor.receipt_cursor + 1) {
        cursor.receipt_cursor = cursor.terminal_ahead.front();
        cursor.terminal_ahead.erase(cursor.terminal_ahead.begin());
    }
}

// A scratch copy of the ledger while one tick (or one late replay) is computed.
struct Work {
    BodyState s;
    std::uint64_t tick = 0; // the tick being resolved; receipts carry it
    std::vector<EdgeReceipt> receipts;
    std::vector<QueuedEdge> started;
    std::vector<BodyEdge> released;
    std::optional<SequenceRange> overflow;
    bool resync = false;

    void Terminal(std::uint32_t sequence,
                  EdgeStatus status,
                  EdgeReason reason,
                  std::uint8_t host_code = 0,
                  std::uint64_t deadline = 0) {
        receipts.push_back({sequence, status, reason, host_code, tick, deadline});
        MarkTerminal(s.ledger, sequence);
    }
};

void ProcessEdge(Work& w,
                 const BodyEdge& edge,
                 std::uint64_t receipt_tick,
                 const VerbSupport& support,
                 const EdgeCheck& valid = {}) {
    LedgerCursor& ledger = w.s.ledger;
    if (HasTerminalResult(ledger, edge.sequence) || FindQueued(ledger.queue, edge.sequence)) {
        return; // duplicate: idempotent
    }
    if (!ValidateEdge(edge).ok()) {
        w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::InvalidPayload);
        return;
    }
    if (!support.Supports(edge)) {
        w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::UnsupportedVerb);
        return;
    }
    // Late edges go straight to the queue. A stale target must not consume
    // the last slot ahead of a valid press in the same command.
    if (valid && !valid(edge)) {
        w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::HostRefused);
        return;
    }
    const VerbSpec* spec = FindVerbSpec(edge.verb_namespace, edge.verb);

    if (edge.direction == EdgeDirection::Up) {
        // A release pairs with the latest pending press of the same verb, else
        // with an active hold.
        for (std::size_t i = ledger.queue.size(); i-- > 0;) {
            QueuedEdge& q = ledger.queue[i];
            if (q.edge.sequence >= edge.sequence || !SameVerb(q.edge, edge)) {
                continue;
            }
            if (q.receipt_tick == receipt_tick) {
                q.tap = true; // pressed and released inside one tick: still a tap
            } else {
                const std::uint32_t pressed = q.edge.sequence;
                ledger.queue.erase(ledger.queue.begin() + static_cast<std::ptrdiff_t>(i));
                w.Terminal(pressed, EdgeStatus::Cancelled, EdgeReason::ReleasedBeforeStart);
            }
            w.Terminal(edge.sequence, EdgeStatus::Started, EdgeReason::None);
            return;
        }
        const std::uint64_t bit = HoldBit(edge);
        if (edge.verb_namespace == verbs::kModule) {
            w.released.push_back(edge);
            w.Terminal(edge.sequence, EdgeStatus::Started, EdgeReason::None);
        } else if ((ledger.carry.active_holds & bit) != 0) {
            ledger.carry.active_holds &= ~bit;
            w.released.push_back(edge);
            w.Terminal(edge.sequence, EdgeStatus::Started, EdgeReason::None);
        } else {
            w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::UnmatchedRelease);
        }
        return;
    }

    if (spec->channel == VerbChannel::Control) {
        // An explicit cancel consumes only the pending press it addresses.
        const std::uint32_t target = *edge.addressed;
        const QueuedEdge* hit = FindQueued(ledger.queue, target);
        if (hit == nullptr) {
            w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::NoCancelTarget);
            return;
        }
        std::erase_if(ledger.queue,
                      [target](const QueuedEdge& q) { return q.edge.sequence == target; });
        w.Terminal(target, EdgeStatus::Cancelled, EdgeReason::ExplicitCancel);
        w.Terminal(edge.sequence, EdgeStatus::Started, EdgeReason::None);
        return;
    }

    QueuedEdge queued;
    queued.edge = edge;
    queued.receipt_tick = receipt_tick;
    queued.window_ticks = spec->window_ticks;
    const std::uint64_t deadline = queued.deadline();
    if (deadline < w.tick) {
        w.Terminal(edge.sequence, EdgeStatus::Expired, EdgeReason::None, 0, deadline);
        return;
    }
    if (ledger.queue.size() >= support.QueueLimit()) {
        // Never evict an accepted edge: refuse the newcomer and say which range.
        w.Terminal(edge.sequence, EdgeStatus::Refused, EdgeReason::Overflow, 0, deadline);
        if (w.overflow) {
            w.overflow->first = std::min(w.overflow->first, edge.sequence);
            w.overflow->last = std::max(w.overflow->last, edge.sequence);
        } else {
            w.overflow = SequenceRange{edge.sequence, edge.sequence};
        }
        w.resync = true;
        return;
    }
    ledger.queue.insert(
        std::lower_bound(ledger.queue.begin(), ledger.queue.end(), queued, QueueLess), queued);
    w.receipts.push_back(
        {edge.sequence, EdgeStatus::Pending, EdgeReason::None, 0, receipt_tick, deadline});
}

} // namespace

bool VerbSupport::Supports(const BodyEdge& edge) const noexcept {
    if (edge.verb_namespace == verbs::kModule) {
        return modules;
    }
    const int index = VerbIndex(edge.verb_namespace, edge.verb);
    return index >= 0 && ((core_handling_mask >> index) & 1ull) != 0;
}

LedgerCursor IntentLedger::DiscardInput() const {
    auto cursor = state_.ledger;
    for (const auto& queued : cursor.queue)
        MarkTerminal(cursor, queued.edge.sequence);
    for (const auto& [tick, command] : commands_) {
        cursor.last_command_sequence =
            std::max(cursor.last_command_sequence, command.command_sequence);
        for (const auto& edge : command.edges)
            MarkTerminal(cursor, edge.sequence);
    }
    cursor.queue.clear();
    cursor.carry = {};
    return cursor;
}

bool HasTerminalResult(const LedgerCursor& cursor, std::uint32_t sequence) noexcept {
    return sequence <= cursor.receipt_cursor ||
           std::binary_search(cursor.terminal_ahead.begin(), cursor.terminal_ahead.end(), sequence);
}

// ---- IntentCapture ----------------------------------------------------------

IntentCapture::IntentCapture(BodyKey key,
                             std::uint32_t session_epoch,
                             std::uint32_t control_epoch,
                             VerbSupport support,
                             std::uint32_t first_edge_sequence,
                             std::uint32_t first_command_sequence)
    : key_(key)
    , session_epoch_(session_epoch)
    , control_epoch_(control_epoch)
    , support_(support)
    , next_edge_sequence_(first_edge_sequence)
    , next_command_sequence_(first_command_sequence) {}

CaptureResult IntentCapture::Capture(const PollInput& poll) {
    CaptureResult result;
    for (std::size_t i = 0; i < kAxisCount; ++i) {
        axes_[i] = std::max<std::int16_t>(poll.axes[i], -kAxisMax);
    }
    pace_ = poll.pace;
    effort_ = poll.effort;
    held_ = poll.held;
    look_yaw_ += poll.look_yaw;
    look_pitch_ += poll.look_pitch;

    auto presses = static_cast<std::size_t>(
        std::ranges::count_if(live_, [](const auto& pending) { return pending.second; }));
    for (std::size_t i = 0; i < poll.edges.size(); ++i) {
        BodyEdge edge = poll.edges[i];
        auto refuse = [&](EdgeReason reason) {
            result.refused.push_back({i, reason});
        };
        if (next_edge_sequence_ == std::numeric_limits<std::uint32_t>::max()) {
            refuse(EdgeReason::SequenceWindow); // renew the control epoch first
            continue;
        }
        edge.sequence = next_edge_sequence_;
        if (!ValidateEdge(edge).ok()) {
            refuse(EdgeReason::InvalidPayload);
            continue;
        }
        if (!support_.Supports(edge)) {
            refuse(EdgeReason::UnsupportedVerb);
            continue;
        }
        const bool press = UsesQueueSlot(edge);
        if (live_.size() >= kMaxQueuedEdges || (press && presses >= support_.QueueLimit())) {
            refuse(EdgeReason::Overflow); // no sequence consumed
            continue;
        }
        ++next_edge_sequence_;
        live_.emplace(edge.sequence, press);
        if (press)
            ++presses;
        waiting_.push_back(edge);
        ++result.accepted;
    }
    return result;
}

SealResult IntentCapture::Seal(std::uint64_t first_tick, std::uint32_t count) {
    SealResult result;
    for (std::uint32_t k = 0; k < count; ++k) {
        const std::uint64_t tick = first_tick + k;
        if (const auto it = sealed_.find(tick); it != sealed_.end()) {
            result.commands.push_back(it->second); // retry: identical bytes
            continue;
        }
        if (next_command_sequence_ == std::numeric_limits<std::uint32_t>::max()) {
            result.status = SealStatus::RenewEpoch;
            return result;
        }
        BodyIntentV1 command;
        command.session_epoch = session_epoch_;
        command.key = key_;
        command.control_epoch = control_epoch_;
        command.tick = tick;
        command.command_sequence = next_command_sequence_++;
        command.axes = axes_;
        command.pace = pace_;
        command.effort = effort_;
        command.held = held_;
        command.look_yaw = ClampLookDelta(look_yaw_);
        command.look_pitch = ClampLookDelta(look_pitch_);
        look_yaw_ -= command.look_yaw;
        look_pitch_ -= command.look_pitch;
        while (!waiting_.empty() && command.edges.size() < kMaxNewEdgesPerCommand) {
            command.edges.push_back(waiting_.front());
            if (EncodedIntentSize(command) > kMaxCommandBytes) {
                command.edges.pop_back();
                break;
            }
            waiting_.erase(waiting_.begin());
        }
        sealed_.emplace(tick, command);
        result.commands.push_back(std::move(command));
    }
    return result;
}

void IntentCapture::NoteReceipts(std::span<const EdgeReceipt> receipts) {
    for (const EdgeReceipt& receipt : receipts) {
        if (IsTerminal(receipt.status)) {
            live_.erase(receipt.sequence);
        }
    }
}

void IntentCapture::Prune(std::uint64_t committed_tick) {
    sealed_.erase(sealed_.begin(), sealed_.upper_bound(committed_tick));
}

// ---- IntentLedger -----------------------------------------------------------

IntentLedger::IntentLedger(BodyState initial, VerbSupport support)
    : state_(std::move(initial))
    , support_(support) {}

AdmitResult IntentLedger::Admit(const BodyIntentV1& command, const EdgeCheck& valid) {
    AdmitResult result;
    auto refuse = [&result](AdmitStatus status) {
        result.status = status;
        return result;
    };
    if (command.session_epoch != state_.session_epoch ||
        command.control_epoch != state_.control_epoch) {
        return refuse(AdmitStatus::WrongEpoch);
    }
    if (!(command.key == state_.key)) {
        return refuse(AdmitStatus::WrongTarget);
    }
    if (command.tick == 0) {
        return refuse(AdmitStatus::BadTick);
    }
    if (command.tick > state_.tick + kMaxCommandLeadTicks) {
        return refuse(AdmitStatus::TooFarAhead);
    }
    if (command.edges.size() > kMaxNewEdgesPerCommand) {
        return refuse(AdmitStatus::TooManyEdges);
    }
    const LedgerCursor& cursor = state_.ledger;
    for (const BodyEdge& edge : command.edges) {
        if (edge.sequence == 0) {
            return refuse(AdmitStatus::BadEdge);
        }
        if (edge.sequence >
            static_cast<std::uint64_t>(cursor.receipt_cursor) + kEdgeSequenceWindow) {
            resync_requested_ = true;
            result.resync_requested = true;
            return refuse(AdmitStatus::SequenceWindow);
        }
    }

    // Conflicts first, so a refusal changes nothing.
    const bool late = command.tick <= state_.tick;
    if (!late) {
        if (const auto held = commands_.find(command.tick); held != commands_.end()) {
            // A terminal edge may have been removed since the original
            // admission. Compare the remaining payload, including movement.
            auto retry = command;
            std::erase_if(retry.edges, [&](const BodyEdge& edge) {
                return HasTerminalResult(cursor, edge.sequence);
            });
            return refuse(held->second == retry ? AdmitStatus::Duplicate
                                                : AdmitStatus::ConflictingDuplicate);
        }
    }
    for (std::size_t i = 0; i < command.edges.size(); ++i) {
        const BodyEdge& edge = command.edges[i];
        if (const QueuedEdge* q = FindQueued(cursor.queue, edge.sequence);
            q != nullptr && !(q->edge == edge)) {
            return refuse(AdmitStatus::ConflictingDuplicate);
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (command.edges[j].sequence == edge.sequence && !(command.edges[j] == edge)) {
                return refuse(AdmitStatus::ConflictingDuplicate);
            }
        }
        for (const auto& [tick, other] : commands_) {
            for (const BodyEdge& e : other.edges) {
                if (e.sequence == edge.sequence && !(e == edge)) {
                    return refuse(AdmitStatus::ConflictingDuplicate);
                }
            }
        }
    }

    const auto check = [&] {
        if (!valid)
            return;
        const auto start = history_.size();
        RefuseInvalid(valid, next_tick());
        result.receipts.insert(result.receipts.end(),
                               history_.begin() + static_cast<std::ptrdiff_t>(start),
                               history_.end());
    };
    if (!late) {
        auto& stored = commands_.emplace(command.tick, command).first->second;
        std::erase_if(stored.edges, [&](const BodyEdge& edge) {
            return HasTerminalResult(cursor, edge.sequence);
        });
        check();
        return result;
    }

    // Late: only unseen edges replay, with their original receipt tick, and
    // only while their window is still open.
    Work w;
    w.s = state_;
    w.tick = state_.tick + 1;
    for (const BodyEdge& edge : command.edges) {
        ProcessEdge(w, edge, command.tick, support_, valid);
    }
    auto& releases = w.s.ledger.releases;
    if (releases.size() + w.released.size() > kEdgeSequenceWindow)
        return refuse(AdmitStatus::TooManyEdges);
    releases.insert(releases.end(), w.released.begin(), w.released.end());
    result.late = true;
    result.receipts = w.receipts;
    result.overflow_range = w.overflow;
    result.resync_requested = w.resync;
    if (w.resync) {
        resync_requested_ = true;
    }
    state_ = std::move(w.s);
    history_.insert(history_.end(), w.receipts.begin(), w.receipts.end());
    DiscardTerminalEdges();
    check();
    return result;
}

ResolvedTick IntentLedger::Resolve(const LegalityFn& legality) const {
    Work w;
    w.s = state_;
    w.tick = state_.tick + 1;
    w.s.tick = w.tick;
    LedgerCursor& ledger = w.s.ledger;
    // Only the committed copy consumes late releases. A new command appends
    // its own releases and a retry starts from the original cursor again.
    w.released.swap(ledger.releases);

    // 1. Expire only after the previous tick had its chance: deadline < tick.
    for (std::size_t i = 0; i < ledger.queue.size();) {
        if (ledger.queue[i].deadline() < w.tick) {
            const QueuedEdge gone = ledger.queue[i];
            ledger.queue.erase(ledger.queue.begin() + static_cast<std::ptrdiff_t>(i));
            w.Terminal(
                gone.edge.sequence, EdgeStatus::Expired, EdgeReason::None, 0, gone.deadline());
        } else {
            ++i;
        }
    }

    ResolvedTick out;
    out.tick = w.tick;

    // 2. The command for this tick, or the gap policy.
    const auto found = commands_.find(w.tick);
    std::uint64_t neutralized = 0;
    if (found != commands_.end()) {
        const BodyIntentV1& command = found->second;
        out.input = {true,
                     0,
                     command.axes,
                     command.pace,
                     command.effort,
                     command.look_yaw,
                     command.look_pitch,
                     command.held};
        ledger.last_command_sequence = command.command_sequence;
        ledger.carry.axes = command.axes;
        ledger.carry.pace = command.pace;
        ledger.carry.effort = command.effort;
        ledger.carry.held = command.held;
        ledger.carry.gap_run = 0;
        for (const BodyEdge& edge : command.edges) {
            ProcessEdge(w, edge, w.tick, support_);
        }
    } else {
        ledger.carry.gap_run =
            static_cast<std::uint8_t>(std::min<int>(ledger.carry.gap_run + 1, kMaxGapRun));
        out.input.gap_run = ledger.carry.gap_run;
        if (ledger.carry.gap_run <= 2) {
            // Retain continuous input; never invent a look or a press.
            out.input.axes = ledger.carry.axes;
            out.input.pace = ledger.carry.pace;
            out.input.effort = ledger.carry.effort;
            out.input.held = ledger.carry.held;
        } else {
            if (ledger.carry.gap_run == 3) {
                neutralized = ledger.carry.active_holds;
            }
            ledger.carry.axes = {};
            ledger.carry.pace = 0;
            ledger.carry.effort = 0;
            ledger.carry.held = 0;
            ledger.carry.active_holds = 0;
        }
    }

    // 3. Per-channel FIFO heads, ordered by priority, then sequence and module.
    std::vector<QueuedEdge> heads;
    for (std::size_t channel = 0; channel < kQueuedChannelCount; ++channel) {
        for (const QueuedEdge& q : ledger.queue) {
            const VerbSpec* spec = FindVerbSpec(q.edge.verb_namespace, q.edge.verb);
            if (q.receipt_tick <= w.tick && static_cast<std::size_t>(spec->channel) == channel) {
                heads.push_back(q);
                break;
            }
        }
    }
    std::stable_sort(heads.begin(), heads.end(), [](const QueuedEdge& a, const QueuedEdge& b) {
        const VerbSpec* sa = FindVerbSpec(a.edge.verb_namespace, a.edge.verb);
        const VerbSpec* sb = FindVerbSpec(b.edge.verb_namespace, b.edge.verb);
        return std::tuple{sa->priority, a.edge.sequence, a.edge.module} <
               std::tuple{sb->priority, b.edge.sequence, b.edge.module};
    });
    for (const QueuedEdge& head : heads) {
        const LegalityVerdict verdict = legality(LegalityQuery{w.tick, head, w.started});
        if (verdict.decision == EdgeDecision::Wait) {
            continue;
        }
        std::erase_if(ledger.queue, [&head](const QueuedEdge& q) {
            return q.edge.sequence == head.edge.sequence;
        });
        if (verdict.decision == EdgeDecision::Start) {
            if (!head.tap && FindVerbSpec(head.edge.verb_namespace, head.edge.verb)->hold) {
                ledger.carry.active_holds |= HoldBit(head.edge);
            }
            w.started.push_back(head);
            w.Terminal(
                head.edge.sequence, EdgeStatus::Started, EdgeReason::None, 0, head.deadline());
        } else {
            w.Terminal(head.edge.sequence,
                       EdgeStatus::Refused,
                       EdgeReason::HostRefused,
                       verdict.host_code,
                       head.deadline());
        }
    }

    out.started = std::move(w.started);
    out.released = std::move(w.released);
    out.neutralized_holds = neutralized;
    out.receipts = std::move(w.receipts);
    out.overflow_range = w.overflow;
    out.resync_requested = w.resync;
    out.next = std::move(w.s);
    return out;
}

namespace {
// The command at the resolved boundary has already been folded into the
// cursor. A repeated edge may also appear in several later envelopes.
template<class Reject>
bool CheckCommands(const IntentLedger& ledger,
                   const LedgerCursor& cursor,
                   std::uint64_t through,
                   const EdgeCheck& valid,
                   Reject reject) {
    bool ok = true;
    const auto check = [&](const BodyEdge& edge, std::uint64_t deadline) {
        if (!valid(edge)) {
            ok = false;
            reject(edge.sequence, deadline);
        }
    };
    for (const auto& queued : cursor.queue)
        check(queued.edge, queued.deadline());
    for (const auto& [tick, command] : ledger.pending_commands()) {
        if (tick <= through)
            continue;
        for (const auto& edge : command.edges)
            check(edge, 0);
    }
    for (const auto& release : cursor.releases)
        check(release, 0);
    return ok;
}

bool RefuseCommands(const IntentLedger& ledger,
                    BodyState& state,
                    const EdgeCheck& valid,
                    std::uint64_t tick,
                    std::vector<EdgeReceipt>& receipts) {
    auto& cursor = state.ledger;
    const auto reject = [&](std::uint32_t sequence, std::uint64_t deadline) {
        if (HasTerminalResult(cursor, sequence))
            return;
        MarkTerminal(cursor, sequence);
        receipts.push_back(
            {sequence, EdgeStatus::Refused, EdgeReason::HostRefused, 0, tick, deadline});
    };
    if (CheckCommands(ledger, cursor, state.tick, valid, reject))
        return false;
    std::erase_if(cursor.queue, [&](const QueuedEdge& queued) {
        return HasTerminalResult(cursor, queued.edge.sequence);
    });
    return true;
}
} // namespace

bool IntentLedger::ValidCommands(const EdgeCheck& valid) const {
    return CheckCommands(*this, state_.ledger, state_.tick, valid, [](auto, auto) {});
}

void IntentLedger::RefuseInvalid(const EdgeCheck& valid, ResolvedTick& resolved) const {
    RefuseCommands(*this, resolved.next, valid, resolved.tick, resolved.receipts);
}

bool IntentLedger::RefuseInvalid(const EdgeCheck& valid, std::uint64_t receipt_tick) {
    if (!RefuseCommands(*this, state_, valid, receipt_tick, history_))
        return false;
    DiscardTerminalEdges();
    return true;
}

void IntentLedger::DiscardTerminalEdges() {
    for (auto& [tick, command] : commands_)
        std::erase_if(command.edges, [&](const BodyEdge& edge) {
            return HasTerminalResult(state_.ledger, edge.sequence);
        });
}

bool IntentLedger::Commit(ResolvedTick&& resolved) {
    if (resolved.tick != state_.tick + 1 || resolved.next.tick != resolved.tick) {
        return false;
    }
    state_ = std::move(resolved.next);
    commands_.erase(commands_.begin(), commands_.upper_bound(state_.tick));
    DiscardTerminalEdges();
    history_.insert(history_.end(), resolved.receipts.begin(), resolved.receipts.end());
    if (resolved.resync_requested) {
        resync_requested_ = true;
    }
    return true;
}

} // namespace luminumbra::body
