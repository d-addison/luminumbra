#pragma once

// Test-only fixed-step host for the body intent ledger.
//
// It wires a SimulationClock, the producer-side IntentCapture and the
// authoritative IntentLedger through the canonical command bytes, then steps a
// deliberately trivial integrator (signed millimetres, remainders divided by
// 30, 1/256 degree angles). It exists so the ledger can be compared against a
// single-step reference without a world, renderer or device.

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/core/SimulationClock.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace luminumbra::body::testing {

// How commands travel between the producer and the authority for one frame.
struct Delivery {
    std::set<std::uint64_t> drop;  // never arrive: the authority resolves a gap
    std::set<std::uint64_t> delay; // held until FlushDelayed()
    bool reverse = false;          // arrive in reverse tick order
    bool duplicate = false;        // every command arrives twice
};

struct StepRecord {
    std::uint64_t tick = 0;
    std::vector<std::uint8_t> command_bytes; // empty for a gap
    std::vector<std::uint8_t> state_bytes;
    std::uint64_t state_hash = 0;
    std::uint8_t gap_run = 0;
    std::vector<EdgeReceipt> receipts;
    std::vector<std::uint32_t> started;
};

struct FrameOutcome {
    std::uint32_t advanced = 0;
    std::uint32_t executed = 0;
    std::uint32_t returned = 0;
    std::vector<AdmitStatus> admits;
};

inline BodyState
MakeInitialState(BodyKey key, std::uint32_t session_epoch = 7, std::uint32_t control_epoch = 3) {
    BodyState state;
    state.key = key;
    state.session_epoch = session_epoch;
    state.control_epoch = control_epoch;
    state.stamina = 60000;
    state.energy = 1000;
    return state;
}

// Whole-body state transition for the fixture. Pure: depends only on its inputs.
inline void StepBody(BodyState& s, const TickInput& input, std::size_t started_count) {
    for (std::size_t i = 0; i < 3; ++i) {
        const std::int64_t speed_mm_s = static_cast<std::int64_t>(input.axes[i]) * input.pace *
                                        8000 / (static_cast<std::int64_t>(kAxisMax) * 65535);
        s.velocity_mm_s[i] = static_cast<std::int32_t>(speed_mm_s);
        const std::int64_t accumulated = s.position_residual[i] + speed_mm_s;
        const std::int64_t delta = accumulated / kTickDivisor; // truncates toward zero
        s.position_mm[i] += delta;
        s.position_residual[i] = static_cast<std::int32_t>(accumulated - delta * kTickDivisor);
    }
    std::int64_t yaw = (static_cast<std::int64_t>(s.yaw) + input.look_yaw) % kYawUnitsPerTurn;
    if (yaw < 0) {
        yaw += kYawUnitsPerTurn;
    }
    s.yaw = static_cast<std::int32_t>(yaw);
    s.pitch = static_cast<std::int32_t>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(s.pitch) + input.look_pitch, -kPitchMax, kPitchMax));
    const std::uint16_t drain = static_cast<std::uint16_t>(input.effort >> 12);
    s.stamina = static_cast<std::uint16_t>(s.stamina > drain ? s.stamina - drain : 0);
    s.fatigue = static_cast<std::uint16_t>(s.fatigue + started_count);
    s.rng_ordinal += 1;
}

class BodyStepHost {
public:
    using PrepareFn = std::function<bool(std::uint64_t tick)>;

    explicit BodyStepHost(BodyKey key,
                          VerbSupport support = {},
                          std::uint32_t session_epoch = 7,
                          std::uint32_t control_epoch = 3)
        : capture_(key, session_epoch, control_epoch, support)
        , ledger_(MakeInitialState(key, session_epoch, control_epoch), support) {
        // Park the accumulator mid-tick so whole-tick frame times never sit on a
        // floating-point boundary.
        clock_.advance(0.5 * clock_.fixed_dt());
    }

    // A false return refuses that tick before it runs; the rest of the batch is
    // returned to the clock.
    PrepareFn prepare;
    // Defaults to starting every head edge.
    LegalityFn legality = [](const LegalityQuery&) {
        return LegalityVerdict::Start();
    };

