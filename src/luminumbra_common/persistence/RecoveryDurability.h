#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Luminumbra::Persistence::detail {

// v6: exact GUID bits on Windows; {st_dev, 1} on POSIX. Zero means unavailable,
// including historical v5 receipts. This is separate from the legacy object identity.
struct StableVolumeIdentity {
    std::array<std::uint64_t, 2> words{};
    bool known() const {
        return words != std::array<std::uint64_t, 2>{};
    }
    bool operator==(const StableVolumeIdentity&) const = default;
};

// Parse only the local GUID prefix of a handle's final path, independent of its
// drive letter, mount point, file spelling or 8.3 aliases. At most 49 UTF-16 units.
inline StableVolumeIdentity VolumeIdentityFromGuidPath(std::wstring_view path) {
    constexpr std::wstring_view prefix = L"\\\\?\\Volume{";
    constexpr std::size_t guid_end = 47;
    if (path.size() < 49 || !path.starts_with(prefix) || path[guid_end] != L'}' ||
        path[guid_end + 1] != L'\\')
        return {};
    StableVolumeIdentity identity;
    std::size_t digits = 0;
    for (std::size_t i = prefix.size(); i < guid_end; ++i) {
        const auto unit = path[i];
        if (i == 19 || i == 24 || i == 29 || i == 34) {
            if (unit != L'-')
                return {};
            continue;
        }
        unsigned digit = 0;
        if (unit >= L'0' && unit <= L'9')
            digit = static_cast<unsigned>(unit - L'0');
        else if (unit >= L'a' && unit <= L'f')
            digit = static_cast<unsigned>(unit - L'a') + 10u;
        else if (unit >= L'A' && unit <= L'F')
            digit = static_cast<unsigned>(unit - L'A') + 10u;
        else
            return {};
        auto& word = identity.words[digits / 16];
        word = (word << 4) | digit;
        ++digits;
    }
    return identity;
}

