#include "SimulatedTraceField.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Luminumbra::world {
namespace {

constexpr std::int64_t kMaxDirSqMilli = 1'010'000;

std::int32_t AbsDiffI32(std::int32_t a, std::int32_t b) noexcept {
    const std::int64_t diff = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
    const std::int64_t mag = diff < 0 ? -diff : diff;
    return static_cast<std::int32_t>(
        std::min<std::int64_t>(mag, std::numeric_limits<std::int32_t>::max()));
}

std::uint64_t SaturatingAdd(std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
    return a > limit - b ? limit : a + b;
}

} // namespace

bool SimulatedTraceField::valid_key(TraceCellKey key) noexcept {
    return key.x >= -kMaxAbsCoord && key.x <= kMaxAbsCoord && key.z >= -kMaxAbsCoord &&
           key.z <= kMaxAbsCoord;
}

bool SimulatedTraceField::valid_cell_state(const SimulatedTraceCell& cell) noexcept {
    if (cell.height_mm < -kMaxAbsHeightMm || cell.height_mm > kMaxAbsHeightMm) {
        return false;
    }
    if (cell.flags == 0 || (cell.flags & ~kValidFlagsMask) != 0) {
        return false;
    }
    if ((cell.flags & kPathWearMask) > kMaxPathWear) {
        return false;
    }
    if (static_cast<std::uint8_t>(cell.actor) > kMaxTraceActorKind) {
        return false;
    }
    if (cell.dir_x_milli < -1000 || cell.dir_x_milli > 1000 || cell.dir_z_milli < -1000 ||
        cell.dir_z_milli > 1000) {
        return false;
    }
    const std::int64_t dir_sq = static_cast<std::int64_t>(cell.dir_x_milli) * cell.dir_x_milli +
                                static_cast<std::int64_t>(cell.dir_z_milli) * cell.dir_z_milli;
    if (dir_sq > kMaxDirSqMilli) {
        return false;
    }
    const bool scorched = (cell.flags & kScorchBit) != 0;
    if (scorched != (cell.burn_expiry_tick != 0)) {
        return false;
    }
    return true;
}

bool SimulatedTraceField::world_to_cell(glm::vec3 at,
                                        TraceCellKey& out_key,
                                        std::int32_t& out_height_mm) noexcept {
    if (!std::isfinite(at.x) || !std::isfinite(at.y) || !std::isfinite(at.z)) {
        return false;
    }
    const double fx = std::floor(static_cast<double>(at.x));
    const double fz = std::floor(static_cast<double>(at.z));
    const double scaled_y = static_cast<double>(at.y) * 1000.0;
    if (fx < static_cast<double>(-kMaxAbsCoord) || fx > static_cast<double>(kMaxAbsCoord) ||
        fz < static_cast<double>(-kMaxAbsCoord) || fz > static_cast<double>(kMaxAbsCoord) ||
        scaled_y < static_cast<double>(-kMaxAbsHeightMm) - 0.5 ||
        scaled_y > static_cast<double>(kMaxAbsHeightMm) + 0.5) {
        return false;
    }
    const long long hy = std::llround(scaled_y);
    if (hy < -kMaxAbsHeightMm || hy > kMaxAbsHeightMm) {
        return false;
    }
    out_key = TraceCellKey{static_cast<std::int32_t>(fx), static_cast<std::int32_t>(fz)};
    out_height_mm = static_cast<std::int32_t>(hy);
    return true;
}

void SimulatedTraceField::quantize_direction(glm::vec3 travel_dir,
                                             std::int16_t& out_dx_milli,
                                             std::int16_t& out_dz_milli) noexcept {
    out_dx_milli = 0;
    out_dz_milli = 0;
    if (!std::isfinite(travel_dir.x) || !std::isfinite(travel_dir.z)) {
        return;
    }
    const double dx = static_cast<double>(travel_dir.x);
    const double dz = static_cast<double>(travel_dir.z);
    const double length = std::hypot(dx, dz);
    if (length < 1.0e-4) {
        return;
    }
    const long long qx = std::llround((dx / length) * 1000.0);
    const long long qz = std::llround((dz / length) * 1000.0);
    out_dx_milli = static_cast<std::int16_t>(std::clamp<long long>(qx, -1000, 1000));
    out_dz_milli = static_cast<std::int16_t>(std::clamp<long long>(qz, -1000, 1000));
}

