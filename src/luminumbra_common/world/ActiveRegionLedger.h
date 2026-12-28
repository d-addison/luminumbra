#pragma once

#include "WorldClock.h"
#include "luminumbra/core/Types.h"

#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

struct RegionKey {
    std::int32_t x = 0;
    std::int32_t z = 0;
    auto operator<=>(const RegionKey&) const = default;
};

// Regions near an anchor; the fixed proximity disc never touches more than a 4x4 block,
// so the set lives inline and the per-tick scheduler path allocates nothing.
class ActiveRegionLedger;
class ActivationRegions {
public:
    static constexpr std::size_t kCapacity = 16;
    [[nodiscard]] const RegionKey* begin() const {
        return m_keys.data();
    }
    [[nodiscard]] const RegionKey* end() const {
        return m_keys.data() + m_size;
    }
    [[nodiscard]] std::size_t size() const {
        return m_size;
    }
    [[nodiscard]] bool empty() const {
        return m_size == 0;
    }

private:
    friend class ActiveRegionLedger;
    void push_back(RegionKey key) {
        m_keys[m_size++] = key;
    }
    std::array<RegionKey, kCapacity> m_keys{};
    std::size_t m_size = 0;
};

enum class RegionState : std::uint8_t {
    Active,
    Reduced,
    Frozen
};

struct RegionSchedulerConfig {
    std::uint64_t work_limit = std::numeric_limits<std::uint64_t>::max();
    std::uint32_t hold_ticks = 30;
    std::uint8_t reduced_shift = 1;
    bool operator==(const RegionSchedulerConfig&) const = default;
};

struct ActiveRegionRecord {
    bool visited = false, edited = false, pinned = false, populated = false;
    std::uint64_t first_active = 0, last_proximity = 0, last_edit = 0;
    std::uint64_t last_ticked = 0, frozen_at = 0, last_save = 0;
    RegionState state = RegionState::Active;
    std::uint8_t cadence_shift = 0;
    std::uint32_t cadence_phase = 0;
    std::uint64_t pressure = 0;
    std::uint32_t over_hold = 0, under_hold = 0;
    std::uint64_t last_decision = 0, water_cursor = 0, frozen_digest = 0;
    bool wake_pending = false;
    bool operator==(const ActiveRegionRecord&) const = default;
};

struct RegionWork {
    RegionKey key;
    std::uint64_t region_ticks = 0, entity_updates = 0, water_cells = 0, page_updates = 0;
};

struct RegionTransition {
    RegionKey key;
    RegionState from, to;
    bool operator==(const RegionTransition&) const = default;
};

// Observational counts of inputs that the scheduler skipped deterministically.
struct RegionRejections {
    std::uint32_t anchors = 0, work = 0, capacity = 0;
    bool any() const {
        return anchors != 0 || work != 0 || capacity != 0;
    }
    bool operator==(const RegionRejections&) const = default;
};

struct RegionSchedule {
    std::uint64_t tick = 0, work = 0;
    std::vector<RegionKey> due; // Unique keys in scheduler rank/proximity order.
    // Runtime-only rollback stamps parallel to due, bounded by kMaxRegions.
    // Neither these stamps nor the schedule result enter persistence or hashes.
    std::vector<std::uint64_t> prior_ticks;
    std::vector<RegionTransition> transitions;
    // Runtime-only retention delta, bounded by kMaxRegions; never encoded or hashed.
    std::vector<RegionKey> evicted;
    RegionRejections rejected;
    std::string digest;
    // Measurement hook: ledger record count after retention ran this tick.
    std::uint64_t ledger_records = 0;
    // Bounded active owners awaiting a population decision or a wake notification.
    std::vector<RegionKey> activations;
    bool operator==(const RegionSchedule&) const = default;
};

// Future systems explicitly opt in to this interface; no consumer is registered
// here. Elapsed ticks are bounded by both the requested cap and one calendar day.
struct RegionResumeWindow {
    RegionKey key;
    std::uint64_t frozen_at = 0, resumed_at = 0, elapsed_ticks = 0;
};
using BoundedRegionResumeHook = std::function<void(const RegionResumeWindow&)>;

