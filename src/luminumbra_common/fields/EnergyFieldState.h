#pragma once

// The window/catch-up/phase contract below describes the legacy path. Active
// regions use the separate regional APIs: per-cell owners, durable ARL4 ages,
// sealed common-phase borders and observational serialization, with no catch-up.
//

// the STATEFUL energy-field layer — the persistent half of
// the engine's emissive scalar field. The re-derivable half (AetherFieldSystem)
// is a pure function of (seed, tick, origin); THIS layer holds gameplay-caused
// deposits (input-history hysteresis, the RimWorld-pollution class) that persist,
// decay, and diffuse deterministically.
//
// TRUTH DOMAIN (-2): integer fixed-point ONLY. Cells are uint16 raw units
// (kEnergyRawPerUnit raw = 1 gameplay unit); every kernel op is integer
// multiply/shift/add — NO float exists anywhere on this path, so the state is
// bit-deterministic across runs, builds, and machines.
//
// WORLD-ANCHORED SPARSE PAGES (-9): unlike the re-derivable field's
// region-anchored scrolling grid (scrolling is free for a pure function), the
// stateful truth is keyed by WORLD cell coordinates in sparse 16x16-cell pages
// (an ordered std::map — NEVER an unordered container on a sim path). Only the
// ACTIVE WINDOW (kEnergyWindowCells^2 cells, page-aligned, anchored by the
// caller from replicated sim input — never camera state) ticks. Pages outside
// it are FROZEN with their last-touched cadence step; when a page re-enters the
// window it receives CATCH-UP DECAY as the SEQUENTIAL per-step multiply-shift
// loop (pow-by-squaring truncates once instead of per step and is NOT bit-equal).
// The window edge is SEALED: no outflow crosses it, and
// the truncating-outflow kernel keeps the residue in the source cell, so the
// total is conserved exactly (proving signal d).
//
// KERNEL (pinned; changing ANY constant = deliberate world_hash bump when the
// owning flag is ON):
//   deposits  — every tick, TWO-PHASE: gather (emitter_id, cell, amount) then
//               sort by (cell, channel, emitter_id) and apply with saturation
//               (/ ordering law); clipped raw is returned for the
//               conservation accounting (proving signal a2).
//   decay     — v' = (v * (2^kEnergyDecayShift - kEnergyDecayD)) >> kEnergyDecayShift
//               every kEnergyCadenceTicks ticks; floor division guarantees the
//               value reaches EXACTLY 0 (no epsilon tail).
//   diffusion — kEnergyDiffuseIterations double-buffered gather sweeps on the
//               same cadence; per-neighbour outflow (v >> kEnergyDiffuseShift)
//               truncates, residue stays in the source — number-conserving by
//               construction, and the post-sweep cell provably fits uint16
//               (keep >= 12/16 v + inflow <= 4 * (65535 >> 4) == 65535).
//
// SUB-HASH (-3): CanonicalBytes emits the "aether_state:v1:" tagged
// canonical byte string over the ENTIRE nonzero page set (paged-out cells and
// their epochs INCLUDED — two sessions with equal windows but different
// paged-out state MUST differ; proving signal e), or the EMPTY string when no
// nonzero cell exists (additive empty-neutral). The caller (GameSession) wraps
// it in StableChecksum, mirroring the scent/plant sub-hash seam.
//
// PERSISTENCE (-4): SerializeRecord NORMALIZES first (catch-up decay
// brings every page current) then writes a version-tagged record carrying the
// channel count and the cadence PHASE; DeserializeRecord rebases last-touched
// state onto the loaded tick base and restores the phase, so a save/load
// mid-cycle resumes bit-exactly (proving signal c). Absent record == all zeros.
//
// Seed-offset registry (append-only): +38 energy-field-state (RE-CHARTERED from
// the stale +35, which PhotoFilters owns; +28 light-tools, +36 germination also
// taken — grep-verified 2026-07-05). The layer has NO RNG; the offset is
// recorded for collision-avoidance only and intentionally never consumed
// (the PhotoScoring +24 / PhotoFilters +35 precedent).

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "../world/ActiveRegionLedger.h"

