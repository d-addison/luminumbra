#include "FieldPageState.h"

#include "../world/ActiveRegionLedger.h"
#include "../world/WorldClock.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {

using CellList = std::vector<std::pair<std::int32_t, std::int32_t>>;
using PageMap = std::map<FieldPageKey, FieldPage>;

constexpr std::int64_t kCellMm = FieldPageState::kCellMm;
constexpr std::int64_t kHalfCellMm = kCellMm / 2;
constexpr std::int64_t kRegionMm = 512'000;
constexpr std::int64_t kPageSpan = FieldPageState::kPageCells;
constexpr std::int64_t kMinCellIndex = FieldPageState::kMinCell;
constexpr std::int64_t kMaxCellIndex = FieldPageState::kMaxCell;

// FPG1: v2 exact sparse cells; v3 adds compact scent floor blocks (section 8).
// Magic/version/channel mask/section count, ascending typed sections, FNV footer.
constexpr const char* kMagic = "FPG1";
constexpr std::uint64_t kFormatVersion = 2;
constexpr std::uint64_t kChannelCount = 5;
constexpr std::uint64_t kChannelMask = 31;
constexpr std::size_t kHeaderBytes = 12;
constexpr std::size_t kFooterBytes = 8;
// key (i32 x, i32 z) + 4 x u64 mask + 5 x 256 x u16 cells.
constexpr std::size_t kPageKeyBytes = 8;
constexpr std::size_t kMaskBytes = 32;
constexpr std::size_t kPageBytes =
    kPageKeyBytes + kMaskBytes + std::size_t{2} * 5 * FieldPage::kCells;
constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

static_assert(FieldPageState::kChannels == static_cast<int>(kChannelCount));
static_assert(kPageBytes == 2600);
// A cell's page and its bit / slot position inside that page.
struct CellSlot {
    FieldPageKey key;
    std::size_t index = 0;
};

struct CellRange {
    std::int64_t lo = 0;
    std::int64_t hi = -1;
};

std::int64_t FloorDiv(std::int64_t value, std::int64_t divisor) {
    std::int64_t quotient = value / divisor;
    if (value % divisor != 0 && value < 0) {
        --quotient;
    }
    return quotient;
}

// Rounds toward +infinity for a positive divisor.
std::int64_t CeilDiv(std::int64_t value, std::int64_t divisor) {
    return -FloorDiv(-value, divisor);
}

std::int32_t RegionAxisOfCell(std::int32_t cell) {
    const std::int64_t centre = static_cast<std::int64_t>(cell) * kCellMm + kHalfCellMm;
    return static_cast<std::int32_t>(FloorDiv(centre, kRegionMm));
}

// Cells on one axis whose centre lies in [region * 512 m, (region + 1) * 512 m), intersected with
// the valid cell range. Endpoints are intersected, never clamped independently.
CellRange AxisCellRange(std::int32_t region) {
    const std::int64_t start = static_cast<std::int64_t>(region) * kRegionMm;
    const std::int64_t raw_lo = CeilDiv(start - kHalfCellMm, kCellMm);
    const std::int64_t raw_hi = CeilDiv(start + kRegionMm - kHalfCellMm, kCellMm) - 1;
    return CellRange{std::max(raw_lo, kMinCellIndex), std::min(raw_hi, kMaxCellIndex)};
}

CellSlot CellSlotOf(std::int32_t cell_x, std::int32_t cell_z) {
    const std::int64_t x = cell_x;
    const std::int64_t z = cell_z;
    const std::int64_t page_x = FloorDiv(x, kPageSpan);
    const std::int64_t page_z = FloorDiv(z, kPageSpan);
    const std::int64_t local_x = x - page_x * kPageSpan;
    const std::int64_t local_z = z - page_z * kPageSpan;
    CellSlot slot;
    slot.key = FieldPageKey{static_cast<std::int32_t>(page_x), static_cast<std::int32_t>(page_z)};
    slot.index = static_cast<std::size_t>(local_z * kPageSpan + local_x);
    return slot;
}

bool CellBit(const FieldPage& page, std::size_t index) {
    return ((page.mask[index / 64] >> (index % 64)) & 1U) != 0;
}

// True when `update` has initialized every cell that `live` has.
bool CoversMask(const FieldPage& update, const FieldPage& live) {
    return std::equal(live.mask.begin(),
                      live.mask.end(),
                      update.mask.begin(),
                      [](std::uint64_t have, std::uint64_t next) { return (have & ~next) == 0; });
}

void SetCellBit(FieldPage& page, std::size_t index) {
    page.mask[index / 64] |= std::uint64_t{1} << (index % 64);
}

const FieldPage* InitializedPage(const PageMap& pages, const CellSlot& slot) {
    const auto found = pages.find(slot.key);
    if (found == pages.end() || !CellBit(found->second, slot.index)) {
        return nullptr;
    }
    return &found->second;
}

struct ScheduledOwner {
    RegionKey key;
    bool eligible = false, due = false;
    std::uint8_t cadence_shift = 0;
    std::uint64_t work = 0;
};

std::array<RegionKey, 4> ScheduledOwnerCorners(FieldPageKey key) {
    const auto x = key.x * FieldPageState::kPageCells;
    const auto z = key.z * FieldPageState::kPageCells;
    // Include the right/lower edge neighbours. These 17 cell centres span less than
    // one region on each axis, so at most four owners cover the entire rectangle.
    return {FieldPageState::region_of_cell(x, z),
            FieldPageState::region_of_cell(x + FieldPageState::kPageCells, z),
            FieldPageState::region_of_cell(x, z + FieldPageState::kPageCells),
            FieldPageState::region_of_cell(x + FieldPageState::kPageCells,
                                           z + FieldPageState::kPageCells)};
}

struct ScheduledPageOwners {
    RegionKey first;
    std::array<ScheduledOwner*, 4> entries;
    // First page-local column / row owned by the second region (17 = none, the edge included).
    std::size_t split_x = FieldPageState::kPageCells + 1;
    std::size_t split_z = FieldPageState::kPageCells + 1;

    ScheduledOwner& at(std::size_t local_x, std::size_t local_z) const {
        return *entries[(local_x >= split_x ? 1u : 0u) + (local_z >= split_z ? 2u : 0u)];
    }
};

std::size_t ScheduledSplit(std::int32_t page, std::int32_t first_region) {
    std::size_t local = 0;
    while (local <= FieldPageState::kPageCells &&
           RegionAxisOfCell(page * FieldPageState::kPageCells + static_cast<std::int32_t>(local)) ==
               first_region) {
        ++local;
    }
    return local;
}

// One sealed input page, in ascending key order.
struct SealedPage {
    FieldPageKey key;
    const FieldPage* page = nullptr;
};

class ScheduledOwnerMemo {
public:
    ScheduledOwnerMemo(std::span<const SealedPage> previous,
                       const std::map<RegionKey, ActiveRegionRecord>& records,
                       std::span<const RegionKey> due) {
        // At most four entries per participating page (pages are capped by kMaxPages).
        // Check the multiplication against the vector's element limit before allocating.
        if (previous.size() > m_entries.max_size() / 4) {
            throw std::length_error("Scheduled field owner capacity exceeded");
        }
        m_entries.reserve(previous.size() * 4);
        for (const auto& sealed : previous) {
            for (const auto owner : ScheduledOwnerCorners(sealed.key)) {
                m_entries.push_back(ScheduledOwner{.key = owner});
            }
        }
        std::sort(m_entries.begin(), m_entries.end(), [](const auto& left, const auto& right) {
            return left.key < right.key;
        });
        m_entries.erase(
            std::unique(m_entries.begin(),
                        m_entries.end(),
                        [](const auto& left, const auto& right) { return left.key == right.key; }),
            m_entries.end());
        std::vector<RegionKey> due_keys(due.begin(), due.end());
        std::sort(due_keys.begin(), due_keys.end());
        for (auto& entry : m_entries) {
            const auto found = records.find(entry.key);
            entry.eligible = found != records.end() && found->second.state != RegionState::Frozen;
            entry.due = std::binary_search(due_keys.begin(), due_keys.end(), entry.key);
            if (entry.eligible) {
                entry.cadence_shift = found->second.cadence_shift;
            }
        }
    }

    ScheduledPageOwners page_owners(FieldPageKey key) {
        const auto corners = ScheduledOwnerCorners(key);
        ScheduledPageOwners result{.first = corners.front(),
                                   .entries = {},
                                   .split_x = ScheduledSplit(key.x, corners.front().x),
                                   .split_z = ScheduledSplit(key.z, corners.front().z)};
        for (std::size_t i = 0; i < corners.size(); ++i) {
            result.entries[i] = &*std::lower_bound(
                m_entries.begin(),
                m_entries.end(),
                corners[i],
                [](const auto& entry, RegionKey owner) { return entry.key < owner; });
        }
        return result;
    }

    std::map<RegionKey, std::uint64_t> work() const {
        std::map<RegionKey, std::uint64_t> result;
        for (const auto& entry : m_entries) {
            if (entry.work != 0) {
                result.emplace_hint(result.end(), entry.key, entry.work);
            }
        }
        return result;
    }

private:
    std::vector<ScheduledOwner> m_entries;
};

// Seek lazily so an absent, unwritten page still does not throw. Each participating
// page advances at most 16 nodes before a tree seek; sparse standalone calls must
// not scan unrelated resident pages between participants.
FieldPage& ScheduledPage(PageMap& pages, PageMap::iterator& cursor, FieldPageKey key) {
    for (int skipped = 0;
         cursor != pages.end() && cursor->first < key && skipped < FieldPageState::kPageCells;
         ++skipped) {
        ++cursor;
    }
    if (cursor != pages.end() && cursor->first < key) {
        cursor = pages.lower_bound(key);
    }
    if (cursor == pages.end() || cursor->first != key) {
        throw std::out_of_range("Scheduled field page missing");
    }
    return cursor->second;
}

std::uint64_t Fin(std::uint64_t value) {
    std::uint64_t z = value + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

inline std::int64_t WeatherSmooth(std::int64_t fraction) {
    return (((fraction * fraction) >> 16) * ((3LL << 16) - 2 * fraction)) >> 16;
}

inline std::int64_t WeatherLerp(std::int64_t a, std::int64_t b, std::int64_t weight) {
    return a + (((b - a) * weight) >> 16);
}

inline std::uint16_t WeatherWord(int channel, std::int64_t value) {
    const auto stretched =
        std::clamp(32768 + (value - 32768) * 2, std::int64_t{0}, std::int64_t{65535});
    if (channel < 2) {
        // 53/96 of the previous wind scale gives a ground-speed median near 6 m/s.
        const auto wind =
            std::clamp(((stretched - 32768) * 53) >> 8, std::int64_t{-32768}, std::int64_t{32767});
        return static_cast<std::uint16_t>(static_cast<std::int16_t>(wind));
    }
    return static_cast<std::uint16_t>(stretched);
}

std::array<std::int64_t, 4> WeatherCorners(std::uint64_t prefix,
                                           std::int64_t x,
                                           std::int64_t z,
                                           std::uint64_t time_node,
                                           std::int64_t weight) {
    std::array<std::int64_t, 4> corners{};
    for (int dz = 0; dz < 2; ++dz) {
        for (int dx = 0; dx < 2; ++dx) {
            const auto x_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(x + dx));
            const auto z_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(z + dz));
            const auto spatial = Fin(Fin(prefix ^ x_bits) ^ z_bits);
            const auto a = static_cast<std::int64_t>(Fin(spatial ^ time_node) >> 48);
            const auto b = static_cast<std::int64_t>(Fin(spatial ^ (time_node + 1)) >> 48);
            corners[static_cast<std::size_t>(dz * 2 + dx)] = WeatherLerp(a, b, weight);
        }
    }
    return corners;
}