    FrameOutcome RunFrame(double frame_dt, const PollInput& poll, const Delivery& delivery = {}) {
        FrameOutcome outcome;
        (void)capture_.Capture(poll);
        outcome.advanced = clock_.advance(frame_dt);
        if (outcome.advanced == 0) {
            return outcome;
        }
        const std::uint64_t first = clock_.tick_count() - outcome.advanced + 1;
        const SealResult sealed = capture_.Seal(first, outcome.advanced);

        std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> wire;
        for (const BodyIntentV1& command : sealed.commands) {
            std::vector<std::uint8_t> bytes;
            if (!EncodeIntent(command, bytes).ok()) {
                ++codec_failures_;
                continue;
            }
            wire_[command.tick] = bytes;
            wire.emplace_back(command.tick, std::move(bytes));
        }
        if (delivery.reverse) {
            std::reverse(wire.begin(), wire.end());
        }
        for (const auto& [tick, bytes] : wire) {
            if (delivery.drop.contains(tick)) {
                continue;
            }
            if (delivery.delay.contains(tick)) {
                delayed_.push_back(bytes);
                continue;
            }
            Deliver(bytes, outcome);
            if (delivery.duplicate) {
                Deliver(bytes, outcome);
            }
        }

        for (std::uint32_t i = 0; i < outcome.advanced; ++i) {
            const std::uint64_t tick = first + i;
            if (prepare && !prepare(tick)) {
                outcome.returned = outcome.advanced - i;
                clock_.return_unconsumed_ticks(outcome.returned);
                break;
            }
            StepOne();
            ++outcome.executed;
        }
        return outcome;
    }

    // Admits every delayed command now (late for ticks already resolved).
    std::vector<AdmitResult> FlushDelayed() {
        std::vector<AdmitResult> results;
        for (const auto& bytes : delayed_) {
            BodyIntentV1 decoded;
            if (!DecodeIntent(bytes, decoded).ok()) {
                ++codec_failures_;
                continue;
            }
            results.push_back(ledger_.Admit(decoded));
            capture_.NoteReceipts(results.back().receipts);
        }
        delayed_.clear();
        return results;
    }

    [[nodiscard]] luminumbra::core::SimulationClock& clock() noexcept {
        return clock_;
    }
    [[nodiscard]] IntentCapture& capture() noexcept {
        return capture_;
    }
    [[nodiscard]] IntentLedger& ledger() noexcept {
        return ledger_;
    }
    [[nodiscard]] const IntentLedger& ledger() const noexcept {
        return ledger_;
    }
    [[nodiscard]] const std::vector<StepRecord>& records() const noexcept {
        return records_;
    }
    [[nodiscard]] int codec_failures() const noexcept {
        return codec_failures_;
    }

    [[nodiscard]] const StepRecord* RecordAt(std::uint64_t tick) const {
        for (const StepRecord& r : records_) {
            if (r.tick == tick) {
                return &r;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::vector<std::uint8_t> StateBytes() const {
        std::vector<std::uint8_t> bytes;
        (void)EncodeState(ledger_.state(), bytes);
        return bytes;
    }

    // Every receipt the ledger has produced, in order.
    [[nodiscard]] std::vector<EdgeReceipt> TerminalReceipts() const {
        std::vector<EdgeReceipt> out;
        for (const EdgeReceipt& r : ledger_.history()) {
            if (IsTerminal(r.status)) {
                out.push_back(r);
            }
        }
        return out;
    }

private:
    using core_clock_t = luminumbra::core::SimulationClock;

    void Deliver(const std::vector<std::uint8_t>& bytes, FrameOutcome& outcome) {
        BodyIntentV1 decoded;
        if (!DecodeIntent(bytes, decoded).ok()) {
            ++codec_failures_;
            return;
        }
        const AdmitResult admitted = ledger_.Admit(decoded);
        outcome.admits.push_back(admitted.status);
        capture_.NoteReceipts(admitted.receipts);
    }

    void StepOne() {
        ResolvedTick resolved = ledger_.Resolve(legality);
        StepRecord record;
        record.tick = resolved.tick;
        record.gap_run = resolved.input.gap_run;
        if (resolved.input.from_command) {
            record.command_bytes = wire_[resolved.tick];
        }
        wire_.erase(wire_.begin(), wire_.upper_bound(resolved.tick));
        record.receipts = resolved.receipts;
        for (const QueuedEdge& q : resolved.started) {
            record.started.push_back(q.edge.sequence);
        }
        StepBody(resolved.next, resolved.input, resolved.started.size());
        std::vector<EdgeReceipt> receipts = resolved.receipts;
        const bool committed = ledger_.Commit(std::move(resolved));
        if (!committed) {
            ++codec_failures_;
            return;
        }
        (void)EncodeState(ledger_.state(), record.state_bytes);
        record.state_hash = HashBytes(record.state_bytes);
        capture_.NoteReceipts(receipts);
        capture_.Prune(ledger_.state().tick);
        records_.push_back(std::move(record));
    }

    core_clock_t clock_;
    IntentCapture capture_;
    IntentLedger ledger_;
    std::vector<std::vector<std::uint8_t>> delayed_;
    std::map<std::uint64_t, std::vector<std::uint8_t>> wire_; // sealed bytes by tick
    std::vector<StepRecord> records_;
    int codec_failures_ = 0;
};

} // namespace luminumbra::body::testing