namespace luminumbra::fields {

inline constexpr const char* kEnergyFieldStateSchema = "luminumbra.fields.energy_field_state.v1";

// Reserved seed-stream offset (registry:... germination+36, season+37,
// energy-field-state+38). Recorded for collision-avoidance; never consumed.
inline constexpr std::uint64_t kEnergyFieldSeedOffset = 38ull;

// PINNED geometry. Cell size mirrors the re-derivable field so both halves
// sample the same 24 m grid identity; the active window is page-aligned.
inline constexpr int kEnergyPageCells = 16;   // cells per page side
inline constexpr int kEnergyWindowCells = 64; // active window side (4x4 pages)
inline constexpr int kEnergyRawPerUnit = 256; // raw units per gameplay unit

// PINNED kernel constants (frozen; deliberate-bump surface when ON).
inline constexpr std::uint64_t kEnergyCadenceTicks = 8ull;
inline constexpr int kEnergyDiffuseIterations = 4;
inline constexpr unsigned kEnergyDiffuseShift = 4; // outflow = v >> 4 per side
inline constexpr unsigned kEnergyDecayShift = 10;  // v' = v*(1024-d) >> 10
inline constexpr unsigned kEnergyDecayD = 8;       // ~0.78% per cadence step

// Named compatibility limits (issue #584). Previously unbounded writers now
// refuse above 4096 pages or 16 channels (the session uses two). Readers admit
// twice the page maximum; the channel policy remains 16 to bound page allocation.
inline constexpr int kEnergyRecordChannels = 16;
inline constexpr std::size_t kEnergyWritePages = 4096;
inline constexpr std::size_t kEnergyReadPages = 2 * kEnergyWritePages;
// Worst writer: 10-byte header; each page has a 26-byte coordinate line and
// 4096 cells, each with space + colon + five value digits (7 bytes). Indices
// 0..4095 need 10 + 90*2 + 900*3 + 3096*4 digits. Reader bytes are exactly 2x.
inline constexpr std::size_t kEnergyWriteRecordBytes =
    10 +
    kEnergyWritePages * (26 + 256 * kEnergyRecordChannels * 7 + 10 + 90 * 2 + 900 * 3 + 3096 * 4);
inline constexpr std::size_t kEnergyReadRecordBytes = 2 * kEnergyWriteRecordBytes;

class EnergyFieldState {
public:
    using RegionKey = Luminumbra::world::RegionKey;
    using RegionRecords = std::map<RegionKey, Luminumbra::world::ActiveRegionRecord>;
    using EnergyAges = Luminumbra::world::ActiveRegionLedger::EnergyAges;
    // Preserve every legacy reader page/channel combination through regional saves.
    static constexpr std::size_t kMaxRegionalRecordBytes = kEnergyReadRecordBytes;
    static constexpr std::size_t kMaxRegionalValueBytes = std::size_t{64} * 1024 * 1024;
    static constexpr std::size_t kMaxRegionalDeposits = (std::size_t{16} * 1024 * 1024) / 32;
    struct RegionalResult {
        EnergyAges ages;
        // page_updates counts distinct (owner, physical page) actually processed;
        // border work is charged to both owners, even outside the interior due set.
        std::vector<Luminumbra::world::RegionWork> work;
        std::uint64_t clipped_raw = 0;
        // Physical buffer counts for diagnostics; only potentially participating pages are staged.
        std::size_t staged_pages = 0;
        std::size_t diffusion_pages = 0;
    };
    // channels >= 1. v1 ships single-channel;  constructs with 2
    // (Lumin/Umbra polarity) — the record header carries the count either way.
    explicit EnergyFieldState(int channels = 1);

    [[nodiscard]] int channels() const noexcept {
        return m_channels;
    }

    // Anchor the active window. cx/cz are WORLD CELL coordinates (the caller
    // quantizes a world position by the shared 24 m cell size, from replicated
    // sim input only). The window origin snaps to page boundaries so pages are
    // never split across the seam.
    void SetAnchorCell(int cx, int cz);

    //  of the deposit path: gather. Applied (sorted, saturating) by the
    // next Tick. Deposits landing OUTSIDE the active window are DROPPED and
    // counted as clipped (only the window ticks; emitters are participant-gated
    // to it — the Factorio inactive-chunk rule).
    void
    QueueDeposit(std::uint64_t emitter_id, int cx, int cz, int channel, std::uint32_t amount_raw);

    // Enabled admission: valid world cell/channel, and a deterministic bounded
    // pending buffer (32 bytes per deposit). False leaves the buffer untouched.
    [[nodiscard]] static bool
    ValidRegionalTarget(int cx, int cz, int channel, int channels) noexcept;
    bool QueueRegionalDeposit(
        std::uint64_t emitter_id, int cx, int cz, int channel, std::uint32_t amount_raw);