// Scalar queries hash only the requested weather channel.
std::uint16_t WeatherSeedValue(std::uint64_t world_seed,
                               int channel,
                               std::int32_t cell_x,
                               std::int32_t cell_z,
                               std::uint64_t epoch) {
    const auto first = Fin(world_seed + FieldPageState::kSeedOffset);
    const auto domain = Fin(first ^ FieldPageState::kWeatherDomain);
    const auto prefix = Fin(domain ^ static_cast<std::uint64_t>(channel));
    const auto x = FloorDiv(cell_x, FieldPageState::kWeatherLatticeCells);
    const auto z = FloorDiv(cell_z, FieldPageState::kWeatherLatticeCells);
    const auto time_node = epoch / FieldPageState::kWeatherEpochSpan;
    const auto weight = WeatherSmooth(static_cast<std::int64_t>(
        ((epoch % FieldPageState::kWeatherEpochSpan) << 16) / FieldPageState::kWeatherEpochSpan));
    const auto corners = WeatherCorners(prefix, x, z, time_node, weight);
    const auto x_weight = WeatherSmooth((cell_x - x * FieldPageState::kWeatherLatticeCells) << 10);
    const std::array<std::int64_t, 2> rows{WeatherLerp(corners[0], corners[1], x_weight),
                                           WeatherLerp(corners[2], corners[3], x_weight)};
    const auto z_weight = WeatherSmooth((cell_z - z * FieldPageState::kWeatherLatticeCells) << 10);
    return WeatherWord(channel, WeatherLerp(rows[0], rows[1], z_weight));
}

struct WeatherLattice {
    std::int64_t x = 0, z = 0;
    std::array<std::array<std::int64_t, 4>, 4> corners{}; // channel, dz * 2 + dx
};

// Retain x-interpolated rows, so cells only need the final z interpolation.
// Charge keeps its original column hash, including the original rounding and u16 cut.
struct SeedColumn {
    std::uint64_t charge = 0;
    std::int64_t lattice_z = 0;
    std::array<std::array<std::int64_t, 2>, 4> rows{};

    std::uint16_t value(int channel, std::int32_t cell_z, std::uint64_t epoch) const {
        if (channel < 4) {
            const auto weight =
                WeatherSmooth((cell_z - lattice_z * FieldPageState::kWeatherLatticeCells) << 10);
            const auto& row = rows[static_cast<std::size_t>(channel)];
            return WeatherWord(channel, WeatherLerp(row[0], row[1], weight));
        }
        const auto z_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_z));
        return static_cast<std::uint16_t>(Fin(Fin(charge ^ z_bits) ^ epoch) >> 48);
    }
};

class SeedPrefixes {
public:
    explicit SeedPrefixes(std::uint64_t world_seed) {
        const auto first = Fin(world_seed + FieldPageState::kSeedOffset);
        m_charge = Fin(first ^ 4);
        const auto domain = Fin(first ^ FieldPageState::kWeatherDomain);
        for (std::size_t channel = 0; channel < m_weather.size(); ++channel) {
            m_weather[channel] = Fin(domain ^ channel);
        }
    }

    WeatherLattice lattice(std::int64_t x, std::int64_t z, std::uint64_t epoch) const {
        WeatherLattice result{.x = x, .z = z, .corners = {}};
        const auto time_node = epoch / FieldPageState::kWeatherEpochSpan;
        const auto weight = WeatherSmooth(
            static_cast<std::int64_t>(((epoch % FieldPageState::kWeatherEpochSpan) << 16) /
                                      FieldPageState::kWeatherEpochSpan));
        // Four channels x four corners x two time nodes, once per participating page.
        for (std::size_t channel = 0; channel < m_weather.size(); ++channel) {
            result.corners[channel] = WeatherCorners(m_weather[channel], x, z, time_node, weight);
        }
        return result;
    }

    SeedColumn column(std::int32_t cell_x, const WeatherLattice& lattice) const {
        const auto x_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_x));
        SeedColumn result{.charge = Fin(m_charge ^ x_bits), .lattice_z = lattice.z, .rows = {}};
        const auto weight =
            WeatherSmooth((cell_x - lattice.x * FieldPageState::kWeatherLatticeCells) << 10);
        for (std::size_t channel = 0; channel < m_weather.size(); ++channel) {
            const auto& corners = lattice.corners[channel];
            result.rows[channel] = {WeatherLerp(corners[0], corners[1], weight),
                                    WeatherLerp(corners[2], corners[3], weight)};
        }
        return result;
    }

private:
    std::uint64_t m_charge = 0;
    std::array<std::uint64_t, 4> m_weather{};
};

void SeedCell(FieldPage& page,
              std::size_t index,
              const SeedColumn& seeds,
              std::int32_t cell_z,
              std::uint64_t epoch) {
    SetCellBit(page, index);
    for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
        page.cells[static_cast<std::size_t>(channel)][index] = seeds.value(channel, cell_z, epoch);
    }
}

std::int32_t ChannelValue(int channel, std::uint16_t word) {
    return channel < 2 ? static_cast<std::int32_t>(std::bit_cast<std::int16_t>(word))
                       : static_cast<std::int32_t>(word);
}
std::uint16_t RelaxToward(int channel, std::uint16_t value, std::uint16_t target) {
    const auto current = ChannelValue(channel, value);
    const auto goal = ChannelValue(channel, target);
    return static_cast<std::uint16_t>(current + ((goal - current) >> FieldPageState::kRelaxShift));
}

void StepCell(FieldPage& page,
              std::size_t index,
              const SeedColumn& seeds,
              std::int32_t cell_z,
              std::uint64_t epoch) {
    for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
        std::uint16_t& value = page.cells[static_cast<std::size_t>(channel)][index];
        const std::uint16_t target = seeds.value(channel, cell_z, epoch);
        value = RelaxToward(channel, value, target);
    }
}

// Cached targets when the caller keeps buffers, otherwise `scratch`; both start a page empty.
FieldPageTargets& PageTargets(ScheduledFieldBuffers* buffers,
                              FieldPageTargets& scratch,
                              FieldPageKey key,
                              std::uint64_t epoch) {
    auto& targets = buffers ? buffers->targets[key] : scratch;
    if (!buffers || targets.epoch != epoch) {
        targets.known = {};
        targets.epoch = epoch;
    }
    return targets;
}

std::map<RegionKey, std::uint64_t>
StepSealedPages(PageMap& pages,
                std::span<const SealedPage> previous,
                const std::map<RegionKey, ActiveRegionRecord>& records,
                std::span<const RegionKey> due,
                std::uint64_t world_seed,
                std::uint64_t tick,
                ScheduledFieldBuffers* buffers) {
    constexpr auto kSide = static_cast<std::size_t>(FieldPageState::kPageCells);
    ScheduledOwnerMemo owners(previous, records, due);
    const std::uint64_t epoch = tick / FieldPageState::kCadenceTicks;
    const SeedPrefixes seeds(world_seed);
    auto cursor = pages.begin();
    if (buffers && (buffers->target_seed != world_seed || buffers->target_epoch != epoch)) {
        // Keep the last epoch's nodes for reuse; pages that stopped participating drop out.
        std::erase_if(buffers->targets, [&](const auto& entry) {
            return buffers->target_seed != world_seed ||
                   entry.second.epoch != buffers->target_epoch;
        });
        buffers->target_seed = world_seed;
        buffers->target_epoch = epoch;
    }
    FieldPageTargets scratch;
    // Seed relaxation uses only the sealed old values, even when an adjacent region's
    // interior phase differs. No consumer observes a partially updated neighbour.
    for (const auto& [page_key, sealed_page] : previous) {
        const FieldPage& old_page = *sealed_page;
        const auto page_owners = owners.page_owners(page_key);
        if (std::none_of(page_owners.entries.begin(),
                         page_owners.entries.end(),
                         [](const auto* entry) { return entry->eligible && entry->due; })) {
            continue;
        }
        FieldPage* page = nullptr;
        FieldPageTargets* targets = nullptr;
        // At most 16 columns per participating page, computed only for due cells.
        std::array<SeedColumn, kSide> columns{};
        std::uint32_t seeded_columns = 0;
        std::optional<WeatherLattice> lattice;
        for (std::size_t i = 0; i < FieldPage::kCells; ++i) {
            if (!CellBit(old_page, i))
                continue;
            const auto x =
                page_key.x * FieldPageState::kPageCells + static_cast<std::int32_t>(i % kSide);
            const auto z =
                page_key.z * FieldPageState::kPageCells + static_cast<std::int32_t>(i / kSide);
            auto& scheduled = page_owners.at(i % kSide, i / kSide);
            if (!scheduled.eligible || !scheduled.due)
                continue;
            if (!page) {
                page = &ScheduledPage(pages, cursor, page_key);
                targets = &PageTargets(buffers, scratch, page_key, epoch);
            }
            if (((targets->known[i / 64] >> (i % 64)) & 1U) == 0) {
                const auto column_index = i % kSide;
                const auto column_bit = std::uint32_t{1} << column_index;
                if ((seeded_columns & column_bit) == 0) {
                    if (!lattice) {
                        lattice = seeds.lattice(FloorDiv(x, FieldPageState::kWeatherLatticeCells),
                                                FloorDiv(z, FieldPageState::kWeatherLatticeCells),
                                                epoch);
                    }
                    columns[column_index] = seeds.column(x, *lattice);
                    seeded_columns |= column_bit;
                }
                for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                    targets->cells[static_cast<std::size_t>(channel)][i] =
                        columns[column_index].value(channel, z, epoch);
                }
                targets->known[i / 64] |= std::uint64_t{1} << (i % 64);
                if (buffers) {
                    ++buffers->target_cells;
                }
            }
            for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                const auto slot = static_cast<std::size_t>(channel);
                page->cells[slot][i] =
                    RelaxToward(channel, old_page.cells[slot][i], targets->cells[slot][i]);
            }
            ++scheduled.work;
        }
    }
    cursor = pages.begin();
    // Visit every undirected edge once, in page/cell order, and transfer equal/opposite
    // integer fluxes. The 1/32 edge coefficient plus 1/16 relaxation is a bounded convex
    // update, so all intermediate and final concentrations remain representable as u16.
    for (const auto& [page_key, sealed_page] : previous) {
        const FieldPage& old_page = *sealed_page;
        const auto page_owners = owners.page_owners(page_key);
        if (std::none_of(page_owners.entries.begin(),
                         page_owners.entries.end(),
                         [](const auto* entry) { return entry->eligible; })) {
            continue;
        }
        FieldPage* page = nullptr;
        const std::array<FieldPageKey, 2> border_keys{FieldPageKey{page_key.x + 1, page_key.z},
                                                      {page_key.x, page_key.z + 1}};
        std::array<const FieldPage*, 2> old_borders{};
        std::array<FieldPage*, 2> borders{};
        for (std::size_t edge = 0; edge < border_keys.size(); ++edge) {
            const auto found = std::lower_bound(
                previous.begin(),
                previous.end(),
                border_keys[edge],
                [](const auto& entry, FieldPageKey key) { return entry.key < key; });
            if (found != previous.end() && found->key == border_keys[edge]) {
                old_borders[edge] = found->page;
            }
        }
        for (std::size_t i = 0; i < FieldPage::kCells; ++i) {
            if (!CellBit(old_page, i))
                continue;
            const std::size_t local_x = i % kSide;
            const std::size_t local_z = i / kSide;
            auto& scheduled = page_owners.at(local_x, local_z);
            if (!scheduled.eligible)
                continue;
            for (std::size_t edge = 0; edge < border_keys.size(); ++edge) {
                const bool crosses = edge == 0 ? i % kSide == kSide - 1 : i / kSide == kSide - 1;
                const std::size_t neighbour_index = crosses
                                                        ? (edge == 0 ? i - (kSide - 1) : i % kSide)
                                                        : i + (edge == 0 ? 1 : kSide);
                const auto* old_neighbour = crosses ? old_borders[edge] : &old_page;
                auto& neighbour_owner = page_owners.at(local_x + (edge == 0 ? 1u : 0u),
                                                       local_z + (edge == 0 ? 0u : 1u));
                if (!old_neighbour || !CellBit(*old_neighbour, neighbour_index) ||
                    !neighbour_owner.eligible)
                    continue;
                if (&scheduled == &neighbour_owner) {
                    if (!scheduled.due)
                        continue;
                } else {
                    const auto shift =
                        std::max(scheduled.cadence_shift, neighbour_owner.cadence_shift);
                    if (shift >= 63 || (tick & ((std::uint64_t{1} << shift) - 1)) != 0)
                        continue;
                }
                if (!page) {
                    page = &ScheduledPage(pages, cursor, page_key);
                }
                if (crosses && !borders[edge]) {
                    borders[edge] = &pages.at(border_keys[edge]);
                }
                auto& here = *page;
                auto& there = crosses ? *borders[edge] : *page;
                for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                    const auto difference =
                        ChannelValue(channel,
                                     old_neighbour->cells[static_cast<std::size_t>(channel)]
                                                         [neighbour_index]) -
                        ChannelValue(channel, old_page.cells[static_cast<std::size_t>(channel)][i]);
                    const auto flux = difference / 32;
                    here.cells[static_cast<std::size_t>(channel)][i] = static_cast<std::uint16_t>(
                        here.cells[static_cast<std::size_t>(channel)][i] + flux);
                    there.cells[static_cast<std::size_t>(channel)][neighbour_index] =
                        static_cast<std::uint16_t>(
                            there.cells[static_cast<std::size_t>(channel)][neighbour_index] - flux);
                }
                ++scheduled.work;
                ++neighbour_owner.work;
            }
        }
    }
    return owners.work();
}