std::uint16_t SimulatedTraceField::compute_freshness_milli(std::uint64_t age_ticks,
                                                           std::uint64_t max_age_ticks) noexcept {
    if (max_age_ticks == 0) {
        return age_ticks == 0 ? 1000u : 0u;
    }
    if (age_ticks >= max_age_ticks) {
        return 0u;
    }
    const std::uint64_t remaining = max_age_ticks - age_ticks;
    // Avoid u64 overflow for very large max_age_ticks while preserving exactness for typical spans.
    if (remaining <= std::numeric_limits<std::uint64_t>::max() / 1000ull) {
        return static_cast<std::uint16_t>((remaining * 1000ull) / max_age_ticks);
    }
    const double ratio = static_cast<double>(remaining) / static_cast<double>(max_age_ticks);
    return static_cast<std::uint16_t>(std::clamp<long long>(std::llround(ratio * 1000.0), 0, 1000));
}

const SimulatedTraceCell* SimulatedTraceField::find_cell(TraceCellKey key) const noexcept {
    const auto it = m_cells.find(key);
    return it == m_cells.end() ? nullptr : &it->second;
}

bool SimulatedTraceField::equivalent_state(const SimulatedTraceField& other) const noexcept {
    if (m_cells.size() != other.m_cells.size()) {
        return false;
    }
    auto lhs = m_cells.begin();
    auto rhs = other.m_cells.begin();
    for (; lhs != m_cells.end(); ++lhs, ++rhs) {
        if (lhs->first != rhs->first || !lhs->second.same_state(rhs->second)) {
            return false;
        }
    }
    return true;
}

std::uint32_t SimulatedTraceField::next_revision(std::uint32_t current) noexcept {
    return current == std::numeric_limits<std::uint32_t>::max() ? 1u : current + 1u;
}

SimulatedTraceCell* SimulatedTraceField::prepare_cell_for_stamp(TraceCellKey key,
                                                                std::int32_t height_mm) {
    auto it = m_cells.find(key);
    if (it == m_cells.end()) {
        if (m_cells.size() >= kMaxCells && !evict_oldest()) {
            return nullptr;
        }
        auto [inserted, ok] = m_cells.emplace(key, SimulatedTraceCell{.height_mm = height_mm});
        (void)ok;
        return &inserted->second;
    }
    if (AbsDiffI32(it->second.height_mm, height_mm) > kHeightToleranceMm) {
        const std::uint32_t prior_rev = it->second.revision;
        it->second = SimulatedTraceCell{.height_mm = height_mm, .revision = prior_rev};
    }
    return &it->second;
}

bool SimulatedTraceField::seed_road(glm::vec3 at, std::uint64_t tick) {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return false;
    }
    SimulatedTraceCell* cell = prepare_cell_for_stamp(key, height_mm);
    if (!cell) {
        return false;
    }
    const SimulatedTraceCell before = *cell;
    cell->flags = static_cast<std::uint8_t>((cell->flags & ~kPathWearMask) | kMaxPathWear);
    if (cell->actor == TraceActorKind::None) {
        cell->actor = TraceActorKind::Road;
    }
    if (tick > cell->last_stamp_tick) {
        cell->last_stamp_tick = tick;
    }
    if (!cell->same_state(before) || cell->revision == 0) {
        cell->revision = next_revision(cell->revision);
        touched(key);
    }
    return true;
}

bool SimulatedTraceField::stamp_step(glm::vec3 at,
                                     glm::vec3 travel_dir,
                                     std::uint64_t tick,
                                     TraceActorKind actor) {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return false;
    }
    if (static_cast<std::uint8_t>(actor) > kMaxTraceActorKind) {
        return false;
    }
    SimulatedTraceCell* cell = prepare_cell_for_stamp(key, height_mm);
    if (!cell) {
        return false;
    }
    const SimulatedTraceCell before = *cell;
    const std::uint8_t current_wear = static_cast<std::uint8_t>(cell->flags & kPathWearMask);
    const std::uint8_t next_wear =
        static_cast<std::uint8_t>(std::min<unsigned>(kMaxPathWear, current_wear + 1u));
    cell->flags = static_cast<std::uint8_t>((cell->flags & ~kPathWearMask) | next_wear);
    // A road stays a road, however many walk on it.
    if (cell->actor != TraceActorKind::Road) {
        cell->actor = actor == TraceActorKind::None ? TraceActorKind::Player : actor;
    }
    std::int16_t dx_milli = 0;
    std::int16_t dz_milli = 0;
    quantize_direction(travel_dir, dx_milli, dz_milli);
    if (dx_milli != 0 || dz_milli != 0) {
        cell->dir_x_milli = dx_milli;
        cell->dir_z_milli = dz_milli;
    }
    cell->last_stamp_tick = tick;
    if (!cell->same_state(before) || cell->revision == 0) {
        cell->revision = next_revision(cell->revision);
        touched(key);
    }
    return true;
}