    struct RegionalDeposit {
        std::uint64_t emitter_id = 0;
        int cx = 0, cz = 0, channel = 0;
        // Wide input permits overflow refusal before narrowing to the pending format.
        std::uint64_t amount = 0;
    };
    // A batch may use the whole pending budget, so dense rosters that fit the live queue
    // still gather in one atomic call; staging and validation remain bounded by it.
    static constexpr std::size_t kMaxRegionalBatchDeposits = kMaxRegionalDeposits;
    // All-or-nothing admission against the existing pending capacity. Every cell
    // must have an Active/Reduced ledger owner with valid cadence metadata.
    // Zero amounts are validated but consume no pending slots. Empty batches are
    // neutral. Refusal or allocation failure preserves prior pending input.
    bool QueueRegionalDeposits(std::span<const RegionalDeposit> deposits,
                               const RegionRecords& records);
    // Remaining slots for a separately staged emitter batch; legacy over-cap input has none.
    [[nodiscard]] std::size_t regional_deposit_capacity() const noexcept {
        return m_pending.size() < kMaxRegionalDeposits ? kMaxRegionalDeposits - m_pending.size()
                                                       : 0;
    }

    // Const diagnostic for queued input before the next field step. Out-of-range
    // queries are empty; inspection allocates nothing and never changes field state.
    [[nodiscard]] std::optional<RegionalDeposit> pending_deposit(std::size_t index) const {
        if (index >= m_pending.size()) {
            return std::nullopt;
        }
        const auto& deposit = m_pending[index];
        int cx = 0, cz = 0;
        UnpackCellKey(deposit.cell_key, cx, cz);
        return RegionalDeposit{deposit.emitter_id, cx, cz, deposit.channel, deposit.amount};
    }

    // Advance to `tick`: catch-up any page re-entering the window, apply the
    // sorted deposit buffer, then (on the cadence, honouring the persisted
    // phase) decay + diffuse the window with sealed edges. Returns the raw
    // amount CLIPPED this tick (saturation + out-of-window drops) for the
    // conservation accounting (proving signal a2).
    std::uint64_t Tick(std::uint64_t tick);

    // Independent enabled path. due must be unique, ascending and nonfrozen.
    // Each due owner advances age once, including owners with no energy. An absent
    // age starts at zero. Refusal (invalid input/age overflow/capacity) changes
    // neither this object, its pending deposits nor out. No absolute-time catchup.
    // Deposits for non-due targets are clipped; admitted deposits can create pages.
    // Diffusion is sealed toward absent pages/owners and frozen owners. Four
    // double-buffered sweeps run on intrinsic fires and eligible common borders.
    bool TickRegional(std::uint64_t tick,
                      const RegionRecords& records,
                      std::span<const RegionKey> due,
                      const EnergyAges& ages,
                      RegionalResult& out);
    // Ledger mutation and decode enforce valid record metadata. A raw map has no
    // revision or mutation boundary, so the overload above uses full record scans.
    bool TickRegional(std::uint64_t tick,
                      const Luminumbra::world::ActiveRegionLedger& ledger,
                      std::span<const RegionKey> due,
                      const EnergyAges& ages,
                      RegionalResult& out);
    // Reusable transaction for the complete scheduler due set. Its buffers grow only
    // when participating work grows; a projected tick rolls back until committed.
    class RegionalTick {
    public:
        RegionalTick();
        ~RegionalTick();
        RegionalTick(const RegionalTick&) = delete;
        RegionalTick& operator=(const RegionalTick&) = delete;
        EnergyFieldState& deposits(int channels);
        void rollback() noexcept;
        void commit() noexcept;
        [[nodiscard]] std::span<const std::pair<RegionKey, std::uint64_t>> ages() const;
        [[nodiscard]] std::span<const Luminumbra::world::RegionWork> work() const;
        [[nodiscard]] std::size_t participating_pages() const;
        // Includes a cold full validation as well as journal page copies.
        [[nodiscard]] std::size_t visited_pages() const;
        [[nodiscard]] std::size_t storage_growths() const;