void AppendLe(std::string& out, std::uint64_t value, std::size_t bytes) {
    for (std::size_t i = 0; i < bytes; ++i) {
        out += static_cast<char>(static_cast<unsigned char>((value >> (8 * i)) & 0xFFU));
    }
}

std::uint64_t ReadLe(const std::string& bytes, std::size_t offset, std::size_t count) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto byte = static_cast<unsigned char>(bytes[offset + i]);
        value |= static_cast<std::uint64_t>(byte) << (8 * i);
    }
    return value;
}

std::uint64_t Fnv1a64(std::string_view bytes) {
    std::uint64_t hash = kFnvOffset;
    for (const char byte : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(byte));
        hash *= kFnvPrime;
    }
    return hash;
}

void AppendCells(std::string& out, const FieldPage& page) {
    for (const auto& channel : page.cells) {
        for (const std::uint16_t value : channel) {
            AppendLe(out, value, 2);
        }
    }
}

void AppendPage(std::string& out, const FieldPageKey& key, const FieldPage& page) {
    AppendLe(out, static_cast<std::uint32_t>(key.x), 4);
    AppendLe(out, static_cast<std::uint32_t>(key.z), 4);
    for (const std::uint64_t word : page.mask) {
        AppendLe(out, word, 8);
    }
    AppendCells(out, page);
}

// Pure decode of one page record at `offset`. Validation happens separately.
void DecodePage(const std::string& bytes, std::size_t offset, FieldPageKey& key, FieldPage& page) {
    key.x = static_cast<std::int32_t>(static_cast<std::uint32_t>(ReadLe(bytes, offset, 4)));
    key.z = static_cast<std::int32_t>(static_cast<std::uint32_t>(ReadLe(bytes, offset + 4, 4)));
    std::size_t position = offset + kPageKeyBytes;
    for (std::uint64_t& word : page.mask) {
        word = ReadLe(bytes, position, 8);
        position += 8;
    }
    for (auto& channel : page.cells) {
        for (std::uint16_t& value : channel) {
            value = static_cast<std::uint16_t>(ReadLe(bytes, position, 2));
            position += 2;
        }
    }
}

bool MaskIsEmpty(const FieldPage& page) {
    return std::all_of(
        page.mask.begin(), page.mask.end(), [](std::uint64_t word) { return word == 0; });
}

bool ChannelsZeroAt(const FieldPage& page, std::size_t index) {
    return std::all_of(page.cells.begin(), page.cells.end(), [index](const auto& channel) {
        return channel[index] == 0;
    });
}

// Global cell index of local index `local` on the page at `page_coord`, in int64.
std::int64_t GlobalCell(std::int32_t page_coord, std::size_t local) {
    return static_cast<std::int64_t>(page_coord) * kPageSpan + static_cast<std::int64_t>(local);
}

bool CellWithinRange(const FieldPageKey& key, std::size_t index) {
    constexpr std::size_t kSide = 16;
    const std::size_t local_x = index % kSide;
    const std::size_t local_z = index / kSide;
    const std::int64_t cell_x = GlobalCell(key.x, local_x);
    const std::int64_t cell_z = GlobalCell(key.z, local_z);
    return cell_x >= kMinCellIndex && cell_x <= kMaxCellIndex && cell_z >= kMinCellIndex &&
           cell_z <= kMaxCellIndex;
}

// One cell: an initialized cell must lie in range; an uninitialized cell must hold zeros.
bool CheckCell(const FieldPageKey& key,
               const FieldPage& page,
               std::size_t index,
               std::string& error) {
    if (!CellBit(page, index)) {
        if (!ChannelsZeroAt(page, index)) {
            error = "field pages: value set on an uninitialized cell";
            return false;
        }
        return true;
    }
    if (!CellWithinRange(key, index)) {
        error = "field pages: initialized cell outside the valid range";
        return false;
    }
    return true;
}

bool CheckPage(const FieldPageKey& key, const FieldPage& page, std::string& error) {
    if (MaskIsEmpty(page)) {
        error = "field pages: page with an empty mask";
        return false;
    }
    for (std::size_t index = 0; index < FieldPage::kCells; ++index) {
        if (!CheckCell(key, page, index, error)) {
            return false;
        }
    }
    return true;
}

// Decodes and validates every page record in key order into `pages`.
bool DecodePages(const std::string& bytes,
                 std::size_t page_count,
                 std::size_t records_at,
                 PageMap& pages,
                 std::string& error) {
    FieldPageKey previous;
    for (std::size_t index = 0; index < page_count; ++index) {
        FieldPageKey key;
        FieldPage page;
        DecodePage(bytes, records_at + index * kPageBytes, key, page);
        if (index > 0 && key <= previous) {
            error = "field pages: keys not strictly ascending";
            return false;
        }
        if (!CheckPage(key, page, error)) {
            return false;
        }
        pages.emplace_hint(pages.end(), key, page);
        previous = key;
    }
    return true;
}

bool ValidOwner(RegionKey key) {
    return key.x >= -32768 && key.x < 32768 && key.z >= -32768 && key.z < 32768;
}
bool ValidPosition(std::uint32_t bits) {
    const float value = std::bit_cast<float>(bits);
    return std::isfinite(value) && value >= -16777216.0f && value < 16777216.0f;
}
bool ValidUnit(std::uint32_t bits) {
    const float value = std::bit_cast<float>(bits);
    return std::isfinite(value) && value >= 0.0f && value <= 1.0f;
}
RegionKey PositionOwner(std::uint32_t x, std::uint32_t z) {
    return {
        static_cast<std::int32_t>(std::floor(static_cast<double>(std::bit_cast<float>(x)) / 512.0)),
        static_cast<std::int32_t>(
            std::floor(static_cast<double>(std::bit_cast<float>(z)) / 512.0))};
}
bool ValidStorm(const RegionalStorm& storm) {
    return ValidOwner(storm.owner) && ValidPosition(storm.center_x) &&
           ValidPosition(storm.center_z) && std::isfinite(std::bit_cast<float>(storm.velocity_x)) &&
           std::isfinite(std::bit_cast<float>(storm.velocity_z)) && ValidUnit(storm.intensity) &&
           std::abs(std::bit_cast<float>(storm.velocity_x)) <= 32.0f &&
           std::abs(std::bit_cast<float>(storm.velocity_z)) <= 32.0f && storm.lifetime_ticks != 0 &&
           storm.active_age < storm.lifetime_ticks && storm.spawn_tick < WorldClock::kTickLimit &&
           PositionOwner(storm.center_x, storm.center_z) == storm.owner;
}
bool ValidStrike(const RegionalStrike& strike) {
    return ValidOwner(strike.owner) && ValidPosition(strike.world_x) &&
           ValidPosition(strike.world_z) && ValidUnit(strike.magnitude) &&
           strike.strike_tick < WorldClock::kTickLimit && strike.active_age <= 1 &&
           PositionOwner(strike.world_x, strike.world_z) == strike.owner;
}
auto StormOrder(const RegionalStorm& storm) {
    return std::tuple(storm.spawn_tick, storm.seed_salt);
}
auto StrikeOrder(const RegionalStrike& strike) {
    return std::tuple(strike.strike_tick, strike.storm_salt, strike.world_x, strike.world_z);
}
// Scent cells lie in [-kScentLimit, kScentLimit) on both axes.
constexpr std::int32_t kScentLimit = 16777216;

void ClearScentFloor(std::map<ScentCellKey, ScentCell>& floors, ScentCellKey key);

bool ValidScent(ScentCellKey key, const ScentCell& cell) {
    if (key.x < -kScentLimit || key.x >= kScentLimit || key.z < -kScentLimit ||
        key.z >= kScentLimit)
        return false;
    for (const auto bits : cell) {
        const double value = std::bit_cast<double>(bits);
        // Negative zero is an alternate empty encoding, so refuse it explicitly.
        if (!std::isfinite(value) || value < 0 || value > 1.0e6 || (value == 0 && bits != 0))
            return false;
    }
    return true;
}

template<typename Visitor>
bool VisitRegionScent(const std::map<ScentCellKey, ScentCell>& scent,
                      RegionKey owner,
                      const Visitor& visit) {
    if (!ValidOwner(owner) || scent.empty())
        return false;
    // Scent keys are ordered by (x, z). A region contains exactly 512 one-metre columns;
    // each lookup skips every cell outside its z interval, including negative coordinates.
    constexpr std::int32_t kRegionCells = 512;
    const auto min_x = owner.x * kRegionCells, min_z = owner.z * kRegionCells;
    const auto end_x = min_x + kRegionCells, end_z = min_z + kRegionCells;
    for (auto x = min_x; x < end_x; ++x)
        for (auto cell = scent.lower_bound({x, min_z});
             cell != scent.end() && cell->first.x == x && cell->first.z < end_z;
             ++cell)
            if (visit(cell->first, cell->second))
                return true;
    return false;
}
void AppendOwner(std::string& out, RegionKey key) {
    AppendLe(out, static_cast<std::uint32_t>(key.x), 4);
    AppendLe(out, static_cast<std::uint32_t>(key.z), 4);
}
void AppendStorm(std::string& out, const RegionalStorm& storm) {
    AppendOwner(out, storm.owner);
    for (const auto bits :
         {storm.center_x, storm.center_z, storm.velocity_x, storm.velocity_z, storm.intensity})
        AppendLe(out, bits, 4);
    AppendLe(out, storm.spawn_tick, 8);
    for (const auto value : {storm.lifetime_ticks, storm.seed_salt, storm.active_age})
        AppendLe(out, value, 4);
}
void AppendStrike(std::string& out, const RegionalStrike& strike) {
    AppendOwner(out, strike.owner);
    AppendLe(out, strike.strike_tick, 8);
    for (const auto value :
         {strike.world_x, strike.world_z, strike.magnitude, strike.storm_salt, strike.active_age})
        AppendLe(out, value, 4);
}
void AppendScent(std::string& out, ScentCellKey key, const ScentCell& cell) {
    AppendLe(out, static_cast<std::uint32_t>(key.x), 4);
    AppendLe(out, static_cast<std::uint32_t>(key.z), 4);
    for (const auto bits : cell)
        AppendLe(out, bits, 8);
}
void AppendSection(std::string& out,
                   std::uint16_t type,
                   std::size_t count,
                   const std::string& records) {
    if (count == 0)
        return;
    AppendLe(out, type, 2);
    AppendLe(out, records.size() + 4, 4);
    AppendLe(out, count, 4);
    out += records;
}
class SectionReader {
public:
    SectionReader(const std::string& bytes, std::size_t at)
        : m_bytes(bytes)
        , m_at(at) {}
    std::uint64_t read(std::size_t width) {
        const auto result = ReadLe(m_bytes, m_at, width);
        m_at += width;
        return result;
    }
    std::uint32_t word() {
        return static_cast<std::uint32_t>(read(4));
    }
    RegionKey owner() {
        return {std::bit_cast<std::int32_t>(word()), std::bit_cast<std::int32_t>(word())};
    }

private:
    const std::string& m_bytes;
    std::size_t m_at;
};

} // namespace