#if defined(_WIN32)
inline StableVolumeIdentity VolumeIdentityFromHandle(HANDLE file) {
    // The Win32 extended path bound includes its terminating UTF-16 null.
    std::array<wchar_t, 32768> name{};
    const auto length = ::GetFinalPathNameByHandleW(file,
                                                    name.data(),
                                                    static_cast<DWORD>(name.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (length == 0 || length >= name.size())
        return {};
    return VolumeIdentityFromGuidPath(std::wstring_view(name.data(), length));
}
#endif

// An observation is usable only when it comes from the SAME handle as the later
// successful file flush. Unknown volume metadata deliberately cannot retire a receipt.
struct NamespaceFlushObservation {
    bool succeeded = false;
    bool volume_known = false;
    bool ntfs = false;
    std::uint64_t volume = 0;
    StableVolumeIdentity stable_volume{};
};

inline bool QualifiesNamespaceFlush(const StableVolumeIdentity& artifact,
                                    const NamespaceFlushObservation& journal) {
    return journal.succeeded && journal.volume_known && journal.ntfs && artifact.known() &&
           journal.stable_volume.known() && artifact == journal.stable_volume;
}

enum class NamespaceReceiptPhase : std::uint8_t {
    Prepared,
    NamespaceDone,
    FlushObserved
};

struct NamespaceReceipt {
    std::array<std::uint64_t, 3> identity{};
    NamespaceReceiptPhase phase = NamespaceReceiptPhase::Prepared;
    StableVolumeIdentity stable_volume{};
};

enum class NamespaceRetirementOutcome : std::uint8_t {
    Failed,
    // Evidence remains owned, but durable absence has not been qualified. This
    // outcome cannot authorize dependent index-before-payload rollback work.
    Retained,
    Retired
};

enum class NamespaceEntryState : std::uint8_t {
    Refused,
    Absent,
    Owned
};

// The caller must durably record ownership before invoking this operation. Concrete
// operations retain the inspected binding through removal and recheck identity at
// removal itself. Phase records must be durable before reporting success.
// The receipt stays discoverable independently of the
// control file. No operation below may infer completion from matching bytes.
//
// Recovery repeats inspection even for a recorded completion. A resurrected entry
// invalidates that completion durably BEFORE another removal. An absent entry reuses
// recorded phases, so failed retirement does not append records on every retry.
// POSIX callers select RequireNtfs=false only after completing their directory barriers.
// There are at most seven operations, no scan or allocation. Storage operations own
// the existing journal byte/artifact limits and refuse before exceeding them.
template<bool RequireNtfs = true, typename Operations>
NamespaceRetirementOutcome CompleteNamespaceRetirement(NamespaceReceipt& receipt,
                                                       Operations& operations) {
    if ((receipt.identity[1] == 0 && receipt.identity[2] == 0) ||
        (receipt.phase != NamespaceReceiptPhase::Prepared &&
         receipt.phase != NamespaceReceiptPhase::NamespaceDone &&
         receipt.phase != NamespaceReceiptPhase::FlushObserved))
        return NamespaceRetirementOutcome::Failed;
    if constexpr (RequireNtfs) {
        if (!receipt.stable_volume.known())
            return NamespaceRetirementOutcome::Retained;
    }
    const NamespaceEntryState entry = operations.inspect_namespace(receipt.identity);
    if (entry == NamespaceEntryState::Refused)
        return NamespaceRetirementOutcome::Failed;
    if (entry != NamespaceEntryState::Absent && entry != NamespaceEntryState::Owned)
        return NamespaceRetirementOutcome::Failed;
    if (entry == NamespaceEntryState::Owned) {
        if (receipt.phase != NamespaceReceiptPhase::Prepared) {
            if (!operations.record_prepared(receipt.identity))
                return NamespaceRetirementOutcome::Failed;
            receipt.phase = NamespaceReceiptPhase::Prepared;
        }
        if (!operations.remove_owned(receipt.identity))
            return NamespaceRetirementOutcome::Failed;
    }
    if (receipt.phase == NamespaceReceiptPhase::Prepared) {
        if (!operations.record_namespace_done(receipt.identity))
            return NamespaceRetirementOutcome::Failed;
        receipt.phase = NamespaceReceiptPhase::NamespaceDone;
    }
    if (receipt.phase == NamespaceReceiptPhase::NamespaceDone) {
        const NamespaceFlushObservation observation = operations.flush_later_commit();
        if (!observation.succeeded)
            return NamespaceRetirementOutcome::Failed;
        if constexpr (RequireNtfs) {
            if (!QualifiesNamespaceFlush(receipt.stable_volume, observation))
                return NamespaceRetirementOutcome::Retained;
        }
        if (!operations.record_flush_observed(receipt.identity, observation))
            return NamespaceRetirementOutcome::Failed;
        receipt.phase = NamespaceReceiptPhase::FlushObserved;
    }
    if constexpr (RequireNtfs) {
        // A historical serial-only FlushObserved phase cannot bypass qualification.
        if (!receipt.stable_volume.known())
            return NamespaceRetirementOutcome::Retained;
    }
    if (!operations.retire_receipt(receipt.identity))
        return NamespaceRetirementOutcome::Failed;
    return NamespaceRetirementOutcome::Retired;
}

// ---------------------------------------------------------------------------------------
// Test-only recovery barrier observation.
//
// The snapshot step hook (set_snapshot_step_hook_for_testing) fires at the ENTRY of a
// transition, so a callback there can attest only that a barrier was about to run. This probe
// records each barrier when it COMPLETES, together with its actual result, so a trace can
// distinguish "reached" from "succeeded". It is disarmed by default: with no probe installed
// every wrapper below reduces to calling the wrapped operation, and no production call, error
// path, ownership rule, write order or byte changes.
//
// Events are appended in completion order (inner barriers precede the composite barrier that
// contains them). Roles come from ScopedRecoveryMember, which recovery sets around each journal
// entry. A failure seam can force one named barrier to report failure. The real operation still
// runs first, so handles are released and the on-disk effect is the real one; only the reported
// result is replaced. A forced failure stays armed until disarm(), so an automatic retry does
// not silently clear it. Probes are thread-confined, like recovery itself.
// ---------------------------------------------------------------------------------------

enum class RecoveryMemberRole : std::uint8_t {
    Unspecified,
    Index,   // chunks/region/snapshot.json, the durable commit point
    Payload, // every other journaled member
    Journal  // cleanup after the members are settled
};

enum class RecoveryBarrier : std::uint8_t {
    RestorationBind,        // CompleteRestoration: bind the recorded object
    RestorationFlushFile,   // Windows: flush the bound handle
    RestorationClose,       // close the bound handle
    RestorationFlushParent, // POSIX: one parent directory sync, slot = parent index
    RestorationComplete,    // the whole CompleteRestoration; parent_mask lists required slots
    ReceiptParentSync,      // POSIX CompleteReceipts: slot 0 entry parent, slot 1 stage parent
    ReceiptNamespaceFlush,  // Windows CompleteReceipts: later same-volume flush decision
    ReceiptPhase,           // per receipt, at the end of a normal CompleteReceipts
    ReceiptsComplete, // the whole CompleteReceipts batch; outcome = NamespaceRetirementOutcome
    RemovalComplete,  // CompleteRemoval
    RollbackEntry,    // one journal entry fully rolled back and its parent flushed
    JournalFinish     // FinishJournal
};

inline constexpr std::uint8_t kRecoveryAnySlot = 0xFF;

struct RecoveryBarrierEvent {
    std::uint64_t sequence = 0; // contiguous within one probe, starting at 1
    RecoveryBarrier barrier = RecoveryBarrier::RestorationBind;
    RecoveryMemberRole role = RecoveryMemberRole::Unspecified;
    // The ACTUAL result, or the forced result when the failure seam fired.
    bool succeeded = false;
    bool forced = false;
    std::uint8_t slot = kRecoveryAnySlot; // parent index for the parent barriers
    std::uint8_t item = kRecoveryAnySlot; // receipt ordinal within one CompleteReceipts batch
    std::uint8_t parent_mask = 0;         // RestorationComplete (POSIX): required parent slots
    std::uint8_t outcome = 0;             // ReceiptsComplete: NamespaceRetirementOutcome value
    // ReceiptPhase and ReceiptNamespaceFlush:
    NamespaceReceiptPhase entry_phase = NamespaceReceiptPhase::Prepared;
    NamespaceReceiptPhase phase = NamespaceReceiptPhase::Prepared;
    bool retired = false;
    NamespaceFlushObservation flush{};
    // Volume evidence: the receipt's binding, or the inspected volume of a rolled-back member.
    StableVolumeIdentity stable_volume{};
};

class RecoveryBarrierProbe {
public:
    static constexpr std::size_t kMaxEvents = 4096;

    const std::vector<RecoveryBarrierEvent>& events() const {
        return m_events;
    }
    // True when more than kMaxEvents barriers completed. A truncated trace never validates.
    bool truncated() const {
        return m_truncated;
    }
    void clear() {
        m_events.clear();
        m_truncated = false;
        m_sequence = 0;
    }
    // Force the occurrence-th (1-based) matching barrier, and every later match, to report
    // failure until disarm(). A slot of kRecoveryAnySlot matches every slot.
    void fail_at(RecoveryBarrier barrier,
                 RecoveryMemberRole role,
                 std::uint8_t slot = kRecoveryAnySlot,
                 unsigned occurrence = 1) {
        m_armed = true;
        m_barrier = barrier;
        m_role = role;
        m_slot = slot;
        m_occurrence = occurrence == 0 ? 1 : occurrence;
        m_matches = 0;
    }
    void disarm() {
        m_armed = false;
    }
    bool armed() const {
        return m_armed;
    }
    unsigned forced_failures() const {
        return m_forced;
    }

    // Used by the wrappers below; returns true when the failure seam must fire.
    bool should_force(RecoveryBarrier barrier, RecoveryMemberRole role, std::uint8_t slot) {
        if (!m_armed || barrier != m_barrier || role != m_role ||
            (m_slot != kRecoveryAnySlot && slot != m_slot))
            return false;
        if (++m_matches < m_occurrence)
            return false;
        ++m_forced;
        return true;
    }
    void record(RecoveryBarrierEvent event) {
        if (m_events.size() >= kMaxEvents) {
            m_truncated = true;
            return;
        }
        event.sequence = ++m_sequence;
        m_events.push_back(event);
    }

private:
    std::vector<RecoveryBarrierEvent> m_events;
    bool m_truncated = false;
    std::uint64_t m_sequence = 0;
    bool m_armed = false;
    RecoveryBarrier m_barrier = RecoveryBarrier::RestorationBind;
    RecoveryMemberRole m_role = RecoveryMemberRole::Unspecified;
    std::uint8_t m_slot = kRecoveryAnySlot;
    unsigned m_occurrence = 1;
    unsigned m_matches = 0;
    unsigned m_forced = 0;
};

inline RecoveryBarrierProbe*& ActiveRecoveryBarrierProbe() {
    static thread_local RecoveryBarrierProbe* probe = nullptr;
    return probe;
}

inline RecoveryMemberRole& CurrentRecoveryMemberRole() {
    static thread_local RecoveryMemberRole role = RecoveryMemberRole::Unspecified;
    return role;
}

// Installs a probe for this thread for the lifetime of the object.
class ScopedRecoveryBarrierProbe {
public:
    explicit ScopedRecoveryBarrierProbe(RecoveryBarrierProbe& probe)
        : m_previous(ActiveRecoveryBarrierProbe()) {
        ActiveRecoveryBarrierProbe() = &probe;
    }
    ~ScopedRecoveryBarrierProbe() {
        ActiveRecoveryBarrierProbe() = m_previous;
    }
    ScopedRecoveryBarrierProbe(const ScopedRecoveryBarrierProbe&) = delete;
    ScopedRecoveryBarrierProbe& operator=(const ScopedRecoveryBarrierProbe&) = delete;

private:
    RecoveryBarrierProbe* m_previous;
};

// Labels the member that recovery is currently settling. No effect without a probe.
class ScopedRecoveryMember {
public:
    explicit ScopedRecoveryMember(RecoveryMemberRole role)
        : m_active(ActiveRecoveryBarrierProbe() != nullptr)
        , m_previous(CurrentRecoveryMemberRole()) {
        if (m_active)
            CurrentRecoveryMemberRole() = role;
    }
    ~ScopedRecoveryMember() {
        if (m_active)
            CurrentRecoveryMemberRole() = m_previous;
    }
    ScopedRecoveryMember(const ScopedRecoveryMember&) = delete;
    ScopedRecoveryMember& operator=(const ScopedRecoveryMember&) = delete;

private:
    bool m_active;
    RecoveryMemberRole m_previous;
};

// Runs a barrier operation and, when a probe is installed, records its completion. An
// exception thrown by the operation is recorded as a failed barrier and then propagates.
template<typename Operation>
bool ObserveRecoveryBarrier(RecoveryBarrier barrier,
                            std::uint8_t slot,
                            Operation&& operation,
                            std::uint8_t item = kRecoveryAnySlot) {
    RecoveryBarrierProbe* probe = ActiveRecoveryBarrierProbe();
    if (!probe)
        return operation();
    RecoveryBarrierEvent event;
    event.barrier = barrier;
    event.role = CurrentRecoveryMemberRole();
    event.slot = slot;
    event.item = item;
    bool result = false;
    try {
        result = operation();
    } catch (...) {
        probe->record(event);
        throw;
    }
    if (result && probe->should_force(barrier, event.role, slot)) {
        result = false;
        event.forced = true;
    }
    event.succeeded = result;
    probe->record(event);
    return result;
}

// Records one composite barrier when it leaves scope, on every exit including exceptions.
// The result is false unless succeed() or set_outcome() said otherwise.
class RecoveryBarrierScope {
public:
    explicit RecoveryBarrierScope(RecoveryBarrier barrier)
        : m_probe(ActiveRecoveryBarrierProbe()) {
        m_event.barrier = barrier;
    }
    ~RecoveryBarrierScope() {
        if (!m_probe)
            return;
        try {
            m_event.role = CurrentRecoveryMemberRole();
            m_probe->record(m_event);
        } catch (...) {}
    }
    RecoveryBarrierScope(const RecoveryBarrierScope&) = delete;
    RecoveryBarrierScope& operator=(const RecoveryBarrierScope&) = delete;

    bool observing() const {
        return m_probe != nullptr;
    }
    void succeed() {
        m_event.succeeded = true;
    }
    void set_outcome(std::uint8_t outcome, bool succeeded) {
        m_event.outcome = outcome;
        m_event.succeeded = succeeded;
    }
    void set_parent_mask(std::uint8_t mask) {
        m_event.parent_mask = mask;
    }
    void set_volume(const StableVolumeIdentity& volume) {
        m_event.stable_volume = volume;
    }

private:
    RecoveryBarrierProbe* m_probe;
    RecoveryBarrierEvent m_event;
};

// Independent check of a completed-barrier trace. Returns an empty view for a valid trace,
// otherwise a stable reason code. It recomputes every claim from the carried evidence and
// never trusts a producer's own boolean. `windows` selects the receipt barrier family. Only the
// POSIX family is exercised on a native guest today; the Windows family is a named follow-up seam,
// covered by synthetic traces only.
//  - sequence-gap: the trace is truncated, reordered or spliced.
//  - payload-before-index-completion: a payload event precedes the first successful
//    rollback of the index, in a trace that touches the index at all.
//  - completion-without-barrier: a successful CompleteRestoration lacks a successful bind,
//    close and (Windows) file flush or (POSIX) one of its required parent syncs.
//  - receipt-without-qualified-flush: a Windows receipt retired without a later successful
//    flush on its own stable volume (QualifiesNamespaceFlush), unless it entered the call
//    already FlushObserved.
//  - receipt-without-parent-sync: a POSIX receipt retired without both parent syncs.
inline std::string_view CheckRecoveryBarrierTrace(const std::vector<RecoveryBarrierEvent>& events,
                                                  bool windows) {
    for (std::size_t i = 1; i < events.size(); ++i)
        if (events[i].sequence != events[i - 1].sequence + 1)
            return "sequence-gap";
    std::size_t index_done = events.size();
    std::size_t first_payload = events.size();
    bool index_seen = false;
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& e = events[i];
        if (e.role == RecoveryMemberRole::Index) {
            index_seen = true;
            if (e.barrier == RecoveryBarrier::RollbackEntry && e.succeeded &&
                index_done == events.size())
                index_done = i;
        }
        if (e.role == RecoveryMemberRole::Payload && first_payload == events.size())
            first_payload = i;
    }
    if (index_seen && first_payload != events.size() && first_payload < index_done)
        return "payload-before-index-completion";

    std::size_t window = 0; // first event after the previous RestorationComplete
    std::size_t batch = 0;  // first event after the previous ReceiptsComplete
    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& e = events[i];
        const auto seen = [&](std::size_t from, RecoveryBarrier barrier, std::uint8_t slot) {
            for (std::size_t j = from; j < i; ++j)
                if (events[j].barrier == barrier && events[j].succeeded &&
                    (slot == kRecoveryAnySlot || events[j].slot == slot))
                    return true;
            return false;
        };
        if (e.barrier == RecoveryBarrier::RestorationComplete) {
            if (e.succeeded) {
                bool ok = seen(window, RecoveryBarrier::RestorationBind, kRecoveryAnySlot) &&
                          seen(window, RecoveryBarrier::RestorationClose, kRecoveryAnySlot);
                if (windows)
                    ok =
                        ok && seen(window, RecoveryBarrier::RestorationFlushFile, kRecoveryAnySlot);
                else
                    for (std::uint8_t slot = 0; slot < 8; ++slot)
                        if ((e.parent_mask & (1u << slot)) &&
                            !seen(window, RecoveryBarrier::RestorationFlushParent, slot))
                            ok = false;
                if (!ok)
                    return "completion-without-barrier";
            }
            window = i + 1;
        } else if (e.barrier == RecoveryBarrier::ReceiptsComplete) {
            batch = i + 1;
        } else if (e.barrier == RecoveryBarrier::ReceiptPhase && e.retired) {
            if (windows) {
                bool qualified = e.entry_phase == NamespaceReceiptPhase::FlushObserved;
                for (std::size_t j = batch; j < i && !qualified; ++j)
                    qualified = events[j].barrier == RecoveryBarrier::ReceiptNamespaceFlush &&
                                events[j].item == e.item && events[j].succeeded &&
                                QualifiesNamespaceFlush(events[j].stable_volume, events[j].flush);
                if (!qualified)
                    return "receipt-without-qualified-flush";
            } else {
                for (std::uint8_t slot : {std::uint8_t{0}, std::uint8_t{1}}) {
                    bool synced = false;
                    for (std::size_t j = batch; j < i && !synced; ++j)
                        synced = events[j].barrier == RecoveryBarrier::ReceiptParentSync &&
                                 events[j].item == e.item && events[j].slot == slot &&
                                 events[j].succeeded;
                    if (!synced)
                        return "receipt-without-parent-sync";
                }
            }
        }
    }
    return {};
}