    private:
        friend class EnergyFieldState;
        struct Storage;
        std::unique_ptr<Storage> m_storage;
    };
    // The ledger and values must have passed joint admission; the scheduler
    // retains energy-owned records and supplies every scheduled owner.
    bool BeginRegionalTick(std::uint64_t tick,
                           const Luminumbra::world::ActiveRegionLedger& ledger,
                           std::span<const RegionKey> complete_due,
                           RegionalTick& transaction);

    [[nodiscard]] static RegionKey OwnerOfCell(int cx, int cz) noexcept;
    [[nodiscard]] bool OwnsRegion(const RegionKey& key) const;
    // Stored values only; ages are projected by ARL4. No legacy page epochs.
    [[nodiscard]] std::string CanonicalRegionalBytes() const;
    [[nodiscard]] std::string RegionBytes(const RegionKey& key) const;
    // Empty layer => absent record (empty string). Nonempty EFS1 header has 0
    // in the legacy phase slot, since all regional cadence lives in ARL4.
    // An incompatible/oversized legacy object throws length_error, never absence.
    [[nodiscard]] std::string SerializeRegionalRecord() const;
    // Present records only: EFS1 needs nonzero pages; EFS2 is exactly an empty
    // nondefault channel count ("EFS2 <channels> 0\n", channels in [1,64] except 2).
    // Empty/noncanonical inputs refuse atomically. EFS2 never changes ledger ages.
    bool DeserializeRegionalRecord(const std::string& record);
    // Admission only: translate a legacy next-fire offset into durable owner ages,
    // including empty owners, before regional stepping starts. The caller stages both objects;
    // a refusal may change those candidates and must never publish them.
    bool MigrateLegacyCadence(Luminumbra::world::ActiveRegionLedger& ledger,
                              const Luminumbra::world::WorldClock& clock,
                              const Luminumbra::Vec3& anchor);
    // Validate the jointly staged EFS/ARL snapshot before exposing it to consumers.
    [[nodiscard]] bool ValidateRegionalOwners(const RegionRecords& records,
                                              const EnergyAges& ages) const;

    // Point read at world cell coords (any page, frozen or active; 0 when the
    // cell/page does not exist). Frozen pages are read AS STORED — catch-up
    // happens on window re-entry, not on read (reads must not mutate).
    [[nodiscard]] std::uint16_t at_cell(int cx, int cz, int channel = 0) const;

    // Sum of every cell across every page (test/accounting aid).
    [[nodiscard]] std::uint64_t total_raw() const;

    // The "aether_state:v1:" canonical byte string over the whole nonzero page
    // set, or "" when all-zero. The caller applies StableChecksum.
    [[nodiscard]] std::string CanonicalBytes() const;

    // Persistence (-4). Serialize normalizes (catch-up to save_tick's
    // cadence step) then emits the record; Deserialize replaces this object's
    // state, rebasing onto load_tick_base and restoring the cadence phase.
    // Throws length_error without mutation on a compatibility-limit refusal.
    [[nodiscard]] std::string SerializeRecord(std::uint64_t save_tick);
    // Lexical admission performs no allocation and runs before any page construction.
    // Canonical admission retains the reader page range without invoking the writer.
    [[nodiscard]] static bool AdmitRecord(const std::string& record, bool canonical = false);
    bool DeserializeRecord(const std::string& record, std::uint64_t load_tick_base);

    // Restore an absent record on an absolute clock without replaying empty history.
    // Keeps the channel layout and anchor, and clears pages and queued deposits.
    void ResetEmptyAtTick(std::uint64_t tick);

    // Diagnostics.
    [[nodiscard]] std::size_t page_count() const noexcept {
        return m_pages.size();
    }
    [[nodiscard]] std::uint64_t fires_completed() const noexcept {
        return m_fires_completed;
    }
    [[nodiscard]] std::uint64_t next_fire_tick() const noexcept {
        return m_next_fire_tick;
    }

private:
    friend struct EnergyFieldStateTestAccess;

    // Derived only from one page's stored values; never serialized or hashed. A 384 m
    // physical page overlaps at most four 512 m owners. Writers invalidate before editing.
    struct RegionalPageFacts {
        std::size_t record_bytes = 0;
        std::array<RegionKey, 4> owners{};
        std::size_t owner_count = 0;
        bool valid = false;
        bool any = false;
    };
    struct Page {
        [[nodiscard]] const RegionalPageFacts& regional_facts(std::int64_t key, int channels) const;
        [[nodiscard]] bool all_zero() const noexcept;