bool SimulatedTraceField::stamp_burn(glm::vec3 at,
                                     std::uint64_t tick,
                                     std::uint64_t duration_ticks) {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return false;
    }
    SimulatedTraceCell* cell = prepare_cell_for_stamp(key, height_mm);
    if (!cell) {
        return false;
    }
    const SimulatedTraceCell before = *cell;
    cell->flags = static_cast<std::uint8_t>(cell->flags | kScorchBit);
    const std::uint64_t total_span = SaturatingAdd(duration_ticks, kDefaultRegrowthTicks);
    const std::uint64_t expiry = SaturatingAdd(tick, total_span);
    cell->burn_expiry_tick = expiry == 0 ? 1u : expiry;
    if (cell->actor == TraceActorKind::None) {
        cell->actor = TraceActorKind::Fire;
    }
    cell->last_stamp_tick = tick;
    if (!cell->same_state(before) || cell->revision == 0) {
        cell->revision = next_revision(cell->revision);
        touched(key);
    }
    return true;
}

bool SimulatedTraceField::stamp_spill(glm::vec3 at,
                                      std::uint64_t tick,
                                      glm::vec3 travel_dir,
                                      TraceActorKind actor) {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return false;
    }
    if (static_cast<std::uint8_t>(actor) > kMaxTraceActorKind) {
        return false;
    }
    SimulatedTraceCell* cell = prepare_cell_for_stamp(key, height_mm);
    if (!cell) {
        return false;
    }
    const SimulatedTraceCell before = *cell;
    cell->flags = static_cast<std::uint8_t>(cell->flags | kSpillBit);
    if (cell->actor != TraceActorKind::Road) {
        cell->actor = actor == TraceActorKind::None ? TraceActorKind::Blood : actor;
    }
    std::int16_t dx_milli = 0;
    std::int16_t dz_milli = 0;
    quantize_direction(travel_dir, dx_milli, dz_milli);
    if (dx_milli != 0 || dz_milli != 0) {
        cell->dir_x_milli = dx_milli;
        cell->dir_z_milli = dz_milli;
    }
    cell->last_stamp_tick = tick;
    if (!cell->same_state(before) || cell->revision == 0) {
        cell->revision = next_revision(cell->revision);
        touched(key);
    }
    return true;
}

bool SimulatedTraceField::upsert_cell(TraceCellKey key, const SimulatedTraceCell& cell) {
    if (!valid_key(key) || !valid_cell_state(cell)) {
        return false;
    }
    auto it = m_cells.find(key);
    if (it == m_cells.end()) {
        if (m_cells.size() >= kMaxCells) {
            return false;
        }
        SimulatedTraceCell stored = cell;
        if (stored.revision == 0) {
            stored.revision = 1u;
        }
        m_cells.emplace(key, stored);
        touched(key);
        return true;
    }
    SimulatedTraceCell stored = cell;
    if (stored.revision == 0) {
        stored.revision = it->second.same_state(stored) ? it->second.revision
                                                        : next_revision(it->second.revision);
    }
    if (it->second != stored) {
        it->second = stored;
        touched(key);
    }
    return true;
}

bool SimulatedTraceField::erase_cell(TraceCellKey key) {
    const auto it = m_cells.find(key);
    if (it == m_cells.end()) {
        return false;
    }
    m_cells.erase(it);
    touched(key);
    return true;
}

