#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <glm/glm.hpp>
#include <map>
#include <optional>
#include <vector>

namespace Luminumbra::world {

// One-metre world cell key for simulated ground traces, canonically ordered by (z, x).
struct TraceCellKey {
    std::int32_t x = 0;
    std::int32_t z = 0;

    [[nodiscard]] std::strong_ordering operator<=>(const TraceCellKey& other) const noexcept {
        if (z != other.z) {
            return z <=> other.z;
        }
        return x <=> other.x;
    }
    [[nodiscard]] bool operator==(const TraceCellKey& other) const noexcept = default;
};

// Compact trace provenance class for gameplay tracking queries.
enum class TraceActorKind : std::uint8_t {
    None = 0,
    Player = 1,
    Creature = 2,
    Road = 3,
    Fire = 4,
    Blood = 5
};

inline constexpr std::uint8_t kMaxTraceActorKind = static_cast<std::uint8_t>(TraceActorKind::Blood);

// Authoritative state of one active trace cell. Coordinates, heights and travel
// headings are stored as exact integers so saves, hashes and tracking queries stay
// deterministic across platforms and replays.
struct SimulatedTraceCell {
    std::int32_t height_mm = 0;
    std::uint8_t flags = 0;
    TraceActorKind actor = TraceActorKind::None;
    std::int16_t dir_x_milli = 0;
    std::int16_t dir_z_milli = 0;
    std::uint64_t last_stamp_tick = 0;
    std::uint64_t burn_expiry_tick = 0;
    // Runtime-only replication revision (monotonic per cell; excluded from canonical save bytes).
    std::uint32_t revision = 0;

    [[nodiscard]] bool same_state(const SimulatedTraceCell& other) const noexcept {
        return height_mm == other.height_mm && flags == other.flags && actor == other.actor &&
               dir_x_milli == other.dir_x_milli && dir_z_milli == other.dir_z_milli &&
               last_stamp_tick == other.last_stamp_tick &&
               burn_expiry_tick == other.burn_expiry_tick;
    }
    [[nodiscard]] bool operator==(const SimulatedTraceCell& other) const noexcept = default;
};

// Result of a gameplay tracking query (usable by AI trackers and player tracking sense).
struct TraceTrackSample {
    TraceCellKey cell{};
    std::int32_t height_mm = 0;
    std::uint8_t flags = 0;
    TraceActorKind actor = TraceActorKind::None;
    std::uint64_t stamp_tick = 0;
    std::uint64_t age_ticks = 0;
    // 1000 = stamped this tick; 0 = at or past max_age_ticks.
    std::uint16_t freshness_milli = 0;
    std::int16_t dir_x_milli = 0;
    std::int16_t dir_z_milli = 0;
    std::uint64_t burn_expiry_tick = 0;

    [[nodiscard]] bool has_direction() const noexcept {
        return dir_x_milli != 0 || dir_z_milli != 0;
    }
    [[nodiscard]] glm::vec2 direction() const noexcept {
        return glm::vec2(static_cast<float>(dir_x_milli) * 0.001f,
                         static_cast<float>(dir_z_milli) * 0.001f);
    }
    [[nodiscard]] float freshness() const noexcept {
        return static_cast<float>(freshness_milli) * 0.001f;
    }
    [[nodiscard]] std::uint8_t path_wear() const noexcept {
        return static_cast<std::uint8_t>(flags & 0x07u);
    }
    [[nodiscard]] bool has_scorch() const noexcept {
        return (flags & 0x08u) != 0;
    }
    [[nodiscard]] bool has_spill() const noexcept {
        return (flags & 0x10u) != 0;
    }
    [[nodiscard]] bool operator==(const TraceTrackSample& other) const noexcept = default;
};

// Filter parameters for spatial tracking queries.
struct TraceQueryFilter {
    std::uint8_t required_flags_mask = 0; // If non-zero, cell must match at least one bit.
    std::optional<TraceActorKind> actor_filter;
    std::uint64_t max_age_ticks = 18'000;
    std::uint16_t min_freshness_milli = 0;
    std::int32_t height_tolerance_mm = 1'500;
    std::size_t max_results = 64;
};

// Bounded, deterministic, server-owned simulated ground trace field covering
// trample/path wear, scorch/burn marks (with regrowth expiry) and spills/blood.
// Empty by default: worlds without stamped traces store zero cells, emit zero
// persistence/hash bytes and send zero replication frames.
class SimulatedTraceField {
public:
    static constexpr std::size_t kMaxCells = 65'536;
    static constexpr std::int32_t kMaxAbsCoord = 524'287;
    static constexpr std::int32_t kMaxAbsHeightMm = 65'500'000;
    static constexpr std::int32_t kHeightToleranceMm = 1'500;
    static constexpr std::uint8_t kPathWearMask = 0x07u;
    static constexpr std::uint8_t kMaxPathWear = 4u;
    static constexpr std::uint8_t kScorchBit = 0x08u;
    static constexpr std::uint8_t kSpillBit = 0x10u;
    static constexpr std::uint8_t kValidFlagsMask = 0x1Fu;
    static constexpr std::uint64_t kDefaultRegrowthTicks = 900;
    static constexpr std::uint64_t kDefaultTrackMaxAgeTicks = 18'000;
    // Tracks and spills disappear on multiples of this many ticks, so when they go depends only
    // on the tick and not on when a copy of the world was made.
    static constexpr std::uint64_t kFadeStepTicks = 300;
    // Cells a full field gives up at once to make room.
    static constexpr std::size_t kEvictionBatch = 4'096;
    static constexpr std::size_t kMaxChangeLog = 4'096;
    static constexpr std::int32_t kMaxQueryRadiusCells = 32;
    static constexpr std::size_t kMaxQueryResults = 256;