RegionKey FieldPageState::region_of_cell(std::int32_t cell_x, std::int32_t cell_z) {
    return RegionKey{RegionAxisOfCell(cell_x), RegionAxisOfCell(cell_z)};
}

CellList FieldPageState::cells_of_region(RegionKey key) {
    CellList out;
    const CellRange x_range = AxisCellRange(key.x);
    const CellRange z_range = AxisCellRange(key.z);
    if (x_range.lo > x_range.hi || z_range.lo > z_range.hi) {
        return out;
    }
    for (std::int64_t cell_z = z_range.lo; cell_z <= z_range.hi; ++cell_z) {
        for (std::int64_t cell_x = x_range.lo; cell_x <= x_range.hi; ++cell_x) {
            out.emplace_back(static_cast<std::int32_t>(cell_x), static_cast<std::int32_t>(cell_z));
        }
    }
    return out;
}

std::uint16_t FieldPageState::seed_value(std::uint64_t world_seed,
                                         int channel,
                                         std::int32_t cell_x,
                                         std::int32_t cell_z,
                                         std::uint64_t epoch) {
    if (channel >= 0 && channel < 4) {
        return WeatherSeedValue(world_seed, channel, cell_x, cell_z, epoch);
    }
    const auto x_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_x));
    const auto z_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_z));
    std::uint64_t h = Fin(world_seed + kSeedOffset);
    h = Fin(h ^ static_cast<std::uint64_t>(channel));
    h = Fin(h ^ x_bits);
    h = Fin(h ^ z_bits);
    h = Fin(h ^ epoch);
    return static_cast<std::uint16_t>(h >> 48);
}

bool FieldPageState::initialized(std::int32_t cell_x, std::int32_t cell_z) const {
    return InitializedPage(m_pages, CellSlotOf(cell_x, cell_z)) != nullptr;
}

bool FieldPageState::sample(int channel,
                            std::int32_t cell_x,
                            std::int32_t cell_z,
                            std::uint16_t& out) const {
    if (channel < 0 || channel >= kChannels) {
        return false;
    }
    const CellSlot slot = CellSlotOf(cell_x, cell_z);
    const FieldPage* page = InitializedPage(m_pages, slot);
    if (page == nullptr) {
        return false;
    }
    out = page->cells[static_cast<std::size_t>(channel)][slot.index];
    return true;
}

std::size_t FieldPageState::owned_initialized_cells(RegionKey key) const {
    const auto x = AxisCellRange(key.x), z = AxisCellRange(key.z);
    if (x.lo > x.hi || z.lo > z.hi)
        return 0;
    std::size_t count = 0;
    // A region spans at most 22 cells per axis and 3 x 3 physical pages. Count only
    // its row-mask intersections; never allocate a cell list or visit unrelated pages.
    for (auto pz = FloorDiv(z.lo, kPageSpan); pz <= FloorDiv(z.hi, kPageSpan); ++pz) {
        for (auto px = FloorDiv(x.lo, kPageSpan); px <= FloorDiv(x.hi, kPageSpan); ++px) {
            const auto page =
                m_pages.find({static_cast<std::int32_t>(px), static_cast<std::int32_t>(pz)});
            if (page == m_pages.end())
                continue;
            const auto min_x = std::max(x.lo, px * kPageSpan) - px * kPageSpan;
            const auto end_x = std::min(x.hi + 1, (px + 1) * kPageSpan) - px * kPageSpan;
            const auto row_mask = ((std::uint64_t{1} << (end_x - min_x)) - 1) << min_x;
            for (auto row = std::max(z.lo, pz * kPageSpan);
                 row <= std::min(z.hi, (pz + 1) * kPageSpan - 1);
                 ++row) {
                const auto offset = static_cast<std::size_t>((row - pz * kPageSpan) * kPageSpan);
                count += static_cast<std::size_t>(
                    std::popcount((page->second.mask[offset / 64] >> (offset % 64)) & row_mask));
            }
        }
    }
    return count;
}

std::size_t FieldPageState::owned_cells(RegionKey key) {
    const auto x = AxisCellRange(key.x), z = AxisCellRange(key.z);
    // At most 22 cells per axis.
    return x.lo > x.hi || z.lo > z.hi
               ? 0
               : static_cast<std::size_t>((x.hi - x.lo + 1) * (z.hi - z.lo + 1));
}

bool FieldPageState::activate_region(RegionKey key, std::uint64_t world_seed, std::uint64_t tick) {
    const auto x = AxisCellRange(key.x), z = AxisCellRange(key.z);
    const auto& base = m_activationBase ? m_activationBase->m_pages : m_pages;
    // This is also the missing == 0 cap check, including for an empty region.
    if (base.size() > kMaxPages || m_activationNewPages > kMaxPages - base.size()) {
        return false;
    }
    if (x.lo > x.hi || z.lo > z.hi) {
        return true;
    }
    // AxisCellRange bounds both factors by 22, so this product cannot overflow.
    const auto cell_count = static_cast<std::size_t>((x.hi - x.lo + 1) * (z.hi - z.lo + 1));
    if (owned_initialized_cells(key) == cell_count) {
        return true;
    }
    const auto first_x = FloorDiv(x.lo, kPageSpan), last_x = FloorDiv(x.hi, kPageSpan);
    const auto first_z = FloorDiv(z.lo, kPageSpan), last_z = FloorDiv(z.hi, kPageSpan);
    std::size_t missing = 0;
    // An owner intersects at most 3 x 3 page keys; no cell list or set is needed.
    for (auto pz = first_z; pz <= last_z; ++pz) {
        for (auto px = first_x; px <= last_x; ++px) {
            const FieldPageKey page_key{static_cast<std::int32_t>(px),
                                        static_cast<std::int32_t>(pz)};
            missing +=
                static_cast<std::size_t>(!m_pages.contains(page_key) && !base.contains(page_key));
        }
    }
    if (missing > kMaxPages - base.size() - m_activationNewPages) {
        return false;
    }
    // Preallocate at most nine page nodes before changing the candidate. Copy shared source
    // pages so neither frozen masks nor initialized cells omitted by the snapshot are reseeded.
    PageMap admitted;
    for (auto pz = first_z; pz <= last_z; ++pz) {
        for (auto px = first_x; px <= last_x; ++px) {
            const FieldPageKey page_key{static_cast<std::int32_t>(px),
                                        static_cast<std::int32_t>(pz)};
            if (m_pages.contains(page_key)) {
                continue;
            }
            const auto found = base.find(page_key);
            admitted.emplace(page_key, found == base.end() ? FieldPage{} : found->second);
        }
    }
    m_pages.merge(admitted);
    if (m_activationBase) {
        m_activationNewPages += missing;
    }
    const SeedPrefixes seeds(world_seed);
    const std::uint64_t epoch = tick / kCadenceTicks;
    for (auto pz = first_z; pz <= last_z; ++pz) {
        for (auto px = first_x; px <= last_x; ++px) {
            auto& page = m_pages.at({static_cast<std::int32_t>(px), static_cast<std::int32_t>(pz)});
            const auto lattice = seeds.lattice(FloorDiv(px * kPageSpan, kWeatherLatticeCells),
                                               FloorDiv(pz * kPageSpan, kWeatherLatticeCells),
                                               epoch);
            for (auto cell_x = std::max(x.lo, px * kPageSpan);
                 cell_x <= std::min(x.hi, (px + 1) * kPageSpan - 1);
                 ++cell_x) {
                const auto column = seeds.column(static_cast<std::int32_t>(cell_x), lattice);
                for (auto cell_z = std::max(z.lo, pz * kPageSpan);
                     cell_z <= std::min(z.hi, (pz + 1) * kPageSpan - 1);
                     ++cell_z) {
                    const auto index = static_cast<std::size_t>(
                        (cell_z - pz * kPageSpan) * kPageSpan + cell_x - px * kPageSpan);
                    if (!CellBit(page, index)) {
                        SeedCell(page, index, column, static_cast<std::int32_t>(cell_z), epoch);
                    }
                }
            }
        }
    }
    return true;
}

std::uint64_t
FieldPageState::step_region(RegionKey key, std::uint64_t world_seed, std::uint64_t tick) {
    const std::uint64_t epoch = tick / kCadenceTicks;
    std::uint64_t stepped = 0;
    const SeedPrefixes seeds(world_seed);
    const auto x = AxisCellRange(key.x), z = AxisCellRange(key.z);
    if (x.lo > x.hi || z.lo > z.hi) {
        return 0;
    }
    // A region spans at most 22 cells per axis, hence at most four lattice cells.
    std::array<std::optional<WeatherLattice>, 4> lattices{};
    const auto first_lattice_x = FloorDiv(x.lo, kWeatherLatticeCells);
    const auto first_lattice_z = FloorDiv(z.lo, kWeatherLatticeCells);
    for (auto pz = FloorDiv(z.lo, kPageSpan); pz <= FloorDiv(z.hi, kPageSpan); ++pz) {
        for (auto px = FloorDiv(x.lo, kPageSpan); px <= FloorDiv(x.hi, kPageSpan); ++px) {
            const auto found =
                m_pages.find({static_cast<std::int32_t>(px), static_cast<std::int32_t>(pz)});
            if (found == m_pages.end()) {
                continue;
            }
            const auto cx = FloorDiv(px * kPageSpan, kWeatherLatticeCells);
            const auto cz = FloorDiv(pz * kPageSpan, kWeatherLatticeCells);
            auto& cached = lattices[static_cast<std::size_t>(cx - first_lattice_x +
                                                             2 * (cz - first_lattice_z))];
            if (!cached) {
                cached = seeds.lattice(cx, cz, epoch);
            }
            auto& page = found->second;
            const auto min_x = std::max(x.lo, px * kPageSpan) - px * kPageSpan;
            const auto end_x = std::min(x.hi + 1, (px + 1) * kPageSpan) - px * kPageSpan;
            const auto row_mask = ((std::uint64_t{1} << (end_x - min_x)) - 1) << min_x;
            for (auto cell_z = std::max(z.lo, pz * kPageSpan);
                 cell_z <= std::min(z.hi, (pz + 1) * kPageSpan - 1);
                 ++cell_z) {
                const auto offset = static_cast<std::size_t>((cell_z - pz * kPageSpan) * kPageSpan);
                auto bits = (page.mask[offset / 64] >> (offset % 64)) & row_mask;
                while (bits != 0) {
                    const auto local_x = std::countr_zero(bits);
                    const auto cell_x = static_cast<std::int32_t>(px * kPageSpan + local_x);
                    StepCell(page,
                             offset + static_cast<std::size_t>(local_x),
                             seeds.column(cell_x, *cached),
                             static_cast<std::int32_t>(cell_z),
                             epoch);
                    bits &= bits - 1;
                    ++stepped;
                }
            }
        }
    }
    return stepped;
}

std::map<RegionKey, std::uint64_t>
FieldPageState::step_scheduled(const std::map<RegionKey, ActiveRegionRecord>& records,
                               std::span<const RegionKey> due,
                               std::uint64_t world_seed,
                               std::uint64_t tick,
                               const FieldPageState* previous_tick) {
    // A caller-provided snapshot is already sealed. The standalone/aliased call needs
    // its own snapshot, but never copies unrelated evolution state or frozen pages.
    const auto sealed = !previous_tick || previous_tick == this
                            ? scheduled_snapshot(records, due, tick)
                            : FieldPageState{};
    const PageMap& previous =
        !previous_tick || previous_tick == this ? sealed.m_pages : previous_tick->m_pages;
    std::vector<SealedPage> pages;
    pages.reserve(previous.size());
    for (const auto& [key, page] : previous) {
        pages.push_back({key, &page});
    }
    return StepSealedPages(m_pages, pages, records, due, world_seed, tick, nullptr);
}