// Forwards each restoration operation to the real one and, when a probe is installed,
// records the completed result. It never changes an argument, a result or the call order.
template<typename Operations>
class ObservedRestorationOperations {
public:
    ObservedRestorationOperations(Operations& operations,
                                  const std::array<std::filesystem::path, 4>& parents)
        : m_operations(operations)
        , m_parents(parents) {}

    bool bind(const std::array<std::uint64_t, 3>& expected) {
        return ObserveRecoveryBarrier(RecoveryBarrier::RestorationBind, kRecoveryAnySlot, [&] {
            return m_operations.bind(expected);
        });
    }
    bool flush_file() {
        return ObserveRecoveryBarrier(RecoveryBarrier::RestorationFlushFile, kRecoveryAnySlot, [&] {
            return m_operations.flush_file();
        });
    }
    bool close_file() {
        return ObserveRecoveryBarrier(RecoveryBarrier::RestorationClose, kRecoveryAnySlot, [&] {
            return m_operations.close_file();
        });
    }
    // The argument is always an element of the parents array this adapter was given.
    bool flush_parent(const std::filesystem::path& parent) {
        const auto slot = static_cast<std::uint8_t>(&parent - m_parents.data());
        return ObserveRecoveryBarrier(RecoveryBarrier::RestorationFlushParent, slot, [&] {
            return m_operations.flush_parent(parent);
        });
    }

private:
    Operations& m_operations;
    const std::array<std::filesystem::path, 4>& m_parents;
};