std::uint64_t SimulatedTraceField::fade_tick(const SimulatedTraceCell& cell) noexcept {
    constexpr auto kNever = std::numeric_limits<std::uint64_t>::max();
    const unsigned fading =
        cell.actor == TraceActorKind::Road ? kSpillBit : kPathWearMask | kSpillBit;
    if ((cell.flags & fading) == 0) {
        return kNever;
    }
    const auto due = SaturatingAdd(cell.last_stamp_tick, kDefaultTrackMaxAgeTicks);
    const auto late = due % kFadeStepTicks;
    return late == 0 ? due : SaturatingAdd(due, kFadeStepTicks - late);
}

std::uint64_t SimulatedTraceField::next_change(const SimulatedTraceCell& cell) noexcept {
    const auto fade = fade_tick(cell);
    return (cell.flags & kScorchBit) != 0 ? std::min(fade, cell.burn_expiry_tick) : fade;
}

void SimulatedTraceField::touched(TraceCellKey key) {
    ++m_generation;
    m_changes.push_back(key);
    if (m_changes.size() > kMaxChangeLog) {
        m_changes.pop_front();
    }
    if (const auto* cell = find_cell(key)) {
        m_next_change = std::min(m_next_change, next_change(*cell));
    }
}

std::optional<std::vector<TraceCellKey>>
SimulatedTraceField::changes_since(std::uint64_t generation) const {
    if (generation > m_generation || m_generation - generation > m_changes.size()) {
        return std::nullopt;
    }
    const auto count = static_cast<std::ptrdiff_t>(m_generation - generation);
    return std::vector<TraceCellKey>(m_changes.end() - count, m_changes.end());
}

bool SimulatedTraceField::evict_oldest() {
    std::vector<std::pair<std::uint64_t, TraceCellKey>> old;
    for (const auto& [key, cell] : m_cells) {
        if (cell.actor != TraceActorKind::Road && (cell.flags & kScorchBit) == 0) {
            old.emplace_back(cell.last_stamp_tick, key);
        }
    }
    if (old.empty()) {
        return false;
    }
    const auto count = std::min(old.size(), kEvictionBatch);
    std::nth_element(
        old.begin(), old.begin() + static_cast<std::ptrdiff_t>(count - 1), old.end());
    old.resize(count);
    std::sort(old.begin(), old.end());
    for (const auto& entry : old) {
        erase_cell(entry.second);
    }
    return true;
}

std::size_t SimulatedTraceField::advance(std::uint64_t current_tick) {
    if (m_cells.empty() || current_tick < m_next_change) {
        return 0;
    }
    std::size_t changed = 0;
    std::uint64_t next = std::numeric_limits<std::uint64_t>::max();
    for (auto it = m_cells.begin(); it != m_cells.end();) {
        const TraceCellKey key = it->first;
        SimulatedTraceCell& cell = it->second;
        const auto before = cell.flags;
        if ((cell.flags & kScorchBit) != 0 && cell.burn_expiry_tick <= current_tick) {
            cell.flags = static_cast<std::uint8_t>(cell.flags & ~kScorchBit);
            cell.burn_expiry_tick = 0;
        }
        if (fade_tick(cell) <= current_tick) {
            const unsigned kept =
                cell.actor == TraceActorKind::Road ? kScorchBit | kPathWearMask : kScorchBit;
            cell.flags = static_cast<std::uint8_t>(cell.flags & kept);
        }
        if (cell.flags != before) {
            ++changed;
            if (cell.flags == 0) {
                it = m_cells.erase(it);
                touched(key);
                continue;
            }
            cell.revision = next_revision(cell.revision);
            touched(key);
        }
        next = std::min(next, next_change(cell));
        ++it;
    }
    m_next_change = next;
    return changed;
}

void SimulatedTraceField::clear() {
    if (m_cells.empty()) {
        return;
    }
    m_cells.clear();
    m_changes.clear();
    ++m_generation;
}

std::uint8_t SimulatedTraceField::effective_flags(const SimulatedTraceCell& cell,
                                                  std::uint64_t current_tick) noexcept {
    std::uint8_t active = cell.flags;
    if ((active & kScorchBit) != 0 && cell.burn_expiry_tick <= current_tick) {
        active = static_cast<std::uint8_t>(active & ~kScorchBit);
    }
    return active;
}