class ActiveRegionLedger {
public:
    static constexpr std::uint16_t kCreatureContentVersion = 4;
    static constexpr std::size_t kCreatureContentBytes = 48;
    static constexpr std::uint32_t kMaxRegions = 1u << 20;
    static constexpr std::size_t kRecordBytes = 104;
    // Magic, version, reserved, canonical tick, validation ceiling, config,
    // anchor presence and anchor.
    static constexpr std::size_t kHeaderBytes = 56;
    // Version 2 adds a u32 extension length and ascending TLVs: type 1 allocator (14 bytes),
    // type 2 digest projection (7 bytes), type 4 energy ages, type 5 water debt and
    // type 6 completed work, and v3 type 7 foliage completion stamps
    // (each 10 + 16 bytes per owner). Version 4 carries a type 3 creature binding
    // and optional type 8 activation history (10 + 9 bytes per decision).
    // Records and extensions must fit the original file cap together.
    static constexpr std::size_t kMaxFileBytes =
        kHeaderBytes + kMaxRegions * kRecordBytes + 4 + 7 + 8;
    static constexpr const char* kCorruptMessage = "Corrupt active-region ledger.";
    static constexpr const char* kProjectionMessage = "Unsupported frozen digest projection.";
    static constexpr const char* kFutureMessage =
        "Unsupported future active-region ledger version.";
    using DurableDigest = std::function<std::uint64_t(RegionKey)>;
    // Reports whether a region is still owned by a consumer, so it must not be evicted.
    using OwnershipProbe = std::function<bool(RegionKey)>;
    // Idle ticks before an unowned record is dropped (one hour at 30 Hz).
    static constexpr std::uint64_t kIdleEvictionTicks = 108000;

    // Persistent ids are allocated from 1 and never reach 2^63.
    static constexpr std::uint64_t kPersistentIdLimit = 1ull << 63;