void FieldPageState::adopt_scheduled_pages(FieldPageState&& staged,
                                           ScheduledFieldBuffers& buffers) noexcept {
    auto next = staged.m_pages.begin();
    while (next != staged.m_pages.end()) {
        const auto current = next++;
        const auto found = m_pages.find(current->first);
        if (found == m_pages.end() || !CoversMask(current->second, found->second)) {
            continue; // New and partial pages take the general path below.
        }
        const auto hint = std::next(found);
        buffers.spare.insert(m_pages.extract(found));
        m_pages.insert(hint, staged.m_pages.extract(current));
    }
    adopt_scheduled_pages(std::move(staged));
}

void FieldPageState::adopt_scheduled_pages(FieldPageState&& staged) noexcept {
    auto next = staged.m_pages.begin();
    while (next != staged.m_pages.end()) {
        const auto current = next++;
        const auto found = m_pages.lower_bound(current->first);
        if (found == m_pages.end() || found->first != current->first) {
            m_pages.insert(found, staged.m_pages.extract(current));
            continue;
        }
        auto& target = found->second;
        const auto& page = current->second;
        if (CoversMask(page, target)) {
            // Ordinary scheduled snapshots already contain every live bit on the page.
            target = page;
            continue;
        }
        for (std::size_t index = 0; index < FieldPage::kCells; ++index) {
            if (CellBit(page, index)) {
                for (std::size_t channel = 0; channel < page.cells.size(); ++channel) {
                    target.cells[channel][index] = page.cells[channel][index];
                }
            }
        }
        for (std::size_t word = 0; word < page.mask.size(); ++word) {
            target.mask[word] |= page.mask[word];
        }
    }
}

const FieldPageState::OwnerWeather* FieldPageState::owner_weather(RegionKey owner) const {
    const auto found = m_weatherOwners.find(owner);
    if (found != m_weatherOwners.end()) {
        return &found->second;
    }
    return m_weatherBase ? m_weatherBase->owner_weather(owner) : nullptr;
}

bool FieldPageState::owns_weather(RegionKey owner) const {
    const auto* weather = owner_weather(owner);
    return weather && (weather->clock || !weather->storms.empty() || !weather->strikes.empty());
}

void FieldPageState::flatten_weather() const {
    if (m_weatherCacheValid) {
        return;
    }
    m_storms.clear();
    m_strikes.clear();
    m_weatherClocks.clear();
    m_ownerStorms.clear();
    const auto append = [this](RegionKey owner, const OwnerWeather& weather) {
        m_storms.insert(m_storms.end(), weather.storms.begin(), weather.storms.end());
        m_strikes.insert(m_strikes.end(), weather.strikes.begin(), weather.strikes.end());
        if (weather.clock) {
            m_weatherClocks.emplace(owner, *weather.clock);
        }
    };
    if (m_weatherBase) {
        for (const auto& [owner, weather] : m_weatherBase->m_weatherOwners) {
            if (!m_weatherOwners.contains(owner)) {
                append(owner, weather);
            }
        }
    }
    for (const auto& [owner, weather] : m_weatherOwners) {
        append(owner, weather);
    }
    std::sort(m_storms.begin(), m_storms.end(), [](const auto& a, const auto& b) {
        return StormOrder(a) < StormOrder(b);
    });
    std::sort(m_strikes.begin(), m_strikes.end(), [](const auto& a, const auto& b) {
        return StrikeOrder(a) < StrikeOrder(b);
    });
    for (std::size_t i = 0; i < m_storms.size(); ++i) {
        m_ownerStorms[m_storms[i].owner].push_back(i);
    }
    m_weatherCacheValid = true;
}

const std::vector<RegionalStorm>& FieldPageState::storms() const {
    flatten_weather();
    return m_storms;
}
const std::vector<RegionalStrike>& FieldPageState::strikes() const {
    flatten_weather();
    return m_strikes;
}
const std::map<RegionKey, std::uint64_t>& FieldPageState::weather_clocks() const {
    flatten_weather();
    return m_weatherClocks;
}
std::span<const std::size_t> FieldPageState::storm_indices(RegionKey owner) const {
    flatten_weather();
    const auto found = m_ownerStorms.find(owner);
    return found == m_ownerStorms.end() ? std::span<const std::size_t>{} : found->second;
}

void FieldPageState::copy_weather_from(const FieldPageState& source) {
    m_weatherOwners = source.m_weatherOwners;
    m_stormIdentities = source.m_stormIdentities;
    m_stormCount = source.m_stormCount;
    m_strikeCount = source.m_strikeCount;
    m_clockCount = source.m_clockCount;
    m_weatherBase = nullptr;
    invalidate_weather_cache();
}

void FieldPageState::begin_weather_update(const FieldPageState& source) {
    m_weatherBase = &source;
    m_stagedWeatherRecords = 0;
    m_stormCount = source.m_stormCount;
    m_strikeCount = source.m_strikeCount;
    m_clockCount = source.m_clockCount;
    invalidate_weather_cache();
}

FieldPageState::OwnerWeather& FieldPageState::stage_weather_owner(RegionKey owner) {
    invalidate_weather_cache();
    const auto found = m_weatherOwners.find(owner);
    if (found != m_weatherOwners.end()) {
        return found->second;
    }
    OwnerWeather weather;
    if (m_weatherBase) {
        if (const auto* previous = m_weatherBase->owner_weather(owner)) {
            weather = *previous;
        }
    }
    m_stagedWeatherRecords += weather.storms.size() + weather.strikes.size() +
                              static_cast<std::size_t>(weather.clock.has_value());
    invalidate_weather_cache();
    return m_weatherOwners.emplace(owner, std::move(weather)).first->second;
}

bool FieldPageState::has_storm_identity(std::uint64_t tick, std::uint32_t salt) const {
    const StormIdentity identity{tick, salt};
    if (m_stormIdentities.contains(identity)) {
        return true;
    }
    if (!m_weatherBase) {
        return false;
    }
    const auto found = m_weatherBase->m_stormIdentities.find(identity);
    if (found == m_weatherBase->m_stormIdentities.end()) {
        return false;
    }
    const auto replacement = m_weatherOwners.find(found->second);
    if (replacement == m_weatherOwners.end()) {
        return true;
    }
    return std::any_of(replacement->second.storms.begin(),
                       replacement->second.storms.end(),
                       [&identity](const auto& storm) { return StormOrder(storm) == identity; });
}

bool FieldPageState::prepare_weather_update() {
    m_weatherValidationVisits = 0;
    auto storms = m_weatherBase ? m_weatherBase->storm_count() : 0;
    auto strikes = m_weatherBase ? m_weatherBase->strike_count() : 0;
    auto clocks = m_weatherBase ? m_weatherBase->weather_clock_count() : 0;
    std::map<StormIdentity, RegionKey> identities;
    for (auto& [owner, weather] : m_weatherOwners) {
        m_weatherValidationVisits += weather.storms.size() + weather.strikes.size() +
                                     static_cast<std::size_t>(weather.clock.has_value());
        if (!ValidOwner(owner) || weather.storms.size() > kMaxOwnerStorms ||
            weather.strikes.size() > kMaxOwnerStrikes ||
            (weather.clock && *weather.clock >= WorldClock::kTickLimit)) {
            return false;
        }
        if (m_weatherBase) {
            if (const auto* previous = m_weatherBase->owner_weather(owner)) {
                storms -= previous->storms.size();
                strikes -= previous->strikes.size();
                clocks -= static_cast<std::size_t>(previous->clock.has_value());
            }
        }
        storms += weather.storms.size();
        strikes += weather.strikes.size();
        clocks += static_cast<std::size_t>(weather.clock.has_value());
        std::sort(weather.storms.begin(), weather.storms.end(), [](const auto& a, const auto& b) {
            return StormOrder(a) < StormOrder(b);
        });
        std::sort(weather.strikes.begin(), weather.strikes.end(), [](const auto& a, const auto& b) {
            return StrikeOrder(a) < StrikeOrder(b);
        });
        for (const auto& storm : weather.storms) {
            const auto identity = StormOrder(storm);
            if (storm.owner != owner || !ValidStorm(storm) ||
                !identities.emplace(identity, owner).second) {
                return false;
            }
            if (m_weatherBase) {
                const auto existing = m_weatherBase->m_stormIdentities.find(identity);
                if (existing != m_weatherBase->m_stormIdentities.end() &&
                    !m_weatherOwners.contains(existing->second)) {
                    return false;
                }
            }
        }
        for (std::size_t i = 0; i < weather.strikes.size(); ++i) {
            const auto& strike = weather.strikes[i];
            if (strike.owner != owner || !ValidStrike(strike) ||
                (i != 0 && StrikeOrder(weather.strikes[i - 1]) == StrikeOrder(strike))) {
                return false;
            }
        }
    }
    if (storms > kMaxStorms || strikes > kMaxStrikes || clocks > kMaxWeatherClocks) {
        return false;
    }
    m_stormIdentities.swap(identities);
    m_stormCount = storms;
    m_strikeCount = strikes;
    m_clockCount = clocks;
    invalidate_weather_cache();
    return true;
}

void FieldPageState::adopt_weather_state(FieldPageState& staged) noexcept {
    if (!staged.m_weatherBase) {
        m_weatherBase = nullptr;
        m_weatherOwners.swap(staged.m_weatherOwners);
        m_stormIdentities.swap(staged.m_stormIdentities);
    } else {
        // Nodes and vectors were allocated and validated before ledger admission.
        for (const auto& [owner, weather] : staged.m_weatherOwners) {
            (void)weather;
            const auto previous = m_weatherOwners.find(owner);
            if (previous != m_weatherOwners.end()) {
                for (const auto& storm : previous->second.storms) {
                    m_stormIdentities.erase(StormOrder(storm));
                }
                m_weatherOwners.erase(previous);
            }
        }
        // Empty replacements remove an owner rather than accumulating vacant authority nodes.
        for (auto owner = staged.m_weatherOwners.begin(); owner != staged.m_weatherOwners.end();) {
            if (owner->second.storms.empty() && owner->second.strikes.empty() &&
                !owner->second.clock) {
                owner = staged.m_weatherOwners.erase(owner);
            } else {
                ++owner;
            }
        }
        m_weatherOwners.merge(staged.m_weatherOwners);
        m_stormIdentities.merge(staged.m_stormIdentities);
    }
    m_stormCount = staged.m_stormCount;
    m_strikeCount = staged.m_strikeCount;
    m_clockCount = staged.m_clockCount;
    staged.m_weatherBase = nullptr;
    invalidate_weather_cache();
}

FieldPageState
FieldPageState::scheduled_snapshot(const std::map<RegionKey, ActiveRegionRecord>& records,
                                   std::span<const RegionKey> due,
                                   std::uint64_t tick) const {
    const std::set<RegionKey> due_keys(due.begin(), due.end());
    std::vector<RegionKey> participants;
    for (const auto& [owner, record] : records) {
        if (record.state == RegionState::Frozen) {
            continue;
        }
        const bool common = record.cadence_shift < 63 &&
                            (tick & ((std::uint64_t{1} << record.cadence_shift) - 1)) == 0;
        if (due_keys.contains(owner) || common) {
            participants.push_back(owner);
        }
    }
    return scheduled_snapshot(participants);
}