TraceTrackSample SimulatedTraceField::make_sample(TraceCellKey key,
                                                  const SimulatedTraceCell& cell,
                                                  std::uint8_t active_flags,
                                                  std::uint64_t current_tick,
                                                  std::uint64_t max_age_ticks) noexcept {
    const std::uint64_t age =
        current_tick >= cell.last_stamp_tick ? current_tick - cell.last_stamp_tick : 0u;
    return TraceTrackSample{
        .cell = key,
        .height_mm = cell.height_mm,
        .flags = active_flags,
        .actor = cell.actor,
        .stamp_tick = cell.last_stamp_tick,
        .age_ticks = age,
        .freshness_milli = compute_freshness_milli(age, max_age_ticks),
        .dir_x_milli = cell.dir_x_milli,
        .dir_z_milli = cell.dir_z_milli,
        .burn_expiry_tick = (active_flags & kScorchBit) != 0 ? cell.burn_expiry_tick : 0u,
    };
}

std::uint8_t SimulatedTraceField::sample_flags(glm::vec3 at,
                                               std::uint64_t current_tick) const noexcept {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return 0;
    }
    const SimulatedTraceCell* cell = find_cell(key);
    if (!cell || AbsDiffI32(cell->height_mm, height_mm) > kHeightToleranceMm) {
        return 0;
    }
    return effective_flags(*cell, current_tick);
}

std::optional<TraceTrackSample> SimulatedTraceField::query_track(
    glm::vec3 at, std::uint64_t current_tick, std::uint64_t max_age_ticks) const {
    TraceCellKey key{};
    std::int32_t height_mm = 0;
    if (!world_to_cell(at, key, height_mm)) {
        return std::nullopt;
    }
    const SimulatedTraceCell* cell = find_cell(key);
    if (!cell || AbsDiffI32(cell->height_mm, height_mm) > kHeightToleranceMm) {
        return std::nullopt;
    }
    const std::uint8_t active = effective_flags(*cell, current_tick);
    if (active == 0) {
        return std::nullopt;
    }
    return make_sample(key, *cell, active, current_tick, max_age_ticks);
}

std::vector<TraceTrackSample>
SimulatedTraceField::query_tracks_in_radius(glm::vec3 center,
                                            std::int32_t radius_cells,
                                            std::uint64_t current_tick,
                                            const TraceQueryFilter& filter) const {
    std::vector<TraceTrackSample> results;
    if (m_cells.empty() || radius_cells < 0 || filter.max_results == 0 ||
        filter.height_tolerance_mm < 0) {
        return results;
    }
    TraceCellKey origin{};
    std::int32_t origin_height_mm = 0;
    if (!world_to_cell(center, origin, origin_height_mm)) {
        return results;
    }
    const std::int32_t clamped_radius = std::min(radius_cells, kMaxQueryRadiusCells);
    const std::int64_t radius_sq =
        static_cast<std::int64_t>(clamped_radius) * static_cast<std::int64_t>(clamped_radius);
    const std::int32_t min_x = static_cast<std::int32_t>(std::max<std::int64_t>(
        -kMaxAbsCoord, static_cast<std::int64_t>(origin.x) - clamped_radius));
    const std::int32_t max_x = static_cast<std::int32_t>(
        std::min<std::int64_t>(kMaxAbsCoord, static_cast<std::int64_t>(origin.x) + clamped_radius));
    const std::int32_t min_z = static_cast<std::int32_t>(std::max<std::int64_t>(
        -kMaxAbsCoord, static_cast<std::int64_t>(origin.z) - clamped_radius));
    const std::int32_t max_z = static_cast<std::int32_t>(
        std::min<std::int64_t>(kMaxAbsCoord, static_cast<std::int64_t>(origin.z) + clamped_radius));

    struct RankedSample {
        TraceTrackSample sample;
        std::int64_t dist_sq = 0;
    };
    std::vector<RankedSample> ranked;
    const auto begin_it = m_cells.lower_bound(TraceCellKey{min_x, min_z});
    const auto end_it = m_cells.upper_bound(TraceCellKey{max_x, max_z});
    for (auto it = begin_it; it != end_it; ++it) {
        const TraceCellKey key = it->first;
        if (key.x < min_x || key.x > max_x) {
            continue;
        }
        const std::int64_t dx = static_cast<std::int64_t>(key.x) - origin.x;
        const std::int64_t dz = static_cast<std::int64_t>(key.z) - origin.z;
        const std::int64_t dist_sq = dx * dx + dz * dz;
        if (dist_sq > radius_sq) {
            continue;
        }
        const SimulatedTraceCell& cell = it->second;
        if (AbsDiffI32(cell.height_mm, origin_height_mm) > filter.height_tolerance_mm) {
            continue;
        }
        const std::uint8_t active = effective_flags(cell, current_tick);
        if (active == 0) {
            continue;
        }
        if (filter.required_flags_mask != 0 && (active & filter.required_flags_mask) == 0) {
            continue;
        }
        if (filter.actor_filter.has_value() && cell.actor != *filter.actor_filter) {
            continue;
        }
        const TraceTrackSample sample =
            make_sample(key, cell, active, current_tick, filter.max_age_ticks);
        if (sample.freshness_milli < filter.min_freshness_milli) {
            continue;
        }
        ranked.push_back(RankedSample{.sample = sample, .dist_sq = dist_sq});
    }

    std::sort(ranked.begin(), ranked.end(), [](const RankedSample& lhs, const RankedSample& rhs) {
        if (lhs.sample.freshness_milli != rhs.sample.freshness_milli) {
            return lhs.sample.freshness_milli > rhs.sample.freshness_milli;
        }
        if (lhs.sample.age_ticks != rhs.sample.age_ticks) {
            return lhs.sample.age_ticks < rhs.sample.age_ticks;
        }
        if (lhs.dist_sq != rhs.dist_sq) {
            return lhs.dist_sq < rhs.dist_sq;
        }
        return lhs.sample.cell < rhs.sample.cell;
    });

    const std::size_t cap = std::min(filter.max_results, kMaxQueryResults);
    const std::size_t count = std::min(ranked.size(), cap);
    results.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        results.push_back(ranked[i].sample);
    }
    return results;
}