    private:
        friend class EnergyFieldState;
        friend struct EnergyFieldStateTestAccess;
        // cell-major, channel-interleaved: values[(lz*kEnergyPageCells+lx)*channels+ch]
        std::vector<std::uint16_t> values;
        std::uint64_t last_step = 0; // cadence step this page was last current at
        mutable std::optional<RegionalPageFacts> regional_summary;
    };

    struct PendingDeposit {
        std::int64_t cell_key = 0;
        int channel = 0;
        std::uint64_t emitter_id = 0;
        std::uint32_t amount = 0;
    };

    // Derived, unsaved snapshot facts. Owner counts allow records/ages to change
    // without a page walk; empty keys retain the full validation's removal order.
    // Legacy writers, queues and restore clear this; regional ticks maintain it.
    struct RegionalValidation {
        std::map<RegionKey, std::size_t> owner_pages;
        // Corner counts index every owner intersecting a nonempty physical page,
        // including zero-valued cells that may participate in a common border.
        std::map<RegionKey, std::size_t> border_owners;
        std::vector<std::int64_t> empty_pages;
        std::uint64_t record_bytes = 0;
    };

    [[nodiscard]] static std::int64_t PackPageKey(int px, int pz) noexcept;
    [[nodiscard]] static std::int64_t PackCellKey(int cx, int cz) noexcept;
    static void UnpackCellKey(std::int64_t key, int& cx, int& cz) noexcept;
    [[nodiscard]] static std::array<RegionKey, 4> RegionalPageOwners(std::int64_t key) noexcept;
    [[nodiscard]] std::set<RegionKey>
    RegionalBorderCandidates(std::uint64_t tick,
                             const RegionRecords& records,
                             std::span<const RegionKey> due,
                             const EnergyFieldState& staged) const;

    [[nodiscard]] bool InWindow(int cx, int cz) const noexcept;

    // Sequential per-step decay of one value over `steps` cadence steps
    // (bit-equal to the in-window path; early-exits at 0).
    [[nodiscard]] static std::uint16_t DecaySteps(std::uint16_t v, std::uint64_t steps) noexcept;

    Page& EnsurePage(int px, int pz);
    void CatchUpWindowPages();
    std::uint64_t ApplyDeposits();
    void DecayAndDiffuseWindow();
    void StampWindowPages();
    void DropZeroPages();
    void NormalizeAllPages();

    [[nodiscard]] bool RegionalRecordFits(const EnergyFieldState* replacements = nullptr) const;
    [[nodiscard]] bool ValidateRegionalPages(const RegionRecords& records,
                                             const EnergyAges& ages) const;
    bool TickRegionalImpl(std::uint64_t tick,
                          const RegionRecords& records,
                          std::span<const RegionKey> due,
                          const EnergyAges& ages,
                          RegionalResult& out,
                          bool ledger_validated);

    bool PrepareRegionalTick(std::uint64_t tick,
                             const Luminumbra::world::ActiveRegionLedger& ledger,
                             std::span<const RegionKey> due,
                             RegionalTick::Storage& storage);
    bool DiffuseRegionalTick(std::uint64_t tick,
                             const RegionRecords& records,
                             RegionalTick::Storage& storage);
    bool ProjectRegionalTick(const Luminumbra::world::ActiveRegionLedger& ledger,
                             RegionalTick::Storage& storage);

    int m_channels = 1;
    // Window origin in world cell coords, page-aligned. Valid once anchored.
    int m_window_ox = 0;
    int m_window_oz = 0;
    bool m_anchored = false;
    // Cadence bookkeeping. `m_fires_completed` is a RELATIVE counter (pages
    // stamp against it; ages in the sub-hash/record are differences, never
    // absolute ticks), and `m_next_fire_tick` is the absolute tick of the next
    // decay+diffusion firing — the quantity the save record's "remaining"
    // rebases across the load-resets-tick-to-zero boundary (-4).
    std::uint64_t m_fires_completed = 0;
    std::uint64_t m_next_fire_tick = kEnergyCadenceTicks;
    std::map<std::int64_t, Page> m_pages; // ORDERED — deterministic iteration
    std::vector<PendingDeposit> m_pending;
    mutable std::optional<RegionalValidation> m_regional_validation;
    // Queueing invalidates the generic mutation marker, but not stored page facts.
    // The session transaction can reuse this index until an actual page writer runs.
    mutable std::optional<RegionalValidation> m_regional_queued_validation;
};

} // namespace luminumbra::fields