    // An absent ledger starts at the restored clock without scheduling a tick.
    explicit ActiveRegionLedger(RegionSchedulerConfig config = {},
                                const WorldClock& clock = WorldClock{});
    // Copies retain authoritative registers and start with fresh publication scratch.
    ActiveRegionLedger(const ActiveRegionLedger& other);
    ActiveRegionLedger& operator=(const ActiveRegionLedger& other);
    ActiveRegionLedger(ActiveRegionLedger&& other) noexcept;
    ActiveRegionLedger& operator=(ActiveRegionLedger&& other) noexcept;
    [[nodiscard]] const std::map<RegionKey, ActiveRegionRecord>& records() const {
        return m_records;
    }
    [[nodiscard]] const RegionSchedulerConfig& config() const {
        return m_config;
    }
    // The canonical scheduler tick. Advances only when the scheduler runs, and
    // is part of the hash projection.
    [[nodiscard]] std::uint64_t tick() const {
        return m_tick;
    }
    // The decode validation ceiling: no persisted record stamp may exceed it.
    // Reconciliation after an interrupted save raises this and never the
    // canonical tick, so recovery cannot move the hash projection. Observational
    // bookkeeping, persisted but excluded from the hash.
    [[nodiscard]] std::uint64_t header_tick() const {
        return m_headerTick;
    }
    [[nodiscard]] const std::optional<Vec3>& local_anchor() const {
        return m_localAnchor;
    }
    [[nodiscard]] std::uint64_t next_persistent_id() const {
        return m_nextPersistentId;
    }
    // Returns false and changes nothing once next_persistent_id() reaches kPersistentIdLimit.
    // Throws std::length_error without mutation when the allocator TLV exceeds the file cap.
    bool allocate_persistent_id(std::uint64_t& id);
    // Reserve the record, policy and allocator space together before consuming an ID.
    [[nodiscard]] bool
    allocate_creature_id(RegionKey key, std::string_view content, std::uint64_t& id);
    // Detached preparation only: reserve [next_persistent_id(), next_id) or restore a
    // saved cursor in O(1). Accepts [current, kPersistentIdLimit], including exhaustion.
    // Invalid/backward cursors or insufficient envelope capacity refuse without mutation.
    // Discard a candidate reservation only while no identity has escaped its storage.
    [[nodiscard]] bool reserve_persistent_ids(std::uint64_t next_id) noexcept;
    // Const diagnostic: cumulative record inspections maintaining frozen-history capacity
    // accounting. Allocation/reservation and capacity queries must add zero visits.
    [[nodiscard]] std::uint64_t capacity_record_visits() const noexcept {
        return m_capacityRecordVisits;
    }
    using WaterDebts = std::map<RegionKey, std::uint64_t>;
    static constexpr std::uint64_t kMaxWaterDebt = std::uint64_t{1} << 62;
    [[nodiscard]] const WaterDebts& water_debts() const noexcept {
        return m_waterDebts;
    }
    // Sparse positive Q32 debt owned by known records; zero is represented by absence.
    // Validation/cap failure changes nothing. Explicitly retain absent due claims.
    bool set_water_debts(const WaterDebts& debts);
    struct WaterPatch {
        RegionKey key{};
        std::uint64_t debt = 0, cursor = 0;
    };
    // Sparse preparation: ascending unique known owners only, at most kMaxRegions.
    // Scratch owns replacement nodes; neither records nor unrelated debts are copied.
    // Reserve projection bytes conservatively, avoiding a full record scan near
    // the file cap. Refusal changes neither scratch nor live registers.
    // Nonempty pending work also reserves the final combined consumer envelope.
    bool prepare_water_patch(std::span<const WaterPatch> patches,
                             WaterDebts& scratch,
                             std::span<const RegionWork> pending_work = {}) const;
    // Requires successful preparation and exclusive owner-thread access until commit.
    // Node transfer, erasure and scalar writes allocate nothing and cannot refuse.
    void commit_water_patch(std::span<const WaterPatch> patches, WaterDebts& scratch) noexcept {
        for (const auto& patch : patches) {
            m_records.find(patch.key)->second.water_cursor = patch.cursor;
            m_waterDebts.erase(patch.key);
        }
        m_waterDebts.merge(scratch);
    }
    // Apply only after every resume consumer succeeds. Refuses frozen/unknown or stale
    // stamps, so a saved frozen_at cannot cause catch-up twice. Commits last_ticked to tick(),
    // including a thaw between Reduced due phases, so consumers cannot replay that window.
    bool acknowledge_resume(const RegionKey& key, std::uint64_t frozen_at);
    // Restore an unpublished window's prior stamp, or advance it after payload
    // publication. Unknown/frozen records and ticks past tick() refuse unchanged.
    bool set_foliage_tick(RegionKey key, std::uint64_t tick) noexcept {
        const auto found = m_records.find(key);
        if (found == m_records.end() || found->second.state == RegionState::Frozen ||
            tick > m_tick) {
            return false;
        }
        found->second.last_ticked = tick;
        return true;
    }
    using EnergyAges = std::map<RegionKey, std::uint64_t>;
    [[nodiscard]] const EnergyAges& energy_ages() const noexcept {
        return m_energyAges;
    }
    // Missing register returns false without changing age.
    bool energy_age(const RegionKey& key, std::uint64_t& age) const noexcept;
    // Ages are durable even at zero energy. Both setters refuse unknown owners,
    // ages >= WorldClock::kTickLimit and owner counts the file cap cannot encode,
    // without changing any register.
    bool set_energy_age(const RegionKey& key, std::uint64_t age);
    bool set_energy_ages(const EnergyAges& ages);
    // Prepare sparse consumer registers without copying records or unchanged ages.
    // Preparation can allocate/refuse; publication only transfers prepared nodes and IDs.
    // An optional candidate cursor reserves IDs against the combined envelope capacity.
    bool prepare_energy_work(std::span<const std::pair<RegionKey, std::uint64_t>> ages,
                             std::span<const RegionWork> work,
                             std::optional<std::uint64_t> next_id = std::nullopt);
    // Requires a successful preparation with no intervening ledger mutation.
    void commit_energy_work() noexcept;
    [[nodiscard]] std::size_t energy_publication_growths() const noexcept;
    [[nodiscard]] std::size_t energy_publication_age_visits() const noexcept;
    void reset_energy_ages() noexcept {
        m_energyAges.clear();
    }
    // Finite, and -2^24 <= x,z < 2^24 (exactly -2^24 is valid). y must be finite.
    [[nodiscard]] static bool valid_anchor(const Vec3& position) noexcept;
    // Non-throwing form: returns false and leaves the anchor untouched when invalid.
    bool try_set_local_anchor(const Vec3& walking_feet) noexcept;
    // Raises only the validation ceiling to the clock tick (never lowers it, never
    // touches the canonical tick or any record). Used after a scheduler fault.
    void acknowledge_world_clock(const WorldClock& clock) noexcept;
    void set_local_anchor(const Vec3& walking_feet);
    // Existing records remain writable; new records must fit with every retained extension.
    [[nodiscard]] bool can_activate(RegionKey key) const;
    // Activate and wake a consumer-owned region without a persistent terrain edit.
    // The consumer must retain it through the scheduler's ownership probe.
    void activate_owned(RegionKey key, const WorldClock& clock);
    // Stage a bounded, sorted unique owner set without waking existing records. New
    // records start at tick(), with no historical resume window. Empty input discards
    // pending adoption. Register preparation reserves the combined envelope capacity.
    // Refusal leaves both live records and the previous preparation unchanged.
    bool prepare_owner_adoption(std::span<const RegionKey> owners);
    // Publish prepared owners only after successful register preparation, on the same
    // owner thread. Transfers preallocated nodes; existing records stay untouched.
    void commit_owner_adoption() noexcept;
    // Wake an edited owner without publishing foliage completion.
    void mark_edited(RegionKey key, const WorldClock& clock);
    // Only call after foliage materialization completes. Publishes its exclusive
    // completion stamp (including tick zero), and advances last_ticked and last_edit.
    // Validation/capacity/allocation failure leaves all live registers unchanged.
    // Thaw immediately so this stamp remains encodable; retain frozen_at until
    // the remaining resume consumers acknowledge their historical window.
    void mark_materialized_edit(RegionKey key, const WorldClock& clock);
    // Stage completion stamps for the foliage windows that publish at clock.tick(), without
    // touching any live register. Owners must be known, thawed records. Throws
    // std::invalid_argument for an unknown/frozen owner or an unrepresentable tick and
    // std::length_error when the stamps cannot be encoded. An empty span discards any
    // earlier preparation. Refusal leaves every live register unchanged.
    void prepare_foliage_completions(std::span<const RegionKey> owners, const WorldClock& clock);
    // Publish the prepared stamps by transferring preallocated nodes. Retains the stamps
    // after the resume acknowledgement; eviction drops them with their record.
    void commit_foliage_completions() noexcept;
    // Exclusive foliage completion evidence: only the persisted register. Matching
    // last_edit/last_ticked stamps are ordinary edits and never count, including in ledgers
    // written before the register existed (no earlier writer ever materialized a window).
    [[nodiscard]] std::optional<std::uint64_t> foliage_completion(RegionKey key) const noexcept {
        const auto found = m_foliageCompletions.find(key);
        if (found == m_foliageCompletions.end())
            return std::nullopt;
        return found->second;
    }
    // Wakes an existing Frozen record whose authority changed; never creates or alters others.
    void wake_frozen(RegionKey key) noexcept;
    void pin(RegionKey key, bool pinned, const WorldClock& clock);
    void set_populated(RegionKey key, bool populated);
    // Sorted, unique owner keys. Admit new regions without refreshing proximity
    // or waking existing frozen records. Only the last departure clears a bit.
    void replace_population(std::span<const RegionKey> previous,
                            std::span<const RegionKey> current);
    void set_water_cursor(RegionKey key, std::uint64_t cursor);
    void mark_saved(const WorldClock& clock);
    // Completed consumer work produced at tick(), consumed once by schedule(tick()+1).
    // Every successful consumer tick replaces this register, including an empty tick.
    void publish_completed_work(std::span<const RegionWork> work);
    void clear_completed_work() noexcept {
        m_completedWork.clear();
    }
    [[nodiscard]] const std::map<RegionKey, std::uint64_t>& completed_work() const {
        return m_completedWork;
    }
    // An accepted partial save may have an older ledger than its clock. Raise
    // only the validation ceiling on load; never run catch-up, alter any region
    // record, or move the canonical tick that the hash projection reads.
    void restore_clock(const WorldClock& clock);
    [[nodiscard]] static RegionKey region_at(const Vec3& position);
    // Shared proximity rule for scheduler visits and authoritative consumers.
    [[nodiscard]] static ActivationRegions activation_regions(const Vec3& anchor);
    [[nodiscard]] static std::uint32_t phase(RegionKey key, std::uint8_t shift);
    [[nodiscard]] static RegionResumeWindow resume_window(RegionKey key,
                                                          std::uint64_t frozen_at,
                                                          const WorldClock& clock,
                                                          std::uint64_t system_cap);
    // Inputs are complete for this host tick. Duplicate work entries are summed
    // before any decision; unknown regions and repeated/backward ticks refuse.
    // nullopt uses the local single-player anchor; an explicit empty span visits nothing.
    // due lists only records that survive this tick's retention, in scheduler order.
    // The result is retained until the next schedule call; copy it to retain a snapshot.
    const RegionSchedule&
    schedule(const WorldClock&,
             std::optional<std::span<const Vec3>> replicated_anchors = std::nullopt,
             std::span<const RegionWork> work = {},
             const DurableDigest& durable_digest = {},
             const OwnershipProbe& owned = {});
    // The retained runtime result supports rollback even if copying schedule()
    // to a consumer throws. Null before scheduling; valid until the next call.
    [[nodiscard]] const RegionSchedule* last_schedule() const noexcept;
    // Runtime delta for consumers preparing the next tick before schedule() runs.
    // Only committed additions appear here. A successful schedule consumes the delta.
    [[nodiscard]] std::span<const RegionKey> owners_since_schedule() const noexcept {
        return m_ownersSinceSchedule;
    }
    // Const diagnostic: cumulative comparisons maintaining runtime priority order.
    // An unchanged rank/proximity/membership adds zero; never persisted or hashed.
    [[nodiscard]] std::uint64_t priority_comparisons() const noexcept;
    // The session derives this runtime switch from its bound game policy before scheduling.
    static constexpr std::size_t kActivationBudget = 8;
    void collect_activations(bool enabled) noexcept {
        m_collectActivations = enabled;
    }
    [[nodiscard]] bool population_decided(RegionKey key) const {
        return m_populationHistory.contains(key);
    }
    // Publish the event only once the decision and proposed cursor fit. The callback
    // must only enqueue, never dispatch or mutate the ledger.
    void
    commit_activation(RegionKey key, std::uint64_t next_id, const std::function<void()>& enqueue);