std::optional<TraceTrackSample>
SimulatedTraceField::find_freshest_track(glm::vec3 center,
                                         std::int32_t radius_cells,
                                         std::uint64_t current_tick,
                                         const TraceQueryFilter& filter) const {
    TraceQueryFilter single = filter;
    single.max_results = 1;
    const auto matches = query_tracks_in_radius(center, radius_cells, current_tick, single);
    if (matches.empty()) {
        return std::nullopt;
    }
    return matches.front();
}

std::optional<glm::vec2>
SimulatedTraceField::follow_trail_direction(glm::vec3 center,
                                            std::int32_t radius_cells,
                                            std::uint64_t current_tick,
                                            const TraceQueryFilter& filter) const {
    const auto tracks = query_tracks_in_radius(center, radius_cells, current_tick, filter);
    if (tracks.empty()) {
        return std::nullopt;
    }
    // Primary: freshness-weighted sum of explicit directional stamps (deterministic integer sums).
    std::int64_t sum_x = 0;
    std::int64_t sum_z = 0;
    for (const auto& track : tracks) {
        if (!track.has_direction()) {
            continue;
        }
        const std::int64_t weight = static_cast<std::int64_t>(track.freshness_milli) + 1;
        sum_x += static_cast<std::int64_t>(track.dir_x_milli) * weight;
        sum_z += static_cast<std::int64_t>(track.dir_z_milli) * weight;
    }
    if (sum_x != 0 || sum_z != 0) {
        const double length = std::hypot(static_cast<double>(sum_x), static_cast<double>(sum_z));
        if (length > 0.0) {
            return glm::vec2(static_cast<float>(static_cast<double>(sum_x) / length),
                             static_cast<float>(static_cast<double>(sum_z) / length));
        }
    }
    // Fallback: displacement from oldest to newest track in the radius when stamps lack heading.
    const auto& newest = tracks.front();
    const auto& oldest = tracks.back();
    if (newest.stamp_tick > oldest.stamp_tick) {
        const double dx = static_cast<double>(newest.cell.x - oldest.cell.x);
        const double dz = static_cast<double>(newest.cell.z - oldest.cell.z);
        const double length = std::hypot(dx, dz);
        if (length > 0.0) {
            return glm::vec2(static_cast<float>(dx / length), static_cast<float>(dz / length));
        }
    }
    return std::nullopt;
}

} // namespace Luminumbra::world