// Concrete operations bind and validate the recorded object, flush that same writable
// handle on Windows, and report close errors. Content equality never completes recovery.
// POSIX repeats every supplied parent barrier, even after an earlier rename succeeded.
// Callers supply at most four parents (destination, temporary and two private stages).
template<bool FlushFile, typename Operations>
bool CompleteRestoration(Operations& raw_operations,
                         const std::array<std::uint64_t, 3>& expected,
                         const std::array<std::filesystem::path, 4>& parents) {
    RecoveryBarrierScope completion(RecoveryBarrier::RestorationComplete);
    if constexpr (!FlushFile) {
        std::uint8_t required = 0;
        for (std::size_t slot = 0; slot < parents.size(); ++slot)
            if (!parents[slot].empty())
                required = static_cast<std::uint8_t>(required | (1u << slot));
        completion.set_parent_mask(required);
    }
    ObservedRestorationOperations<Operations> operations(raw_operations, parents);
    const bool owned = operations.bind(expected);
    bool flushed = owned;
    if constexpr (FlushFile)
        flushed = owned && operations.flush_file();
    // Release even on ownership/flush refusal; a close failure also blocks progression.
    const bool closed = operations.close_file();
    if (!owned || !flushed || !closed)
        return false;
    if constexpr (!FlushFile) {
        // The destination parent is mandatory; empty optional staging slots are allowed.
        if (parents.front().empty())
            return false;
        for (const auto& parent : parents)
            if (!parent.empty() && !operations.flush_parent(parent))
                return false;
    }
    completion.succeed();
    return true;
}

} // namespace Luminumbra::Persistence::detail