std::vector<FieldPageKey>
FieldPageState::scheduled_page_keys(std::span<const RegionKey> participants) {
    std::vector<FieldPageKey> keys;
    // Each participating owner contributes at most nine keys, including duplicates.
    if (participants.size() > keys.max_size() / 9) {
        throw std::length_error("Scheduled field page capacity exceeded");
    }
    keys.reserve(participants.size() * 9);
    for (const auto owner : participants) {
        const auto x = AxisCellRange(owner.x), z = AxisCellRange(owner.z);
        if (x.lo > x.hi || z.lo > z.hi)
            continue;
        for (auto pz = FloorDiv(z.lo, kPageSpan); pz <= FloorDiv(z.hi, kPageSpan); ++pz)
            for (auto px = FloorDiv(x.lo, kPageSpan); px <= FloorDiv(x.hi, kPageSpan); ++px)
                keys.push_back({static_cast<std::int32_t>(px), static_cast<std::int32_t>(pz)});
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

FieldPageState FieldPageState::scheduled_snapshot(std::span<const RegionKey> participants) const {
    const auto keys = scheduled_page_keys(participants);
    FieldPageState snapshot;
    snapshot.m_activationBase = this;
    for (const auto key : keys) {
        const auto page = m_pages.find(key);
        if (page != m_pages.end())
            snapshot.m_pages.emplace_hint(snapshot.m_pages.end(), key, page->second);
    }
    return snapshot;
}

FieldPageState FieldPageState::scheduled_candidate(std::span<const RegionKey> participants,
                                                   ScheduledFieldBuffers& buffers) const {
    const auto keys = scheduled_page_keys(participants);
    buffers.sealed.clear();
    FieldPageState candidate;
    candidate.m_activationBase = this;
    for (const auto key : keys) {
        const auto page = m_pages.find(key);
        if (page == m_pages.end()) {
            continue;
        }
        buffers.sealed.push_back(key);
        // Prefer this page's own retired node, then any other.
        auto spare = buffers.spare.find(key);
        if (spare == buffers.spare.end()) {
            spare = buffers.spare.begin();
        }
        if (spare == buffers.spare.end()) {
            candidate.m_pages.emplace_hint(candidate.m_pages.end(), key, page->second);
            ++buffers.page_allocations;
            continue;
        }
        auto node = buffers.spare.extract(spare);
        node.key() = key;
        node.mapped() = page->second;
        candidate.m_pages.insert(candidate.m_pages.end(), std::move(node));
    }
    return candidate;
}

std::map<RegionKey, std::uint64_t>
FieldPageState::step_scheduled(const std::map<RegionKey, ActiveRegionRecord>& records,
                               std::span<const RegionKey> due,
                               std::uint64_t world_seed,
                               std::uint64_t tick,
                               const FieldPageState& live,
                               ScheduledFieldBuffers& buffers) {
    if (&live == this || live.m_pages.size() < buffers.sealed.size()) {
        throw std::logic_error("Scheduled fields need a candidate separate from the live pages");
    }
    std::vector<SealedPage> sealed;
    sealed.reserve(buffers.sealed.size());
    for (const auto key : buffers.sealed) {
        sealed.push_back({key, &live.m_pages.at(key)});
    }
    return StepSealedPages(m_pages, sealed, records, due, world_seed, tick, &buffers);
}

bool FieldPageState::replace_weather(const std::vector<RegionalStorm>& storms,
                                     const std::vector<RegionalStrike>& strikes) {
    if (storms.size() > kMaxStorms || strikes.size() > kMaxStrikes) {
        return false;
    }
    FieldPageState next;
    for (const auto& [owner, age] : weather_clocks()) {
        if (!next.set_weather_age(owner, age)) {
            return false;
        }
    }
    for (const auto& storm : storms) {
        next.m_weatherOwners[storm.owner].storms.push_back(storm);
    }
    for (const auto& strike : strikes) {
        next.m_weatherOwners[strike.owner].strikes.push_back(strike);
    }
    if (!next.prepare_weather_update()) {
        return false;
    }
    adopt_weather_state(next);
    return true;
}
bool FieldPageState::replace_weather(const std::vector<RegionalStorm>& storms,
                                     const std::vector<RegionalStrike>& strikes,
                                     const std::map<RegionKey, std::uint64_t>& clocks) {
    FieldPageState next;
    for (const auto& [owner, age] : clocks) {
        if (!next.set_weather_age(owner, age)) {
            return false;
        }
    }
    if (!next.replace_weather(storms, strikes)) {
        return false;
    }
    adopt_weather_state(next);
    return true;
}
bool FieldPageState::set_scent(ScentCellKey key, const ScentCell& values) {
    if (!ValidScent(key, values))
        return false;
    const bool zero =
        std::all_of(values.begin(), values.end(), [](auto bits) { return bits == 0; });
    if (zero) {
        ClearScentFloor(m_scentFloors, key);
        m_scent.erase(key);
        return true;
    }
    if (!m_scent.contains(key) && m_scent.size() == kMaxScentCells)
        return false;
    m_scent[key] = values;
    ClearScentFloor(m_scentFloors, key);
    return true;
}
namespace {
// Each owner consists of 32 complete page columns. Do not walk dormant pages in
// the same X stripe, even when a channel has no initialized cells for this owner.
template<typename Pages, typename Visit>
void VisitFoliageColumns(Pages& pages, RegionKey owner, const Visit& visit) {
    if (owner.x < -32768 || owner.x > 32767 || owner.z < -32768 || owner.z > 32767) {
        return;
    }
    for (int offset = 0; offset < 32; ++offset) {
        const auto x = owner.x * 32 + offset;
        const auto z = owner.z * 32;
        const auto first = pages.lower_bound({x, z});
        auto last = first;
        while (last != pages.end() && last->first.x == x && last->first.z < z + 32) {
            ++last;
        }
        if (first != last) {
            visit(first, last);
        }
    }
}
} // namespace

std::size_t FieldPageState::capture_foliage_owner(const FieldPageState& live, RegionKey owner) {
    std::size_t copied = 0;
    const auto capture = [&](FoliageFieldPages& target, const FoliageFieldPages& source) {
        VisitFoliageColumns(source.m_pages, owner, [&](auto first, auto last) {
            for (; first != last; ++first) {
                if (target.m_pages.size() >= FoliageFieldPages::kMaxPages &&
                    !target.m_pages.contains(first->first)) {
                    throw std::length_error("Foliage staging refused");
                }
                auto& page = target.m_pages[first->first];
                page = first->second;
                page.dirty = false;
                ++copied;
            }
            ++target.m_revision;
            ++target.m_edgeRevision;
        });
    };
    capture(m_soil, live.m_soil);
    capture(m_irrigation, live.m_irrigation);
    return copied;
}

void FieldPageState::discard_foliage_owner(RegionKey owner) {
    for (auto* channel : {&m_soil, &m_irrigation}) {
        VisitFoliageColumns(channel->m_pages, owner, [&](auto first, auto last) {
            channel->m_pages.erase(first, last);
            ++channel->m_revision;
            ++channel->m_edgeRevision;
        });
    }
}

void FieldPageState::prepare_foliage_changes(FieldPageState& changes) {
    const auto prepare = [](FoliageFieldPages& source, FoliageFieldPages& delta) {
        // Adoption transfers new nodes and leaves existing ones here. Retain those
        // allocations for consecutive changes to the same pages.
        auto out = delta.m_pages.begin();
        for (auto& [key, page] : source.m_pages) {
            if (!page.dirty) {
                continue;
            }
            while (out != delta.m_pages.end() && out->first < key) {
                out = delta.m_pages.erase(out);
            }
            if (out != delta.m_pages.end() && out->first == key) {
                out->second = page;
                ++out;
            } else {
                delta.m_pages.emplace_hint(out, key, page);
            }
            page.dirty = false;
        }
        delta.m_pages.erase(out, delta.m_pages.end());
    };
    prepare(m_soil, changes.m_soil);
    prepare(m_irrigation, changes.m_irrigation);
}

FieldPageState FieldPageState::foliage_snapshot() const {
    FieldPageState snapshot;
    snapshot.m_soil = m_soil;
    snapshot.m_irrigation = m_irrigation;
    return snapshot;
}

void FieldPageState::restore_foliage(FieldPageState&& snapshot) noexcept {
    m_soil.replace(std::move(snapshot.m_soil));
    m_irrigation.replace(std::move(snapshot.m_irrigation));
}

bool FieldPageState::update_scent(std::span<const std::pair<ScentCellKey, ScentCell>> updates) {
    // Preflight the ordered admissions and allocate new nodes before touching authority.
    // Existing concentrations (the usual dense-domain case) update without a map copy.
    std::map<ScentCellKey, ScentCell> admitted;
    std::optional<ScentCellKey> previous;
    auto size = m_scent.size();
    for (const auto& [key, values] : updates) {
        if ((previous && std::tie(key.z, key.x) <= std::tie(previous->z, previous->x)) ||
            !ValidScent(key, values))
            return false;
        previous = key;
        const bool exists = m_scent.contains(key);
        const bool zero =
            std::all_of(values.begin(), values.end(), [](auto bits) { return bits == 0; });
        if (zero) {
            if (exists)
                --size;
        } else if (!exists) {
            if (size == kMaxScentCells)
                return false;
            ++size;
            admitted.emplace(key, values);
        }
    }
    for (const auto& [key, values] : updates) {
        ClearScentFloor(m_scentFloors, key);
        const bool zero =
            std::all_of(values.begin(), values.end(), [](auto bits) { return bits == 0; });
        if (zero)
            m_scent.erase(key);
        else if (const auto found = m_scent.find(key); found != m_scent.end())
            found->second = values;
        else
            m_scent.insert(admitted.extract(key));
    }
    return true;
}
namespace {
bool ZeroScent(const ScentCell& values) {
    return std::all_of(values.begin(), values.end(), [](auto bits) { return bits == 0; });
}
ScentCellKey ScentBlock(ScentCellKey key) {
    return {static_cast<std::int32_t>(FloorDiv(key.x, 8) * 8),
            static_cast<std::int32_t>(FloorDiv(key.z, 8) * 8)};
}
std::uint64_t ScentBit(ScentCellKey key) {
    const auto block = ScentBlock(key);
    return std::uint64_t{1} << ((key.x - block.x) * 8 + key.z - block.z);
}
void ClearScentFloor(std::map<ScentCellKey, ScentCell>& floors, ScentCellKey key) {
    const auto found = floors.find(ScentBlock(key));
    if (found == floors.end()) {
        return;
    }
    for (auto& mask : found->second) {
        mask &= ~ScentBit(key);
    }
    if (ZeroScent(found->second)) {
        floors.erase(found);
    }
}
bool ValidScentFloor(const std::map<ScentCellKey, ScentCell>& sparse,
                     ScentCellKey key,
                     const ScentCell& masks) {
    if (key != ScentBlock(key) || !ValidScent(key, {}) || ZeroScent(masks)) {
        return false;
    }
    for (int x = 0; x < 8; ++x) {
        for (int z = 0; z < 8; ++z) {
            const ScentCellKey cell{key.x + x, key.z + z};
            const auto found = sparse.find(cell);
            if (found == sparse.end()) {
                continue;
            }
            for (std::size_t channel = 0; channel < masks.size(); ++channel) {
                if ((masks[channel] & ScentBit(cell)) != 0 && found->second[channel] != 0) {
                    return false;
                }
            }
        }
    }
    return true;
}
// Only called at capacity. A shared budget bounds scans even when every owner is protected.
bool RetireScentHistory(const std::map<ScentCellKey, ScentCell>& source,
                        ScentCellKey origin,
                        int side,
                        int width,
                        std::size_t excess,
                        const ActiveRegionLedger::OwnershipProbe& can_retire,
                        std::size_t& budget,
                        std::vector<std::pair<ScentCellKey, ScentCell>>& changes,
                        std::size_t& visits) {
    for (auto found = source.begin(); excess != 0 && budget != 0 && found != source.end();
         ++found) {
        --budget;
        ++visits;
        const auto key = found->first;
        const bool intersects = key.x < origin.x + side && key.z < origin.z + side &&
                                key.x + width > origin.x && key.z + width > origin.z;
        if (!intersects && can_retire(FieldPageState::region_of_scent_cell(key))) {
            changes.emplace_back(key, ScentCell{});
            --excess;
        }
    }
    return excess == 0;
}
void CountRetiredScentWork(const std::map<ScentCellKey, ScentCell>& floors,
                           std::span<const std::pair<ScentCellKey, ScentCell>> retired_cells,
                           std::span<const std::pair<ScentCellKey, ScentCell>> retired_blocks,
                           ScentWindowWork& work) {
    if (retired_cells.empty() && retired_blocks.empty()) {
        return;
    }
    auto& entries = work.retirement_entries;
    entries.reserve(work.count + retired_cells.size() + retired_blocks.size());
    entries.insert(entries.end(), work.begin(), work.end());
    // Membership must not depend on how the retired cells were collected.
    std::vector<ScentCellKey> retired_keys;
    retired_keys.reserve(retired_cells.size());
    for (const auto& [key, values] : retired_cells) {
        (void)values;
        retired_keys.push_back(key);
        entries.emplace_back(FieldPageState::region_of_scent_cell(key), 1);
    }
    std::sort(retired_keys.begin(), retired_keys.end());
    for (const auto& [key, values] : retired_blocks) {
        (void)values;
        const auto& masks = floors.find(key)->second;
        auto bits = masks[0] | masks[1] | masks[2] | masks[3];
        std::uint64_t updates = 0;
        while (bits != 0) {
            const auto bit = std::countr_zero(bits);
            const ScentCellKey cell{key.x + bit / 8, key.z + bit % 8};
            // Count a changed cell once, even if both explicit channels and floor masks retire.
            updates += static_cast<std::uint64_t>(
                !std::binary_search(retired_keys.begin(), retired_keys.end(), cell));
            bits &= bits - 1;
        }
        if (updates != 0) {
            // Aligned 8 x 8 floor blocks cannot cross a 512-cell ownership boundary.
            entries.emplace_back(FieldPageState::region_of_scent_cell(key), updates);
        }
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    std::size_t count = 0;
    for (const auto& entry : entries) {
        if (count != 0 && entries[count - 1].first == entry.first) {
            entries[count - 1].second += entry.second;
        } else {
            entries[count++] = entry;
        }
    }
    entries.resize(count);
    work.count = count;
}
void AdoptScentChanges(std::map<ScentCellKey, ScentCell>& live,
                       std::vector<std::pair<ScentCellKey, ScentCell>>& changes,
                       std::map<ScentCellKey, ScentCell>& admitted) noexcept {
    for (const auto& [key, values] : changes) {
        if (ZeroScent(values)) {
            live.erase(key);
        } else {
            live.find(key)->second = values;
        }
    }
    changes.clear();
    live.merge(admitted);
}
} // namespace

void ScentWindowWork::add(RegionKey owner) {
    if (!retirement_entries.empty()) {
        auto found = std::lower_bound(
            retirement_entries.begin(),
            retirement_entries.end(),
            owner,
            [](const auto& entry, RegionKey target) { return entry.first < target; });
        if (found == retirement_entries.end() || found->first != owner) {
            found = retirement_entries.emplace(found, owner, 0);
        }
        ++found->second;
        count = retirement_entries.size();
        return;
    }
    std::size_t index = 0;
    while (index < count && entries[index].first < owner) {
        ++index;
    }
    if (index == count || entries[index].first != owner) {
        for (auto at = count; at > index; --at) {
            entries[at] = entries[at - 1];
        }
        entries[index] = {owner, 0};
        ++count;
    }
    ++entries[index].second;
}

ScentCell FieldPageState::scent_at(ScentCellKey key) const {
    const auto cell = m_scent.find(key);
    ScentCell values = cell == m_scent.end() ? ScentCell{} : cell->second;
    const auto floor = m_scentFloors.find(ScentBlock(key));
    if (floor != m_scentFloors.end()) {
        const auto bit = ScentBit(key);
        for (std::size_t channel = 0; channel < values.size(); ++channel) {
            if ((floor->second[channel] & bit) != 0) {
                values[channel] = std::bit_cast<std::uint64_t>(kScentFloor);
            }
        }
    }
    return values;
}

bool FieldPageState::capture_scent_window(ScentCellKey origin,
                                          int side,
                                          std::span<const ScentCell> cells,
                                          std::map<RegionKey, std::uint64_t>& work) {
    const auto previous_visits = m_scentCaptureVisits;
    if (!stage_scent_window(*this, origin, side, cells, work)) {
        return false;
    }
    adopt_scent_state(*this);
    m_scentCaptureVisits = previous_visits;
    return true;
}

bool FieldPageState::stage_scent_window(const FieldPageState& source,
                                        ScentCellKey origin,
                                        int side,
                                        std::span<const ScentCell> cells,
                                        std::map<RegionKey, std::uint64_t>& work) {
    ScentWindowWork completed;
    if (!stage_scent_window(source, origin, side, cells, completed)) {
        return false;
    }
    auto& result = m_scentChanges.work_scratch;
    // At most four near owners plus the bounded retirement owner list.
    auto entry = result.begin();
    for (const auto& [owner, count] : completed) {
        while (entry != result.end() && entry->first < owner) {
            entry = result.erase(entry);
        }
        result.insert_or_assign(owner, count);
        if (entry != result.end() && entry->first == owner) {
            ++entry;
        }
    }
    result.erase(entry, result.end());
    work.swap(result);
    return true;
}

bool FieldPageState::stage_scent_window(const FieldPageState& source,
                                        ScentCellKey origin,
                                        int side,
                                        std::span<const ScentCell> cells,
                                        ScentWindowWork& work,
                                        const ActiveRegionLedger::OwnershipProbe& can_retire) {
    if (side < 1 || side > 128 ||
        cells.size() != static_cast<std::size_t>(side) * static_cast<std::size_t>(side) ||
        origin.x > std::numeric_limits<std::int32_t>::max() - (side - 1) ||
        origin.z > std::numeric_limits<std::int32_t>::max() - (side - 1)) {
        return false;
    }
    if (origin.x >= kScentLimit || origin.z >= kScentLimit ||
        origin.x + (side - 1) < -kScentLimit || origin.z + (side - 1) < -kScentLimit) {
        return false;
    }
    auto& changes = m_scentChanges.scratch;
    auto& floor_changes = m_scentChanges.floor_scratch;
    changes.clear();
    floor_changes.clear();
    changes.reserve(cells.size() * 2);
    // A 128-cell window intersects at most 17 x 17 aligned blocks.
    struct Block {
        ScentCellKey key;
        ScentCell before{}, after{};
    };
    std::array<Block, 17 * 17> blocks{};
    const auto first = ScentBlock(origin);
    const auto last = ScentBlock({origin.x + side - 1, origin.z + side - 1});
    const int columns = (last.z - first.z) / 8 + 1;
    std::size_t block_count = 0;
    for (int x = first.x; x <= last.x; x += 8) {
        for (int z = first.z; z <= last.z; z += 8) {
            auto& block = blocks[block_count++];
            block.key = {x, z};
            const auto found = source.m_scentFloors.find(block.key);
            if (found != source.m_scentFloors.end()) {
                block.before = block.after = found->second;
            }
        }
    }
    floor_changes.reserve(block_count * 2);
    auto& admitted = m_scentChanges.admitted;
    auto& floor_admitted = m_scentChanges.floor_admitted;
    admitted.clear();
    floor_admitted.clear();
    ScentWindowWork completed;
    std::size_t added = 0, removed = 0, visits = 0;
    for (int x = 0; x < side; ++x) {
        auto found = source.m_scent.lower_bound({origin.x + x, origin.z});
        for (int z = 0; z < side; ++z) {
            ++visits;
            const ScentCellKey key{origin.x + x, origin.z + z};
            const auto& input = cells[static_cast<std::size_t>(x) * static_cast<std::size_t>(side) +
                                      static_cast<std::size_t>(z)];
            // Zero cells outside the domain are allowed when a window straddles its edge.
            if (!ValidScent(key, input)) {
                if (ZeroScent(input)) {
                    continue;
                }
                return false;
            }
            const bool exists = found != source.m_scent.end() && found->first == key;
            const auto current = exists ? found++ : source.m_scent.end();
            auto& block = blocks[static_cast<std::size_t>((key.x - first.x) / 8 * columns +
                                                          (key.z - first.z) / 8)];
            const auto bit = ScentBit(key);
            ScentCell previous = exists ? current->second : ScentCell{};
            for (std::size_t channel = 0; channel < previous.size(); ++channel) {
                if ((block.before[channel] & bit) != 0) {
                    previous[channel] = std::bit_cast<std::uint64_t>(kScentFloor);
                }
            }
            // Preserve an unchanged cell's encoding too, including frozen legacy authority.
            if (previous == input) {
                continue;
            }
            completed.add(region_of_scent_cell(key));
            auto values = input;
            for (std::size_t channel = 0; channel < values.size(); ++channel) {
                block.after[channel] &= ~bit;
                if (values[channel] == std::bit_cast<std::uint64_t>(kScentFloor)) {
                    block.after[channel] |= bit;
                    values[channel] = 0;
                }
            }
            const bool zero = ZeroScent(values);
            if ((exists && current->second == values) || (!exists && zero)) {
                continue;
            }
            added += static_cast<std::size_t>(!exists);
            removed += static_cast<std::size_t>(exists && zero);
            if (exists) {
                changes.emplace_back(key, values);
            } else {
                admitted.emplace_hint(admitted.end(), key, values);
            }
        }
    }
    std::size_t floor_size = source.m_scentFloors.size();
    for (std::size_t index = 0; index < block_count; ++index) {
        const auto& block = blocks[index];
        if (block.before == block.after) {
            continue;
        }
        if (ZeroScent(block.before)) {
            floor_admitted.emplace_hint(floor_admitted.end(), block.key, block.after);
            ++floor_size;
        } else {
            floor_changes.emplace_back(block.key, block.after);
            floor_size -= static_cast<std::size_t>(ZeroScent(block.after));
        }
    }
    const auto size = source.m_scent.size() + added - removed;
    const auto excess = size > kMaxScentCells ? size - kMaxScentCells : 0;
    const auto floor_excess =
        floor_size > kMaxScentFloorBlocks ? floor_size - kMaxScentFloorBlocks : 0;
    if ((excess != 0 || floor_excess != 0) && !can_retire) {
        return false;
    }
    auto retirement_budget = cells.size() * 2;
    const auto changed_cells = changes.size();
    const auto changed_blocks = floor_changes.size();
    if (!RetireScentHistory(source.m_scent,
                            origin,
                            side,
                            1,
                            excess,
                            can_retire,
                            retirement_budget,
                            changes,
                            visits) ||
        !RetireScentHistory(source.m_scentFloors,
                            origin,
                            side,
                            8,
                            floor_excess,
                            can_retire,
                            retirement_budget,
                            floor_changes,
                            visits)) {
        return false;
    }
    CountRetiredScentWork(source.m_scentFloors,
                          std::span(changes).subspan(changed_cells),
                          std::span(floor_changes).subspan(changed_blocks),
                          completed);
    m_scentChanges.changes.swap(changes);
    m_scentChanges.floors.swap(floor_changes);
    m_scentUpdates.swap(admitted);
    m_scentFloorUpdates.swap(floor_admitted);
    m_scentCaptureVisits = visits;
    work = std::move(completed);
    return true;
}

void FieldPageState::adopt_scent_state(FieldPageState& staged) noexcept {
    AdoptScentChanges(m_scent, staged.m_scentChanges.changes, staged.m_scentUpdates);
    AdoptScentChanges(m_scentFloors, staged.m_scentChanges.floors, staged.m_scentFloorUpdates);
}

RegionKey FieldPageState::region_of_scent_cell(ScentCellKey key) {
    return {static_cast<std::int32_t>(
                FloorDiv(static_cast<std::int64_t>(key.x) * 1000 + 500, kRegionMm)),
            static_cast<std::int32_t>(
                FloorDiv(static_cast<std::int64_t>(key.z) * 1000 + 500, kRegionMm))};
}
bool FieldPageState::owns_evolution_state(RegionKey key) const {
    if (m_soil.owns_region(key) || m_irrigation.owns_region(key))
        return true;
    if (owns_weather(key))
        return true;
    return VisitRegionScent(m_scent, key, [](ScentCellKey, const ScentCell&) { return true; }) ||
           VisitRegionScent(
               m_scentFloors, key, [](ScentCellKey, const ScentCell&) { return true; });
}
bool FieldPageState::set_weather_age(RegionKey owner, std::uint64_t active_age) {
    const auto* previous = owner_weather(owner);
    const bool exists = previous && previous->clock.has_value();
    if (!ValidOwner(owner) || active_age >= WorldClock::kTickLimit ||
        (!exists && m_clockCount == kMaxWeatherClocks)) {
        return false;
    }
    stage_weather_owner(owner).clock = active_age;
    if (!exists) {
        ++m_clockCount;
    }
    invalidate_weather_cache();
    return true;
}
std::string FieldPageState::serialize() const {
    flatten_weather();
    if (empty())
        return {};
    std::string out = kMagic;
    AppendLe(out, m_scentFloors.empty() ? kFormatVersion : 3, 2);
    AppendLe(out, kChannelMask, 2);
    AppendLe(
        out,
        static_cast<unsigned>(!m_pages.empty()) + static_cast<unsigned>(!m_storms.empty()) +
            static_cast<unsigned>(!m_strikes.empty()) + static_cast<unsigned>(!m_scent.empty()) +
            static_cast<unsigned>(!m_weatherClocks.empty()) +
            static_cast<unsigned>(!m_soil.empty()) + static_cast<unsigned>(!m_irrigation.empty()) +
            static_cast<unsigned>(!m_scentFloors.empty()),
        4);
    std::string records;
    for (const auto& [key, page] : m_pages)
        AppendPage(records, key, page);
    AppendSection(out, 1, m_pages.size(), records);
    records.clear();
    for (const auto& storm : m_storms)
        AppendStorm(records, storm);
    AppendSection(out, 2, m_storms.size(), records);
    records.clear();
    for (const auto& strike : m_strikes)
        AppendStrike(records, strike);
    AppendSection(out, 3, m_strikes.size(), records);
    records.clear();
    for (const auto& [key, cell] : m_scent)
        AppendScent(records, key, cell);
    AppendSection(out, 4, m_scent.size(), records);
    records.clear();
    AppendSection(out, 5, m_soil.pages().size(), m_soil.records());
    AppendSection(out, 6, m_irrigation.pages().size(), m_irrigation.records());
    for (const auto& [owner, active_age] : m_weatherClocks) {
        AppendLe(records, static_cast<std::uint32_t>(owner.x), 4);
        AppendLe(records, static_cast<std::uint32_t>(owner.z), 4);
        AppendLe(records, active_age, 8);
    }
    AppendSection(out, 7, m_weatherClocks.size(), records);
    records.clear();
    for (const auto& [key, masks] : m_scentFloors) {
        AppendScent(records, key, masks);
    }
    AppendSection(out, 8, m_scentFloors.size(), records);
    AppendLe(out, Fnv1a64(out), 8);
    return out;
}
bool FieldPageState::parse(const std::string& bytes, FieldPageState& out, std::string& error) {
    error = "field pages: corrupt typed record";
    try {
        if (bytes.size() < kHeaderBytes + kFooterBytes || bytes.size() > kMaxFileBytes ||
            bytes.compare(0, 4, kMagic) != 0 ||
            (ReadLe(bytes, 4, 2) != kFormatVersion && ReadLe(bytes, 4, 2) != 3) ||
            ReadLe(bytes, 6, 2) != kChannelMask)
            return false;
        const auto footer = bytes.size() - kFooterBytes;
        if (ReadLe(bytes, footer, 8) != Fnv1a64(std::string_view(bytes).substr(0, footer)))
            return false;
        const auto sections = ReadLe(bytes, 8, 4);
        if (sections == 0 || sections > 8)
            return false;
        FieldPageState temporary;
        std::vector<RegionalStorm> storms;
        std::vector<RegionalStrike> strikes;
        std::size_t at = kHeaderBytes;
        std::uint64_t previous = 0;
        for (std::uint64_t section = 0; section < sections; ++section) {
            if (footer - at < 10)
                return false;
            const auto type = ReadLe(bytes, at, 2), length = ReadLe(bytes, at + 2, 4),
                       count = ReadLe(bytes, at + 6, 4);
            if (type <= previous || type > 8 || length < 4 || length > footer - at - 6 ||
                count == 0)
                return false;
            previous = type;
            const std::size_t width = type == 1                ? kPageBytes
                                      : type == 2              ? 48
                                      : type == 3              ? 36
                                      : type == 4 || type == 8 ? 40
                                      : type == 5 || type == 6 ? FoliageFieldPages::kRecordBytes
                                                               : 16;
            const std::size_t cap = type == 1                ? kMaxPages
                                    : type == 2              ? kMaxStorms
                                    : type == 3              ? kMaxStrikes
                                    : type == 4              ? kMaxScentCells
                                    : type == 8              ? kMaxScentFloorBlocks
                                    : type == 5 || type == 6 ? FoliageFieldPages::kMaxPages
                                                             : kMaxWeatherClocks;
            if (count > cap || length != 4 + count * width)
                return false;
            const auto records_at = at + 10;
            if (type == 1) {
                if (!DecodePages(bytes,
                                 static_cast<std::size_t>(count),
                                 records_at,
                                 temporary.m_pages,
                                 error))
                    return false;
            } else if (type == 5 || type == 6) {
                auto& foliage = type == 5 ? temporary.m_soil : temporary.m_irrigation;
                const auto limit = type == 5 ? kSoilBaseline : kIrrigationLimit;
                if (!FoliageFieldPages::parse_records(
                        std::string_view(bytes).substr(records_at, count * width),
                        count,
                        limit,
                        foliage))
                    return false;
            } else {
                SectionReader reader(bytes, records_at);
                for (std::uint64_t entry = 0; entry < count; ++entry) {
                    if (type == 2) {
                        RegionalStorm storm;
                        storm.owner = reader.owner();
                        storm.center_x = reader.word();
                        storm.center_z = reader.word();
                        storm.velocity_x = reader.word();
                        storm.velocity_z = reader.word();
                        storm.intensity = reader.word();
                        storm.spawn_tick = reader.read(8);
                        storm.lifetime_ticks = reader.word();
                        storm.seed_salt = reader.word();
                        storm.active_age = reader.word();
                        storms.push_back(storm);
                    } else if (type == 3) {
                        RegionalStrike strike;
                        strike.owner = reader.owner();
                        strike.strike_tick = reader.read(8);
                        strike.world_x = reader.word();
                        strike.world_z = reader.word();
                        strike.magnitude = reader.word();
                        strike.storm_salt = reader.word();
                        strike.active_age = reader.word();
                        strikes.push_back(strike);
                    } else if (type == 7) {
                        const RegionKey owner = reader.owner();
                        const auto age = reader.read(8);
                        if (!temporary.set_weather_age(owner, age))
                            return false;
                    } else {
                        const ScentCellKey key{std::bit_cast<std::int32_t>(reader.word()),
                                               std::bit_cast<std::int32_t>(reader.word())};
                        ScentCell values{};
                        for (auto& value : values)
                            value = reader.read(8);
                        if (type == 8) {
                            if (!ValidScentFloor(temporary.m_scent, key, values) ||
                                temporary.m_scentFloors.contains(key)) {
                                return false;
                            }
                            temporary.m_scentFloors.emplace(key, values);
                        } else if (!temporary.set_scent(key, values)) {
                            return false;
                        }
                    }
                }
            }
            at += 6 + static_cast<std::size_t>(length);
        }
        if (at != footer || !temporary.replace_weather(storms, strikes) ||
            temporary.serialize() != bytes)
            return false;
        out = std::move(temporary);
        error.clear();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string FieldPageState::canonical_bytes() const {
    if (empty())
        return {};
    return std::string(m_scentFloors.empty() ? "field_pages:v2:" : "field_pages:v3:") + serialize();
}

std::string FieldPageState::ambient_bytes(std::uint8_t channels,
                                          bool weather,
                                          const FieldPageState* overlay) const {
    std::string out;
    // Merge the ordered keys so pages first admitted by this tick hash exactly as
    // they will after publication. Each store is bounded by kMaxPages.
    auto live = m_pages.begin();
    const auto& updates = overlay ? overlay->m_pages : m_pages;
    auto update = overlay ? updates.begin() : updates.end();
    while (live != m_pages.end() || update != updates.end()) {
        const bool use_update =
            update != updates.end() && (live == m_pages.end() || update->first <= live->first);
        const auto& [key, stored_page] = use_update ? *update : *live;
        const auto* page = &stored_page;
        AppendLe(out, static_cast<std::uint32_t>(key.x), 4);
        AppendLe(out, static_cast<std::uint32_t>(key.z), 4);
        for (const auto mask : page->mask)
            AppendLe(out, mask, 8);
        for (int channel = 0; channel < kChannels; ++channel)
            if ((channels & (1u << channel)) != 0)
                for (const auto word : page->cells[static_cast<std::size_t>(channel)])
                    AppendLe(out, word, 2);
        if (live != m_pages.end() && live->first == key)
            ++live;
        if (use_update)
            ++update;
    }
    if (weather) {
        const auto& fields = overlay ? *overlay : *this;
        fields.flatten_weather();
        std::string records;
        for (const auto& storm : fields.m_storms)
            AppendStorm(records, storm);
        AppendSection(out, 2, fields.m_storms.size(), records);
        records.clear();
        for (const auto& strike : fields.m_strikes)
            AppendStrike(records, strike);
        AppendSection(out, 3, fields.m_strikes.size(), records);
        records.clear();
        for (const auto& [owner, age] : fields.m_weatherClocks) {
            AppendLe(records, static_cast<std::uint32_t>(owner.x), 4);
            AppendLe(records, static_cast<std::uint32_t>(owner.z), 4);
            AppendLe(records, age, 8);
        }
        AppendSection(out, 7, fields.m_weatherClocks.size(), records);
    }
    return out;
}

std::string FieldPageState::region_bytes(RegionKey key) const {
    std::string out;
    for (const auto& [cell_x, cell_z] : cells_of_region(key)) {
        const CellSlot slot = CellSlotOf(cell_x, cell_z);
        const FieldPage* page = InitializedPage(m_pages, slot);
        if (page == nullptr) {
            continue;
        }
        AppendLe(out, static_cast<std::uint32_t>(cell_x), 4);
        AppendLe(out, static_cast<std::uint32_t>(cell_z), 4);
        for (const auto& channel : page->cells) {
            AppendLe(out, channel[slot.index], 2);
        }
    }
    std::string storms, strikes, scent;
    std::size_t storm_count = 0, strike_count = 0, scent_count = 0;
    const auto* weather = owner_weather(key);
    if (weather) {
        for (const auto& storm : weather->storms) {
            AppendStorm(storms, storm);
            ++storm_count;
        }
        for (const auto& strike : weather->strikes) {
            AppendStrike(strikes, strike);
            ++strike_count;
        }
    }
    VisitRegionScent(m_scent, key, [&](ScentCellKey cell, const ScentCell& values) {
        AppendScent(scent, cell, values);
        ++scent_count;
        return false;
    });
    std::string floors;
    std::size_t floor_count = 0;
    VisitRegionScent(m_scentFloors, key, [&](ScentCellKey block, const ScentCell& masks) {
        AppendScent(floors, block, masks);
        ++floor_count;
        return false;
    });
    const bool has_clock = weather != nullptr && weather->clock.has_value();
    const std::uint64_t clock_value = weather != nullptr ? weather->clock.value_or(0) : 0;
    if (storm_count + strike_count + scent_count + floor_count != 0 || has_clock) {
        out += floor_count == 0 ? "|evolution:v2:" : "|evolution:v3:";
        AppendSection(out, 2, storm_count, storms);
        AppendSection(out, 3, strike_count, strikes);
        AppendSection(out, 4, scent_count, scent);
        if (has_clock) {
            std::string age;
            AppendLe(age, static_cast<std::uint32_t>(key.x), 4);
            AppendLe(age, static_cast<std::uint32_t>(key.z), 4);
            AppendLe(age, clock_value, 8);
            AppendSection(out, 7, 1, age);
        }
        AppendSection(out, 8, floor_count, floors);
    }
    const auto soil_bytes = m_soil.region_bytes(key),
               irrigation_bytes = m_irrigation.region_bytes(key);
    if (!soil_bytes.empty() || !irrigation_bytes.empty()) {
        out += "|foliage:v1:";
        AppendLe(out, soil_bytes.size(), 4);
        out += soil_bytes;
        AppendLe(out, irrigation_bytes.size(), 4);
        out += irrigation_bytes;
    }
    return out;
}

} // namespace Luminumbra::world