    [[nodiscard]] static bool valid_key(TraceCellKey key) noexcept;
    [[nodiscard]] static bool valid_cell_state(const SimulatedTraceCell& cell) noexcept;
    [[nodiscard]] static bool
    world_to_cell(glm::vec3 at, TraceCellKey& out_key, std::int32_t& out_height_mm) noexcept;
    static void quantize_direction(glm::vec3 travel_dir,
                                   std::int16_t& out_dx_milli,
                                   std::int16_t& out_dz_milli) noexcept;
    [[nodiscard]] static std::uint16_t
    compute_freshness_milli(std::uint64_t age_ticks, std::uint64_t max_age_ticks) noexcept;

    [[nodiscard]] bool empty() const noexcept {
        return m_cells.empty();
    }
    [[nodiscard]] std::size_t cell_count() const noexcept {
        return m_cells.size();
    }
    [[nodiscard]] std::uint64_t generation() const noexcept {
        return m_generation;
    }
    [[nodiscard]] const std::map<TraceCellKey, SimulatedTraceCell>& cells() const noexcept {
        return m_cells;
    }
    // Cells touched since `generation`, oldest first and possibly repeated. Empty optional: the
    // history does not reach back that far and the reader has to look at every cell.
    [[nodiscard]] std::optional<std::vector<TraceCellKey>>
    changes_since(std::uint64_t generation) const;
    [[nodiscard]] const SimulatedTraceCell* find_cell(TraceCellKey key) const noexcept;
    [[nodiscard]] bool equivalent_state(const SimulatedTraceField& other) const noexcept;

    // Server-authoritative stamp operations. Reject non-finite or out-of-range inputs.
    // A full field forgets its oldest tracks first; roads and live scorch stay. It refuses a new
    // cell only when nothing can go.
    bool seed_road(glm::vec3 at, std::uint64_t tick = 0);
    bool stamp_step(glm::vec3 at,
                    glm::vec3 travel_dir,
                    std::uint64_t tick,
                    TraceActorKind actor = TraceActorKind::Player);
    bool stamp_burn(glm::vec3 at, std::uint64_t tick, std::uint64_t duration_ticks = 0);
    bool stamp_spill(glm::vec3 at,
                     std::uint64_t tick,
                     glm::vec3 travel_dir = glm::vec3{0.0f},
                     TraceActorKind actor = TraceActorKind::Blood);

    // Direct bounded mutation for validated persistence decode and replication apply.
    bool upsert_cell(TraceCellKey key, const SimulatedTraceCell& cell);
    bool erase_cell(TraceCellKey key);

    // Advances burn regrowth and track age up to `current_tick`, clearing expired scorch bits,
    // tracks and spills older than kDefaultTrackMaxAgeTicks (not roads), and removing cells that
    // carry no remaining trace channels. Returns the number of cells that changed.
    std::size_t advance(std::uint64_t current_tick);
    void clear();

    // Instantaneous flags at `at` (excluding scorch already expired at `current_tick`).
    [[nodiscard]] std::uint8_t sample_flags(glm::vec3 at,
                                            std::uint64_t current_tick) const noexcept;

    // Gameplay tracking queries (deterministic across server, reload, client and replay).
    [[nodiscard]] std::optional<TraceTrackSample>
    query_track(glm::vec3 at,
                std::uint64_t current_tick,
                std::uint64_t max_age_ticks = kDefaultTrackMaxAgeTicks) const;

    [[nodiscard]] std::vector<TraceTrackSample>
    query_tracks_in_radius(glm::vec3 center,
                           std::int32_t radius_cells,
                           std::uint64_t current_tick,
                           const TraceQueryFilter& filter = {}) const;

    [[nodiscard]] std::optional<TraceTrackSample>
    find_freshest_track(glm::vec3 center,
                        std::int32_t radius_cells,
                        std::uint64_t current_tick,
                        const TraceQueryFilter& filter = {}) const;

    [[nodiscard]] std::optional<glm::vec2>
    follow_trail_direction(glm::vec3 center,
                           std::int32_t radius_cells,
                           std::uint64_t current_tick,
                           const TraceQueryFilter& filter = {}) const;

private:
    SimulatedTraceCell* prepare_cell_for_stamp(TraceCellKey key, std::int32_t height_mm);
    bool evict_oldest();
    void touched(TraceCellKey key);
    // Tick at which the cell next loses a channel.
    static std::uint64_t next_change(const SimulatedTraceCell& cell) noexcept;
    static std::uint64_t fade_tick(const SimulatedTraceCell& cell) noexcept;
    static std::uint32_t next_revision(std::uint32_t current) noexcept;
    static std::uint8_t effective_flags(const SimulatedTraceCell& cell,
                                        std::uint64_t current_tick) noexcept;
    static TraceTrackSample make_sample(TraceCellKey key,
                                        const SimulatedTraceCell& cell,
                                        std::uint8_t active_flags,
                                        std::uint64_t current_tick,
                                        std::uint64_t max_age_ticks) noexcept;

    std::map<TraceCellKey, SimulatedTraceCell> m_cells;
    std::uint64_t m_generation = 0;
    // Runtime only. One key per generation, ending at m_generation.
    std::deque<TraceCellKey> m_changes;
    // Runtime only. No cell changes by itself before this tick.
    std::uint64_t m_next_change = 0;
};

} // namespace Luminumbra::world