    // V4 adds type 3 between projection and owner extensions. A bound
    // identity survives extinction and cannot be replaced by another policy.
    [[nodiscard]] bool bind_creature_content(std::string_view content);
    [[nodiscard]] const std::string& creature_content() const {
        return m_creatureContent;
    }
    [[nodiscard]] bool needs_frozen_projection_adoption() const noexcept {
        return !m_legacyFrozenDigests.empty();
    }
    // Cold adoption only. Resolve every missing stamp before mutating any record.
    void adopt_frozen_projection(const DurableDigest& digest);
    [[nodiscard]] std::string canonical_bytes() const;
    // Throws std::length_error if the envelope would exceed kMaxFileBytes.
    [[nodiscard]] std::string encode() const;
    // Transactional decode: refuses without modifying out. No IO or migration.
    static bool decode(std::string_view bytes, ActiveRegionLedger& out, std::string& error);

private:
    void swap(ActiveRegionLedger& other) noexcept;
    void reserve_owner_additions(std::size_t count);
    ActiveRegionRecord& activate(RegionKey key, const WorldClock& clock);
    void visit(const Vec3& anchor, const WorldClock& clock, RegionRejections& rejected);
    std::string payload(bool observational) const;
    // True when any record has been frozen (now or in the past).
    bool any_frozen_history() const;
    bool inspect_frozen_history(const ActiveRegionRecord& record) noexcept;
    // Whether the combined envelope fits kMaxFileBytes with the proposed owner counts.
    // Omitted completed/foliage owners and the allocator flag retain current registers.
    bool encodable_with_counts(std::size_t energy_owners,
                               std::size_t water_debts,
                               std::optional<std::size_t> completed_owners = std::nullopt,
                               bool allocator_advanced = false,
                               std::optional<std::size_t> record_count = std::nullopt,
                               std::optional<std::size_t> foliage_owners = std::nullopt) const;
    struct ScheduleScratch;
    std::shared_ptr<ScheduleScratch> m_scheduleScratch;
    std::vector<RegionKey> m_ownersSinceSchedule;
    struct EnergyPublication;
    // Derived scratch for sparse transactional energy publication.
    std::shared_ptr<EnergyPublication> m_energyPublication;
    std::map<RegionKey, std::uint64_t> m_completedWork;
    std::map<RegionKey, std::uint64_t> m_foliageCompletions;
    EnergyAges m_energyAges;
    WaterDebts m_waterDebts;
    RegionSchedulerConfig m_config;
    std::map<RegionKey, ActiveRegionRecord> m_records;
    // Preserve the v1 envelope until every retained legacy digest is refreshed or evicted.
    // This bookkeeping is excluded from the canonical projection.
    std::set<RegionKey> m_legacyFrozenDigests;
    // Derived accounting only; never encoded or hashed. At most kMaxRegions histories.
    std::size_t m_frozenHistoryCount = 0;
    std::uint64_t m_capacityRecordVisits = 0;
    std::optional<Vec3> m_localAnchor;
    std::uint64_t m_tick = 0;
    std::uint64_t m_headerTick = 0;
    std::uint64_t m_nextPersistentId = 1;
    std::string m_creatureContent;
    // V4 type 8. A completed decision outlives its scheduler record. True means a
    // subsequent activation is still awaiting delivery into the ordered event queue.
    std::map<RegionKey, bool> m_populationHistory;
    bool m_collectActivations = false;
    void append_population(std::string& bytes) const;
    [[nodiscard]] std::size_t creature_extension_bytes() const {
        const auto history = m_populationHistory.size();
        return (m_creatureContent.empty() ? 0u : 6u + kCreatureContentBytes) +
               (history == 0 ? 0u : 10u + 9u * history);
    }
};

} // namespace Luminumbra::world
