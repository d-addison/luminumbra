#include <gtest/gtest.h>

#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/fields/FieldPageState.h"
#include "luminumbra_common/simulation/RegionObservation.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::world;

using Cell = std::pair<std::int32_t, std::int32_t>;

constexpr std::uint64_t kSeed = 1337;
constexpr std::int32_t kMin = FieldPageState::kMinCell;
constexpr std::int32_t kMax = FieldPageState::kMaxCell;
// FPG1 v2 ambient section: 12-byte file header + 10-byte typed section header.
constexpr std::size_t kHeaderBytes = 12;
constexpr std::size_t kPageBytes = 2600;
constexpr std::size_t kPage0 = kHeaderBytes + 10;
constexpr std::size_t kMaskOffset = 8;
constexpr std::size_t kChannelCount = static_cast<std::size_t>(FieldPageState::kChannels);

std::uint64_t Fnv(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char byte : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(byte));
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::uint64_t ReadU(const std::string& bytes, std::size_t offset, std::size_t count) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i]))
                 << (8 * i);
    }
    return value;
}

void WriteU(std::string& bytes, std::size_t offset, std::uint64_t value, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        bytes[offset + i] =
            static_cast<char>(static_cast<unsigned char>((value >> (8 * i)) & 0xFFU));
    }
}

// Recomputes the footer so the intended defect is the only one in the file.
void Reseal(std::string& bytes) {
    const std::size_t footer = bytes.size() - 8;
    WriteU(bytes, footer, Fnv(std::string_view(bytes).substr(0, footer)), 8);
}

// Independent transliteration of the scheduled two-pass algorithm before issue #1441.
// It deliberately retains the per-cell lookups and computes into its own page copy.
struct ReferenceCellSlot {
    FieldPageKey key;
    std::size_t index = 0;
};

ReferenceCellSlot ReferenceSlotOf(std::int32_t cell_x, std::int32_t cell_z) {
    constexpr auto span = FieldPageState::kPageCells;
    static_assert(span == 16);
    // Compute bounded local coordinates independently of signed division. In an
    // optimized reference path, a wrong quotient must never become a heap index.
    const auto local_x = static_cast<std::uint32_t>(cell_x) & 15u;
    const auto local_z = static_cast<std::uint32_t>(cell_z) & 15u;
    const auto page_x = (std::int64_t{cell_x} - local_x) / span;
    const auto page_z = (std::int64_t{cell_z} - local_z) / span;
    return {{static_cast<std::int32_t>(page_x), static_cast<std::int32_t>(page_z)},
            static_cast<std::size_t>(local_z * 16u + local_x)};
}

TEST(RegionDiagnostics, PagedSnapshotUsesSignedKeysAndActualDueListWithoutChangingBytes) {
    using Luminumbra::simulation::ObserveRegions;
    ActiveRegionLedger ledger;
    FieldPageState fields;
    RegionSchedule schedule;
    EXPECT_TRUE(ObserveRegions(ledger, schedule, fields).rows.empty());
    for (int x = -10; x <= 10; ++x)
        ledger.activate_owned({x, 1}, WorldClock{});
    ledger.set_water_cursor({10, 1}, 37);
    ASSERT_TRUE(ledger.set_water_debts({{{10, 1}, 13}}));
    ASSERT_TRUE(fields.activate_region({10, 1}, kSeed, 0));
    schedule.due = {{10, 1}, {-8, 1}, {6, 1}};
    const auto before = ledger.encode();
    const auto field_bytes = fields.serialize();
    const auto first = ObserveRegions(ledger, schedule, fields);
    const auto last =
        ObserveRegions(ledger, schedule, fields, std::numeric_limits<std::size_t>::max());
    EXPECT_EQ(first.page_count, 2u);
    EXPECT_EQ(last.page, 1u);
    EXPECT_EQ(first.active, 21u);
    EXPECT_EQ(last.due, 3u);
    ASSERT_EQ(first.rows.size(), 16u);
    ASSERT_EQ(last.rows.size(), 5u);
    EXPECT_EQ(first.rows.front().x, -10);
    EXPECT_EQ(last.rows.front().x, 6);
    EXPECT_TRUE(first.rows[2].due);
    EXPECT_TRUE(last.rows.front().due);
    EXPECT_FALSE(last.rows[1].due);
    EXPECT_TRUE(last.rows.back().due);
    EXPECT_EQ(last.rows.back().water_cursor, 37u);
    EXPECT_EQ(last.rows.back().water_debt, 13u);
    EXPECT_GT(last.ambient_pages, 0u);
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_EQ(fields.serialize(), field_bytes);
}

TEST(RegionDiagnostics, MovingAnchorKeepsFrozenPagesAndReopensAfterTwentyKilometres) {
    // Exercise the scheduler and FPG codec directly along the axial pressure
    // route. The separate regional_field_evidence run covers GameSession I/O.
    ActiveRegionLedger ledger({10, 2, 1});
    FieldPageState fields;
    const auto advance = [](ActiveRegionLedger& regions, FieldPageState& pages) {
        const auto tick = regions.tick() + 1;
        const auto& schedule =
            regions.schedule(WorldClock(tick), std::nullopt, {}, [&](RegionKey key) {
                return Fnv(pages.region_bytes(key));
            });
        const auto previous = pages.scheduled_snapshot(regions.records(), schedule.due, tick);
        auto candidate = previous;
        for (auto owner : schedule.due)
            ASSERT_TRUE(candidate.activate_region(owner, kSeed, tick));
        const auto work =
            candidate.step_scheduled(regions.records(), schedule.due, kSeed, tick, &previous);
        pages.adopt_scheduled_pages(std::move(candidate));
        std::vector<RegionWork> completed;
        for (const auto& [key, count] : work)
            completed.push_back({key, 0, 0, 0, count});
        regions.publish_completed_work(completed);
    };
    for (int distance = 0;; distance = std::min(distance + 512, 20000)) {
        ledger.set_local_anchor({256.0f + static_cast<float>(distance), 0, 256});
        for (int dwell = 0; dwell < 4; ++dwell)
            ASSERT_NO_FATAL_FAILURE(advance(ledger, fields));
        if (distance == 20000)
            break;
    }
    const auto* schedule = ledger.last_schedule();
    ASSERT_NE(schedule, nullptr);
    const auto view = Luminumbra::simulation::ObserveRegions(ledger, *schedule, fields);
    EXPECT_GT(view.active, 0u);
    EXPECT_GT(view.frozen, 0u);
    EXPECT_GT(view.page_count, 1u);
    EXPECT_GT(view.ambient_pages, 0u);
    RecordProperty("ticks", std::to_string(view.tick));
    RecordProperty("owners", std::to_string(ledger.records().size()));
    RecordProperty("frozen", std::to_string(view.frozen));
    RecordProperty("pages", std::to_string(view.ambient_pages));
    for (const auto& [key, record] : ledger.records()) {
        if (record.state == RegionState::Frozen) {
            const auto bytes = fields.region_bytes(key);
            EXPECT_FALSE(bytes.empty());
            EXPECT_EQ(Fnv(bytes), record.frozen_digest);
            EXPECT_FALSE(ledger.completed_work().contains(key));
        }
    }
    ActiveRegionLedger restored;
    FieldPageState reopened;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), restored, error)) << error;
    ASSERT_TRUE(FieldPageState::parse(fields.serialize(), reopened, error)) << error;
    for (int step = 0; step <= 2; ++step) {
        if (step) {
            ASSERT_NO_FATAL_FAILURE(advance(ledger, fields));
            ASSERT_NO_FATAL_FAILURE(advance(restored, reopened));
        }
        EXPECT_EQ(ledger.canonical_bytes(), restored.canonical_bytes());
        EXPECT_EQ(fields.serialize(), reopened.serialize());
    }
}

TEST(FieldPageStateTest, ReferenceSlotsKeepNegativePageBoundariesInBounds) {
    // Exercise every local coordinate, especially exact negative multiples of 16.
    // These slots drive both the independent oracles and the sparse day-long fixture.
    for (const int page_z : {-6, -1, 0, 5}) {
        for (const int page_x : {-6, -1, 0, 5}) {
            for (int local_z = 0; local_z < 16; ++local_z) {
                for (int local_x = 0; local_x < 16; ++local_x) {
                    const auto x = page_x * 16 + local_x;
                    const auto z = page_z * 16 + local_z;
                    SCOPED_TRACE(::testing::Message() << x << ',' << z);
                    const auto slot = ReferenceSlotOf(x, z);
                    EXPECT_EQ(slot.key, (FieldPageKey{page_x, page_z}));
                    EXPECT_EQ(slot.index, static_cast<std::size_t>(local_z * 16 + local_x));
                    ASSERT_LT(slot.index, FieldPage::kCells);
                }
            }
        }
    }
    for (const auto x :
         {std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()}) {
        const auto slot = ReferenceSlotOf(x, x);
        ASSERT_LT(slot.index, FieldPage::kCells);
        EXPECT_EQ(std::int64_t{slot.key.x} * 16 + static_cast<std::int64_t>(slot.index % 16), x);
        EXPECT_EQ(std::int64_t{slot.key.z} * 16 + static_cast<std::int64_t>(slot.index / 16), x);
    }
}

bool ReferenceCellBit(const FieldPage& page, std::size_t index) {
    return ((page.mask.at(index / 64) >> (index % 64)) & 1U) != 0;
}

const FieldPage* ReferenceInitializedPage(const std::map<FieldPageKey, FieldPage>& pages,
                                          const ReferenceCellSlot& slot) {
    const auto found = pages.find(slot.key);
    if (found == pages.end() || !ReferenceCellBit(found->second, slot.index)) {
        return nullptr;
    }
    return &found->second;
}

// The original activation algorithm, with pages copied from public accessors.
// Keeping its per-cell set/map operations makes this independent of page traversal.
struct ReferenceActivation {
    std::map<FieldPageKey, FieldPage> pages;
    const std::map<FieldPageKey, FieldPage>* base = nullptr;
    std::size_t new_pages = 0;

    bool activate(RegionKey key, std::uint64_t world_seed, std::uint64_t tick) {
        const auto cells = FieldPageState::cells_of_region(key);
        const auto& source = base ? *base : pages;
        std::set<FieldPageKey> missing;
        for (const auto& [x, z] : cells) {
            const auto slot = ReferenceSlotOf(x, z);
            if (!pages.contains(slot.key) && !source.contains(slot.key)) {
                missing.insert(slot.key);
            }
        }
        constexpr auto cap = FieldPageState::kMaxPages;
        if (source.size() > cap || new_pages > cap - source.size() ||
            missing.size() > cap - source.size() - new_pages) {
            return false;
        }
        std::map<FieldPageKey, FieldPage> admitted;
        for (const auto& [x, z] : cells) {
            const auto slot = ReferenceSlotOf(x, z);
            if (pages.contains(slot.key) || admitted.contains(slot.key)) {
                continue;
            }
            const auto found = source.find(slot.key);
            admitted.emplace(slot.key, found == source.end() ? FieldPage{} : found->second);
        }
        pages.merge(admitted);
        if (base) {
            new_pages += missing.size();
        }
        for (const auto& [x, z] : cells) {
            const auto slot = ReferenceSlotOf(x, z);
            if (ReferenceInitializedPage(pages, slot)) {
                continue;
            }
            auto& page = pages.at(slot.key);
            page.mask.at(slot.index / 64) |= std::uint64_t{1} << (slot.index % 64);
            for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                page.cells.at(static_cast<std::size_t>(channel)).at(slot.index) =
                    FieldPageState::seed_value(
                        world_seed, channel, x, z, tick / FieldPageState::kCadenceTicks);
            }
        }
        return true;
    }

    std::size_t initialized_count(RegionKey owner) const {
        std::size_t count = 0;
        for (const auto& [x, z] : FieldPageState::cells_of_region(owner)) {
            count += static_cast<std::size_t>(
                ReferenceInitializedPage(pages, ReferenceSlotOf(x, z)) != nullptr);
        }
        return count;
    }
};

std::int32_t ReferenceChannelValue(int channel, std::uint16_t word) {
    return channel < 2 ? static_cast<std::int32_t>(std::bit_cast<std::int16_t>(word))
                       : static_cast<std::int32_t>(word);
}

struct ReferenceScheduledResult {
    std::map<FieldPageKey, FieldPage> pages;
    std::map<RegionKey, std::uint64_t> work;
};

ReferenceScheduledResult
ReferenceScheduledStep(const FieldPageState& candidate,
                       const std::map<RegionKey, ActiveRegionRecord>& records,
                       std::span<const RegionKey> due,
                       std::uint64_t world_seed,
                       std::uint64_t tick,
                       const FieldPageState& previous_tick) {
    constexpr auto kPageCells = FieldPageState::kPageCells;
    constexpr auto kChannels = FieldPageState::kChannels;
    constexpr auto kCadenceTicks = FieldPageState::kCadenceTicks;
    constexpr auto kRelaxShift = FieldPageState::kRelaxShift;
    const auto region_of_cell = FieldPageState::region_of_cell;
    const auto seed_value = FieldPageState::seed_value;
    ReferenceScheduledResult result{.pages = candidate.pages(), .work = {}};
    const auto& previous = previous_tick.pages();
    const std::set<RegionKey> due_keys(due.begin(), due.end());
    auto& work = result.work;
    const auto eligible = [&records](RegionKey owner) {
        const auto found = records.find(owner);
        return found != records.end() && found->second.state != RegionState::Frozen;
    };
    // Seed relaxation uses only the sealed old values, even when an adjacent region's
    // interior phase differs. No consumer observes a partially updated neighbour.
    for (const auto& [page_key, old_page] : previous) {
        for (std::size_t i = 0; i < FieldPage::kCells; ++i) {
            if (!ReferenceCellBit(old_page, i))
                continue;
            const auto x = page_key.x * kPageCells + static_cast<std::int32_t>(i % kPageCells);
            const auto z = page_key.z * kPageCells + static_cast<std::int32_t>(i / kPageCells);
            const RegionKey owner = region_of_cell(x, z);
            if (!eligible(owner) || !due_keys.contains(owner))
                continue;
            FieldPage& page = result.pages.at(page_key);
            for (int channel = 0; channel < kChannels; ++channel)
                page.cells[static_cast<std::size_t>(channel)][i] = static_cast<std::uint16_t>(
                    ReferenceChannelValue(channel,
                                          old_page.cells[static_cast<std::size_t>(channel)][i]) +
                    ((ReferenceChannelValue(
                          channel, seed_value(world_seed, channel, x, z, tick / kCadenceTicks)) -
                      ReferenceChannelValue(
                          channel, old_page.cells[static_cast<std::size_t>(channel)][i])) >>
                     kRelaxShift));
            ++work[owner];
        }
    }
    // Visit every undirected edge once, in page/cell order, and transfer equal/opposite
    // integer fluxes. The 1/32 edge coefficient plus 1/16 relaxation is a bounded convex
    // update, so all intermediate and final concentrations remain representable as u16.
    for (const auto& [page_key, old_page] : previous) {
        for (std::size_t i = 0; i < FieldPage::kCells; ++i) {
            if (!ReferenceCellBit(old_page, i))
                continue;
            const auto x = page_key.x * kPageCells + static_cast<std::int32_t>(i % kPageCells);
            const auto z = page_key.z * kPageCells + static_cast<std::int32_t>(i / kPageCells);
            const RegionKey owner = region_of_cell(x, z);
            if (!eligible(owner))
                continue;
            for (const auto& [dx, dz] : {std::pair{1, 0}, std::pair{0, 1}}) {
                const ReferenceCellSlot neighbour = ReferenceSlotOf(x + dx, z + dz);
                const auto* old_neighbour = ReferenceInitializedPage(previous, neighbour);
                const RegionKey other = region_of_cell(x + dx, z + dz);
                if (!old_neighbour || !eligible(other))
                    continue;
                if (owner == other) {
                    if (!due_keys.contains(owner))
                        continue;
                } else {
                    const auto shift =
                        std::max(records.at(owner).cadence_shift, records.at(other).cadence_shift);
                    if (shift >= 63 || (tick & ((std::uint64_t{1} << shift) - 1)) != 0)
                        continue;
                }
                auto& here = result.pages.at(page_key);
                auto& there = result.pages.at(neighbour.key);
                for (int channel = 0; channel < kChannels; ++channel) {
                    const auto difference =
                        ReferenceChannelValue(
                            channel,
                            old_neighbour->cells.at(static_cast<std::size_t>(channel))
                                .at(neighbour.index)) -
                        ReferenceChannelValue(channel,
                                              old_page.cells[static_cast<std::size_t>(channel)][i]);
                    const auto flux = difference / 32;
                    here.cells[static_cast<std::size_t>(channel)][i] = static_cast<std::uint16_t>(
                        here.cells[static_cast<std::size_t>(channel)][i] + flux);
                    there.cells.at(static_cast<std::size_t>(channel)).at(neighbour.index) =
                        static_cast<std::uint16_t>(
                            there.cells.at(static_cast<std::size_t>(channel)).at(neighbour.index) -
                            flux);
                }
                ++work[owner];
                ++work[other];
            }
        }
    }
    return result;
}

// Region {0,0} at tick 0: 441 cells on four pages (0,0), (0,1), (1,0), (1,1).
FieldPageState ActivatedStore() {
    FieldPageState store;
    EXPECT_TRUE(store.activate_region(RegionKey{0, 0}, kSeed, 0));
    return store;
}

std::string FourPageFile() {
    return ActivatedStore().serialize();
}

// Channel values of the given cells, cell-major then channel, in the order given.
std::vector<std::uint16_t> Values(const FieldPageState& store, const std::vector<Cell>& cells) {
    std::vector<std::uint16_t> values;
    for (const auto& [cell_x, cell_z] : cells) {
        for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
            std::uint16_t value = 0;
            EXPECT_TRUE(store.sample(channel, cell_x, cell_z, value));
            values.push_back(value);
        }
    }
    return values;
}

std::int32_t Gap(std::size_t channel, std::uint16_t target, std::uint16_t value) {
    const auto numeric = [channel](std::uint16_t word) {
        return channel < 2 ? static_cast<std::int32_t>(std::bit_cast<std::int16_t>(word))
                           : static_cast<std::int32_t>(word);
    };
    const std::int32_t difference = numeric(target) - numeric(value);
    return difference < 0 ? -difference : difference;
}

// True when parse refuses the bytes, reports an error and leaves the existing pages untouched.
bool RefusedUntouched(const std::string& bytes) {
    FieldPageState out;
    EXPECT_TRUE(out.activate_region(RegionKey{5, 5}, kSeed, 0));
    const auto before = out.pages();
    std::string error;
    const bool accepted = FieldPageState::parse(bytes, out, error);
    return !accepted && !error.empty() && out.pages() == before;
}

void CheckColumnWindowPass(FieldPageState& store,
                           FieldPageState& oracle,
                           ScentCellKey origin,
                           int side,
                           int pass,
                           const ScentCell& one) {
    std::vector<ScentCell> cells(static_cast<std::size_t>(side) * static_cast<std::size_t>(side));
    std::map<RegionKey, std::uint64_t> expected;
    for (int x = 0; x < side; ++x)
        for (int z = 0; z < side; ++z) {
            const ScentCellKey key{origin.x + x, origin.z + z};
            auto& values = cells[static_cast<std::size_t>(x) * static_cast<std::size_t>(side) +
                                 static_cast<std::size_t>(z)];
            if (pass != 2 && (pass == 1 || (x + z) % 3 == 0))
                values = one;
            const auto found = oracle.scent_cells().find(key);
            const auto old = found == oracle.scent_cells().end() ? ScentCell{} : found->second;
            if (old != values)
                ++expected[FieldPageState::region_of_scent_cell(key)];
            ASSERT_TRUE(oracle.set_scent(key, values));
        }
    std::map<RegionKey, std::uint64_t> work;
    FieldPageState staged;
    const auto before = store.serialize();
    ASSERT_TRUE(staged.stage_scent_window(store, origin, side, cells, work));
    EXPECT_EQ(work, expected);
    EXPECT_EQ(staged.scent_capture_visits(), cells.size());
    EXPECT_EQ(store.serialize(), before);
    auto published = store;
    published.adopt_scent_state(staged);
    EXPECT_EQ(published.serialize(), oracle.serialize());
    ASSERT_TRUE(store.capture_scent_window(origin, side, cells, work));
    EXPECT_EQ(work, expected);
    EXPECT_EQ(store.serialize(), oracle.serialize());
    ASSERT_TRUE(store.capture_scent_window(origin, side, cells, work));
    EXPECT_TRUE(work.empty());
}

void CheckStagedScentWindow(std::size_t unrelated) {
    SCOPED_TRACE(unrelated);
    FieldPageState source, candidate;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    const ScentCell two{std::bit_cast<std::uint64_t>(2.0), 0, 0, 0};
    ASSERT_TRUE(source.set_scent({0, 0}, one));
    ASSERT_TRUE(source.set_scent({0, 1}, one));
    for (std::size_t i = 0; i < unrelated; ++i) {
        ASSERT_TRUE(source.set_scent({900, static_cast<std::int32_t>(i)}, one));
    }
    ASSERT_TRUE(source.set_weather_age({4, 0}, 7));
    ASSERT_TRUE(source.set_soil({0, 0}, 100));
    const auto before = source.serialize();
    // Replace, remove and insert together, including a full global store.
    const std::array<ScentCell, 4> cells{two, ScentCell{}, one, ScentCell{}};
    std::map<RegionKey, std::uint64_t> work;
    for (int pass = 0; pass < 2; ++pass) {
        ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, 2, cells, work));
        EXPECT_EQ(candidate.scent_capture_visits(), 4u);
        EXPECT_EQ(candidate.staged_scent_cells(), 3u);
        EXPECT_EQ(candidate.staged_scent_nodes(), 1u);
        EXPECT_EQ(work, (std::map<RegionKey, std::uint64_t>{{{0, 0}, 3}}));
        EXPECT_TRUE(candidate.scent_cells().empty());
        EXPECT_TRUE(candidate.pages().empty());
        EXPECT_TRUE(candidate.weather_clocks().empty());
        EXPECT_EQ(source.serialize(), before);
    }
    {
        FieldPageState discarded;
        std::map<RegionKey, std::uint64_t> discarded_work;
        ASSERT_TRUE(discarded.stage_scent_window(source, {0, 0}, 2, cells, discarded_work));
    }
    EXPECT_EQ(source.serialize(), before);
    const auto expected_work = work;
    auto invalid = cells;
    invalid.back()[0] = std::bit_cast<std::uint64_t>(-0.0);
    EXPECT_FALSE(candidate.stage_scent_window(source, {0, 0}, 2, invalid, work));
    EXPECT_FALSE(candidate.stage_scent_window(source, {0, 0}, 0, {}, work));
    EXPECT_FALSE(candidate.stage_scent_window(source, {0, 0}, 129, cells, work));
    EXPECT_FALSE(candidate.stage_scent_window(source, {0, 0}, 2, {}, work));
    EXPECT_FALSE(candidate.stage_scent_window(
        source, {std::numeric_limits<std::int32_t>::max(), 0}, 2, cells, work));
    EXPECT_FALSE(candidate.stage_scent_window(
        source, {0, std::numeric_limits<std::int32_t>::max()}, 2, cells, work));
    for (const ScentCellKey outside :
         {ScentCellKey{16777216, 0}, {0, 16777216}, {-16777218, 0}, {0, -16777218}}) {
        EXPECT_FALSE(candidate.stage_scent_window(source, outside, 2, cells, work));
    }
    if (unrelated == FieldPageState::kMaxScentCells - 2) {
        const std::array<ScentCell, 4> overflow{two, one, one, one};
        EXPECT_FALSE(candidate.stage_scent_window(source, {0, 0}, 2, overflow, work));
    }
    EXPECT_EQ(work, expected_work);
    EXPECT_EQ(candidate.staged_scent_cells(), 3u);
    EXPECT_EQ(candidate.scent_capture_visits(), 4u);
    EXPECT_EQ(source.serialize(), before);
    auto expected = source;
    std::map<RegionKey, std::uint64_t> expected_capture;
    ASSERT_TRUE(expected.capture_scent_window({0, 0}, 2, cells, expected_capture));
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.serialize(), expected.serialize());
    EXPECT_EQ(candidate.staged_scent_cells(), 0u);
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.serialize(), expected.serialize());
    ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, 2, cells, work));
    EXPECT_TRUE(work.empty());
    EXPECT_EQ(candidate.staged_scent_cells(), 0u);
    EXPECT_EQ(candidate.scent_capture_visits(), 4u);
    candidate.clear();
    EXPECT_EQ(candidate.scent_capture_visits(), 0u);
}

void CheckDenseScentBufferReuse() {
    constexpr int side = 128;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    const ScentCell two{std::bit_cast<std::uint64_t>(2.0), 0, 0, 0};
    std::vector<ScentCell> cells(static_cast<std::size_t>(side) * side, one);
    FieldPageState source;
    ScentWindowWork work;
    std::map<RegionKey, std::uint64_t> initial_work;
    ASSERT_TRUE(source.capture_scent_window({0, 0}, side, cells, initial_work));
    const auto* node = &source.scent_cells().begin()->second;
    Luminumbra::world::ScentChangeBuffers buffers;
    std::size_t capacity = 0;
    for (int pass = 0; pass < 6; ++pass) {
        std::fill(cells.begin(), cells.end(), pass % 2 == 0 ? two : one);
        FieldPageState candidate;
        candidate.reuse_scent_buffers(buffers);
        ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, side, cells, work));
        EXPECT_EQ(work.begin(), work.entries.data());
        EXPECT_EQ(candidate.scent_capture_visits(), cells.size());
        EXPECT_EQ(candidate.staged_scent_cells(), cells.size());
        EXPECT_EQ(candidate.staged_scent_nodes(), 0u);
        ASSERT_EQ(work.count, 1u);
        EXPECT_EQ(work.entries[0].first, (RegionKey{0, 0}));
        EXPECT_EQ(work.entries[0].second, cells.size());
        // Both alternating vectors have warmed after two captures.
        if (pass >= 2) {
            EXPECT_EQ(candidate.scent_change_capacity(), capacity);
        }
        capacity = candidate.scent_change_capacity();
        source.adopt_scent_state(candidate);
        EXPECT_EQ(&source.scent_cells().begin()->second, node);
        EXPECT_EQ(source.scent_cells().size(), cells.size());
        EXPECT_EQ(source.scent_cells().begin()->second, cells.front());
        candidate.reuse_scent_buffers(buffers);
    }
}

void CheckStagedScentEdges() {
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    for (const ScentCellKey origin :
         {ScentCellKey{16777215, 0}, {-16777217, 0}, {0, 16777215}, {0, -16777217}}) {
        FieldPageState source, candidate, expected;
        std::array<ScentCell, 4> cells{};
        cells[origin.x < 0 ? 2u : origin.z < 0 ? 1u : 0u] = one;
        std::map<RegionKey, std::uint64_t> work, expected_work;
        ASSERT_TRUE(expected.capture_scent_window(origin, 2, cells, expected_work));
        ASSERT_TRUE(candidate.stage_scent_window(source, origin, 2, cells, work));
        EXPECT_EQ(work, expected_work);
        source.adopt_scent_state(candidate);
        EXPECT_EQ(source.serialize(), expected.serialize());
    }
}

} // namespace

TEST(FieldPageStateTest, StagedScentPublishesOnlyChangedCellsWithBoundedVisits) {
    for (const std::size_t unrelated :
         {std::size_t{0}, std::size_t{2048}, FieldPageState::kMaxScentCells - 2}) {
        ASSERT_NO_FATAL_FAILURE(CheckStagedScentWindow(unrelated));
    }
}

TEST(FieldPageStateTest, DenseScentReplacementsReuseBuffersAndAuthorityNodes) {
    ASSERT_NO_FATAL_FAILURE(CheckDenseScentBufferReuse());
}

TEST(FieldPageStateTest, StagedScentPreservesDomainEdges) {
    ASSERT_NO_FATAL_FAILURE(CheckStagedScentEdges());
}

TEST(FieldPageStateTest, RegionOfCellFloorsAndSplitsAtRegionEdges) {
    EXPECT_EQ(FieldPageState::region_of_cell(0, 0), (RegionKey{0, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(20, 20), (RegionKey{0, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(21, 0), (RegionKey{1, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(-1, 0), (RegionKey{-1, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(-21, 0), (RegionKey{-1, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(-22, 0), (RegionKey{-2, 0}));
    EXPECT_EQ(FieldPageState::region_of_cell(kMax, kMin), (RegionKey{32767, -32768}));
}

TEST(FieldPageStateTest, CellsOfRegionHaveTwentyOneOrTwentyTwoCellsPerSide) {
    const auto origin = FieldPageState::cells_of_region(RegionKey{0, 0});
    ASSERT_EQ(origin.size(), 21u * 21u);
    EXPECT_EQ(origin.front(), (Cell{0, 0}));
    EXPECT_EQ(origin.back(), (Cell{20, 20}));

    const auto east = FieldPageState::cells_of_region(RegionKey{1, 0});
    ASSERT_EQ(east.size(), 22u * 21u);
    EXPECT_EQ(east.front(), (Cell{21, 0}));
    EXPECT_EQ(east.back(), (Cell{42, 20}));
}

TEST(FieldPageStateTest, CellsOfRegionAreAscendingByZThenX) {
    const auto cells = FieldPageState::cells_of_region(RegionKey{1, -1});
    for (std::size_t i = 1; i < cells.size(); ++i) {
        const Cell previous{cells[i - 1].second, cells[i - 1].first};
        const Cell current{cells[i].second, cells[i].first};
        EXPECT_LT(previous, current);
    }
}

TEST(FieldPageStateTest, RegionsAtTheValidEdgeOwnTheRangeEndsAndBeyondOwnNothing) {
    const auto low = FieldPageState::cells_of_region(RegionKey{-32768, 0});
    ASSERT_FALSE(low.empty());
    EXPECT_EQ(low.front(), (Cell{kMin, 0}));

    const auto high = FieldPageState::cells_of_region(RegionKey{32767, 0});
    ASSERT_FALSE(high.empty());
    EXPECT_EQ(high.back(), (Cell{kMax, 20}));

    EXPECT_TRUE(FieldPageState::cells_of_region(RegionKey{32768, 0}).empty());
    EXPECT_TRUE(FieldPageState::cells_of_region(RegionKey{-32769, 0}).empty());
}

TEST(FieldPageStateTest, NeighbouringRegionsPartitionTheCellRectangle) {
    std::set<Cell> seen;
    std::size_t total = 0;
    for (std::int32_t z = -2; z <= 2; ++z) {
        for (std::int32_t x = -2; x <= 2; ++x) {
            const auto cells = FieldPageState::cells_of_region(RegionKey{x, z});
            total += cells.size();
            seen.insert(cells.begin(), cells.end());
        }
    }
    // Cells -43..63 on each axis: 107 per side, and no cell is owned twice.
    EXPECT_EQ(total, seen.size());
    EXPECT_EQ(seen.size(), 107u * 107u);
    EXPECT_EQ(seen.count(Cell{-43, -43}), 1u);
    EXPECT_EQ(seen.count(Cell{63, 63}), 1u);
}

TEST(FieldPageStateTest, SeedValueGoldensAreStable) {
    EXPECT_EQ(FieldPageState::seed_value(1337, 0, 0, 0, 0), 1630);
    EXPECT_EQ(FieldPageState::seed_value(1337, 4, -1, 5, 3), 39276);
    EXPECT_EQ(FieldPageState::seed_value(4294967295ULL, 2, 699050, -699051, 123456789ULL), 65535);
}

TEST(FieldPageStateTest, SeedValueMatchesAllChannelLatticeReference) {
    const auto fin = [](std::uint64_t value) {
        std::uint64_t z = value + 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    };
    const auto smooth = [](std::int64_t fraction) {
        return (((fraction * fraction) >> 16) * ((3LL << 16) - 2 * fraction)) >> 16;
    };
    const auto lerp = [](std::int64_t a, std::int64_t b, std::int64_t weight) {
        return a + (((b - a) * weight) >> 16);
    };
    const auto word = [](int channel, std::int64_t value) {
        const auto stretched =
            std::clamp(32768 + (value - 32768) * 2, std::int64_t{0}, std::int64_t{65535});
        if (channel < 2) {
            const auto wind = std::clamp(
                ((stretched - 32768) * 53) >> 8, std::int64_t{-32768}, std::int64_t{32767});
            return static_cast<std::uint16_t>(static_cast<std::int16_t>(wind));
        }
        return static_cast<std::uint16_t>(stretched);
    };
    const auto floor_div = [](std::int64_t value, std::int64_t divisor) {
        std::int64_t quotient = value / divisor;
        if (value % divisor != 0 && value < 0) {
            --quotient;
        }
        return quotient;
    };
    // Retain the original four-channel prefixes, corners and interpolated rows.
    const auto reference = [&](std::uint64_t world_seed,
                               std::int32_t cell_x,
                               std::int32_t cell_z,
                               std::uint64_t epoch) {
        const auto first = fin(world_seed + FieldPageState::kSeedOffset);
        const auto charge = fin(first ^ 4);
        const auto domain = fin(first ^ FieldPageState::kWeatherDomain);
        std::array<std::uint64_t, 4> weather{};
        for (std::size_t channel = 0; channel < weather.size(); ++channel) {
            weather[channel] = fin(domain ^ channel);
        }
        const auto x = floor_div(cell_x, FieldPageState::kWeatherLatticeCells);
        const auto z = floor_div(cell_z, FieldPageState::kWeatherLatticeCells);
        const auto time_node = epoch / FieldPageState::kWeatherEpochSpan;
        const auto weight =
            smooth(static_cast<std::int64_t>(((epoch % FieldPageState::kWeatherEpochSpan) << 16) /
                                             FieldPageState::kWeatherEpochSpan));
        std::array<std::array<std::int64_t, 4>, 4> corners{};
        for (std::size_t channel = 0; channel < weather.size(); ++channel) {
            for (int dz = 0; dz < 2; ++dz) {
                for (int dx = 0; dx < 2; ++dx) {
                    const auto x_bits =
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(x + dx));
                    const auto z_bits =
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(z + dz));
                    const auto spatial = fin(fin(weather[channel] ^ x_bits) ^ z_bits);
                    const auto a = static_cast<std::int64_t>(fin(spatial ^ time_node) >> 48);
                    const auto b = static_cast<std::int64_t>(fin(spatial ^ (time_node + 1)) >> 48);
                    corners[channel][static_cast<std::size_t>(dz * 2 + dx)] = lerp(a, b, weight);
                }
            }
        }
        const auto x_weight = smooth((cell_x - x * FieldPageState::kWeatherLatticeCells) << 10);
        std::array<std::array<std::int64_t, 2>, 4> rows{};
        for (std::size_t channel = 0; channel < weather.size(); ++channel) {
            rows[channel] = {lerp(corners[channel][0], corners[channel][1], x_weight),
                             lerp(corners[channel][2], corners[channel][3], x_weight)};
        }
        const auto z_weight = smooth((cell_z - z * FieldPageState::kWeatherLatticeCells) << 10);
        std::array<std::uint16_t, 5> result{};
        for (std::size_t channel = 0; channel < weather.size(); ++channel) {
            result[channel] =
                word(static_cast<int>(channel), lerp(rows[channel][0], rows[channel][1], z_weight));
        }
        const auto x_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_x));
        const auto z_bits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell_z));
        result[4] =
            static_cast<std::uint16_t>(fin(fin(fin(charge ^ x_bits) ^ z_bits) ^ epoch) >> 48);
        return result;
    };

    constexpr auto span = static_cast<std::int32_t>(FieldPageState::kWeatherLatticeCells);
    constexpr std::array<std::int32_t, 24> coordinates{std::numeric_limits<std::int32_t>::min(),
                                                       std::numeric_limits<std::int32_t>::min() + 1,
                                                       kMin,
                                                       kMin + 1,
                                                       -2 * span - 1,
                                                       -2 * span,
                                                       -2 * span + 1,
                                                       -span - 1,
                                                       -span,
                                                       -span + 1,
                                                       -1,
                                                       0,
                                                       1,
                                                       span - 1,
                                                       span,
                                                       span + 1,
                                                       2 * span - 1,
                                                       2 * span,
                                                       2 * span + 1,
                                                       kMax - 1,
                                                       kMax,
                                                       std::numeric_limits<std::int32_t>::max() - 1,
                                                       std::numeric_limits<std::int32_t>::max(),
                                                       kMin - 1};
    // 576 boundary pairs plus 512 deterministic generated pairs.
    std::array<Cell, coordinates.size() * coordinates.size() + 512> cells{};
    std::size_t count = 0;
    for (const auto x : coordinates) {
        for (const auto z : coordinates) {
            cells[count++] = {x, z};
        }
    }
    std::uint64_t state = 0;
    const auto coordinate = [&] {
        state += 0x9E3779B97F4A7C15ULL;
        constexpr auto range =
            static_cast<std::uint64_t>(static_cast<std::int64_t>(kMax) - kMin + 1);
        return static_cast<std::int32_t>(static_cast<std::int64_t>(fin(state) % range) + kMin);
    };
    while (count < cells.size()) {
        const auto x = coordinate();
        const auto z = coordinate();
        cells[count++] = {x, z};
    }
    constexpr std::array<std::uint64_t, 4> seeds{
        0, 1337, 4294967295ULL, std::numeric_limits<std::uint64_t>::max()};
    constexpr auto time_span = FieldPageState::kWeatherEpochSpan;
    constexpr std::array<std::uint64_t, 12> epochs{0,
                                                   1,
                                                   time_span - 1,
                                                   time_span,
                                                   time_span + 1,
                                                   2 * time_span - 1,
                                                   2 * time_span,
                                                   3 * time_span + 17,
                                                   123456789,
                                                   std::uint64_t{1} << 32,
                                                   std::numeric_limits<std::uint64_t>::max() - 1,
                                                   std::numeric_limits<std::uint64_t>::max()};
    for (const auto seed : seeds) {
        for (const auto epoch : epochs) {
            SCOPED_TRACE(::testing::Message() << seed << ':' << epoch);
            for (const auto& [x, z] : cells) {
                const auto expected = reference(seed, x, z, epoch);
                for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                    EXPECT_EQ(FieldPageState::seed_value(seed, channel, x, z, epoch),
                              expected[static_cast<std::size_t>(channel)])
                        << "channel=" << channel << " x=" << x << " z=" << z;
                }
            }
        }
    }
}

TEST(FieldPageStateTest, WeatherLatticeGoldensPinInterpolationAndSignedWind) {
    struct Golden {
        std::int32_t x, z;
        std::uint64_t epoch;
        std::array<std::uint16_t, 5> words;
    };
    // Independent integer reference, including negative floor division, both time
    // nodes, spatial boundaries, stretching/clamping and signed wind conversion.
    constexpr std::array<Golden, 6> goldens{{{-65, 63, 6749, {58752, 3717, 52652, 0, 41548}},
                                             {-64, 64, 6750, {58752, 3729, 52712, 0, 9588}},
                                             {-1, -65, 6751, {6783, 4093, 0, 64580, 18586}},
                                             {0, -64, 1234, {2549, 58752, 53880, 19294, 874}},
                                             {63, -1, 9876, {65292, 6783, 39592, 65535, 57257}},
                                             {64, 0, 20250, {58752, 59808, 0, 5960, 48621}}}};
    for (const auto& golden : goldens) {
        for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
            EXPECT_EQ(FieldPageState::seed_value(kSeed, channel, golden.x, golden.z, golden.epoch),
                      golden.words[static_cast<std::size_t>(channel)]);
        }
    }
}

TEST(FieldPageStateTest, RegionalSeedStreamsKeepOffsetsAndChargeValues) {
    EXPECT_EQ(FieldPageState::kSeedOffset, 39u);
    EXPECT_EQ(FieldPageState::kWeatherSeedOffset, 40u);
    // Weather uses its lattice domain; charge retains the original ambient hash.
    EXPECT_EQ(FieldPageState::seed_value(1337, 0, 0, 0, 0), 1630);
    EXPECT_EQ(FieldPageState::seed_value(1337, 4, -1, 5, 3), 39276);
    EXPECT_EQ(FieldPageState::seed_value(4294967295ULL, 2, 699050, -699051, 123456789ULL), 65535);
}

TEST(FieldPageStateTest, RegionalGroundWindSpeedDistributionMatchesTunedRange) {
    constexpr std::int32_t side = 64;
    constexpr std::uint64_t time_samples = 16;
    constexpr std::size_t sample_count = side * side * time_samples;
    constexpr std::int64_t words_per_mps = 1024;
    for (const auto seed : {std::uint64_t{0}, kSeed}) {
        SCOPED_TRACE(seed);
        // Bounded to 65,536 magnitudes per seed, over the full regional domain
        // and one lattice time period. Compare squared speeds without rounding.
        std::vector<std::int64_t> speeds_squared;
        speeds_squared.reserve(sample_count);
        for (std::uint64_t time = 0; time < time_samples; ++time) {
            const auto epoch = time * FieldPageState::kWeatherEpochSpan / time_samples;
            for (std::int32_t z = 0; z < side; ++z) {
                for (std::int32_t x = 0; x < side; ++x) {
                    const auto coordinate = [](std::int32_t index) {
                        return static_cast<std::int32_t>(
                            kMin + (static_cast<std::int64_t>(kMax) - kMin) * index / (side - 1));
                    };
                    const auto wind_x = static_cast<std::int64_t>(std::bit_cast<std::int16_t>(
                        FieldPageState::seed_value(seed, 0, coordinate(x), coordinate(z), epoch)));
                    const auto wind_z = static_cast<std::int64_t>(std::bit_cast<std::int16_t>(
                        FieldPageState::seed_value(seed, 1, coordinate(x), coordinate(z), epoch)));
                    speeds_squared.push_back(wind_x * wind_x + wind_z * wind_z);
                }
            }
        }
        ASSERT_EQ(speeds_squared.size(), sample_count);
        std::sort(speeds_squared.begin(), speeds_squared.end());
        const auto median = speeds_squared[sample_count / 2];
        // Nearest-rank 99th percentile, evaluated separately for each seed.
        const auto p99 = speeds_squared[(99 * sample_count + 99) / 100 - 1];
        EXPECT_GE(median, 25 * words_per_mps * words_per_mps);
        EXPECT_LE(median, 49 * words_per_mps * words_per_mps);
        EXPECT_LE(p99, 256 * words_per_mps * words_per_mps);
    }
}

TEST(FieldPageStateTest, WeatherSeedDomainsRemainDistinct) {
    EXPECT_EQ(FieldPageState::kWeatherSpawnDomain, 0x535041574e000000ull);
    EXPECT_EQ(FieldPageState::kWeatherStrikeDomain, 0x535452494b455300ull);
    EXPECT_NE(FieldPageState::kWeatherSpawnDomain, FieldPageState::kWeatherStrikeDomain);
    // Domain separation also holds at unsigned seed-addition wraparound.
    for (const std::uint64_t world_seed :
         {std::uint64_t{0}, kSeed, std::numeric_limits<std::uint64_t>::max()}) {
        const auto weather_seed = world_seed + FieldPageState::kWeatherSeedOffset;
        EXPECT_NE(luminumbra::core::DeterministicRng::mix(weather_seed ^
                                                          FieldPageState::kWeatherSpawnDomain),
                  luminumbra::core::DeterministicRng::mix(weather_seed ^
                                                          FieldPageState::kWeatherStrikeDomain));
    }
}

TEST(FieldPageStateTest, SeedValueIsDeterministicAndSensitiveToEachInput) {
    EXPECT_EQ(FieldPageState::seed_value(kSeed, 1, 3, 4, 5),
              FieldPageState::seed_value(kSeed, 1, 3, 4, 5));

    std::set<std::uint16_t> by_channel;
    std::set<std::uint16_t> by_cell_x;
    std::set<std::uint16_t> by_cell_z;
    std::set<std::uint16_t> by_epoch;
    std::set<std::uint16_t> by_seed;
    for (std::int32_t i = 0; i < 64; ++i) {
        by_channel.insert(FieldPageState::seed_value(kSeed, i, 3, 4, 5));
        by_cell_x.insert(FieldPageState::seed_value(kSeed, 1, i, 4, 5));
        by_cell_z.insert(FieldPageState::seed_value(kSeed, 1, 3, i, 5));
        const auto epoch = static_cast<std::uint64_t>(i);
        by_epoch.insert(
            FieldPageState::seed_value(kSeed, 1, 3, 4, epoch * FieldPageState::kWeatherEpochSpan));
        by_seed.insert(FieldPageState::seed_value(kSeed + epoch, 1, 3, 4, 5));
    }
    EXPECT_GT(by_channel.size(), 1u);
    EXPECT_GT(by_cell_x.size(), 1u);
    EXPECT_GT(by_cell_z.size(), 1u);
    EXPECT_GT(by_epoch.size(), 1u);
    EXPECT_GT(by_seed.size(), 1u);
}

TEST(FieldPageStateTest, WeatherSeedAndStepPathsAgreeAcrossLatticeBoundaries) {
    constexpr std::array<std::int32_t, 6> coordinates{-1, 0, 63, 64, -64, -65};
    for (const auto seed : {std::uint64_t{0}, kSeed, std::numeric_limits<std::uint64_t>::max()}) {
        for (const auto epoch : {0ULL, 6749ULL, 6750ULL, 6751ULL, 20250ULL}) {
            SCOPED_TRACE(seed);
            SCOPED_TRACE(epoch);
            FieldPageState store;
            std::set<RegionKey> owners;
            for (const auto x : coordinates) {
                for (const auto z : coordinates) {
                    const auto owner = FieldPageState::region_of_cell(x, z);
                    owners.insert(owner);
                    ASSERT_TRUE(
                        store.activate_region(owner, seed, epoch * FieldPageState::kCadenceTicks));
                    for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                        std::uint16_t word = 0;
                        ASSERT_TRUE(store.sample(channel, x, z, word));
                        EXPECT_EQ(word, FieldPageState::seed_value(seed, channel, x, z, epoch));
                    }
                }
            }
            const auto before = store;
            constexpr std::uint64_t epoch_jump = 1234;
            for (const auto owner : owners) {
                EXPECT_GT(store.step_region(
                              owner, seed, (epoch + epoch_jump) * FieldPageState::kCadenceTicks),
                          0u);
            }
            for (const auto x : coordinates) {
                for (const auto z : coordinates) {
                    for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                        std::uint16_t old_word = 0, word = 0;
                        ASSERT_TRUE(before.sample(channel, x, z, old_word));
                        ASSERT_TRUE(store.sample(channel, x, z, word));
                        const auto current = ReferenceChannelValue(channel, old_word);
                        const auto goal = ReferenceChannelValue(
                            channel,
                            FieldPageState::seed_value(seed, channel, x, z, epoch + epoch_jump));
                        EXPECT_EQ(word,
                                  static_cast<std::uint16_t>(
                                      current + ((goal - current) >> FieldPageState::kRelaxShift)));
                    }
                }
            }
            std::map<RegionKey, ActiveRegionRecord> records;
            const std::vector<RegionKey> due(owners.begin(), owners.end());
            for (const auto owner : owners) {
                records[owner].state = RegionState::Active;
            }
            auto scheduled = before;
            const auto tick = (epoch + epoch_jump) * FieldPageState::kCadenceTicks;
            const auto reference =
                ReferenceScheduledStep(scheduled, records, due, seed, tick, before);
            EXPECT_EQ(scheduled.step_scheduled(records, due, seed, tick, &before), reference.work);
            EXPECT_EQ(scheduled.pages(), reference.pages);
        }
    }
}

TEST(FieldPageStateTest, OwnedCellCountMatchesTheEnumeratedCells) {
    for (const auto x : {-32769, -32768, -3, -1, 0, 1, 2, 32767, 32768}) {
        for (const auto z : {-32768, -1, 0, 5, 32767}) {
            const RegionKey owner{x, z};
            EXPECT_EQ(FieldPageState::owned_cells(owner),
                      FieldPageState::cells_of_region(owner).size())
                << x << ',' << z;
        }
    }
}

TEST(FieldPageStateTest, BufferedStepsMatchTheCellReferenceAndReuseStorage) {
    const std::vector<RegionKey> owners{{-2, -1}, {-1, -1}, {-1, 0}, {0, 0}, {1, 0}, {3, 2}};
    const RegionKey frozen{0, 0}, reduced{1, 0}, late{2, 0};
    std::map<RegionKey, ActiveRegionRecord> records;
    FieldPageState live;
    for (const auto owner : owners) {
        records[owner].state = owner == frozen    ? RegionState::Frozen
                               : owner == reduced ? RegionState::Reduced
                                                  : RegionState::Active;
        ASSERT_TRUE(live.activate_region(owner, kSeed, 0));
    }
    records[late].state = RegionState::Active;
    ScheduledFieldBuffers buffers;
    std::uint64_t updates = 0, settled_allocations = 0;
    // Three seed epochs. A due set that changes each tick, a frozen neighbour, an owner that
    // enters part-way through, and a seed change all reach the kept targets and page nodes.
    for (std::uint64_t tick = 4; tick < 28; ++tick) {
        SCOPED_TRACE(tick);
        const auto seed = tick < 22 ? kSeed : kSeed + 1;
        std::vector<RegionKey> due, participants = owners;
        for (const auto owner : owners) {
            if (owner != frozen && (owner != reduced || tick % 3 == 0)) {
                due.push_back(owner);
            }
        }
        if (tick >= 10) {
            participants.push_back(late);
            due.push_back(late);
        }
        std::sort(due.begin(), due.end());
        std::sort(participants.begin(), participants.end());
        const auto previous = live.scheduled_snapshot(participants);
        const auto sealed_live = live;
        auto candidate = live.scheduled_candidate(participants, buffers);
        ASSERT_EQ(candidate.pages(), previous.pages());
        if (tick >= 10) {
            ASSERT_TRUE(candidate.activate_region(late, seed, tick));
        }
        const auto reference =
            ReferenceScheduledStep(candidate, records, due, seed, tick, previous);
        EXPECT_EQ(candidate.step_scheduled(records, due, seed, tick, live, buffers),
                  reference.work);
        ASSERT_EQ(candidate.pages(), reference.pages);
        ASSERT_EQ(live.pages(), sealed_live.pages());
        for (const auto& [owner, count] : reference.work) {
            updates += count;
        }
        auto expected = live;
        expected.adopt_scheduled_pages(FieldPageState(candidate));
        static_assert(noexcept(live.adopt_scheduled_pages(std::move(candidate), buffers)));
        live.adopt_scheduled_pages(std::move(candidate), buffers);
        ASSERT_EQ(live.pages(), expected.pages());
        ASSERT_EQ(live.serialize(), expected.serialize());
        if (tick == 11) {
            settled_allocations = buffers.page_allocations;
        }
        if (tick > 11) {
            EXPECT_EQ(buffers.page_allocations, settled_allocations);
        }
    }
    EXPECT_GT(settled_allocations, 0u);
    // Most updates land in an epoch whose target is already known.
    EXPECT_GT(buffers.target_cells, 0u);
    EXPECT_LT(buffers.target_cells * 3, updates);
}

TEST(FieldPageStateTest, BufferedStepsRefuseTheLivePagesAsTheirOwnInput) {
    FieldPageState live;
    ASSERT_TRUE(live.activate_region({0, 0}, kSeed, 0));
    const std::map<RegionKey, ActiveRegionRecord> records{{{0, 0}, {}}};
    const std::array due{RegionKey{0, 0}};
    ScheduledFieldBuffers buffers;
    EXPECT_THROW((void)live.step_scheduled(records, due, kSeed, 1, live, buffers),
                 std::logic_error);
}

TEST(FieldPageStateTest, RegionalWeatherStepsClipWorldEdgesAndPreserveEmptyRegions) {
    FieldPageState store;
    for (const auto owner : {RegionKey{-32768, -32768}, RegionKey{32767, 32767}}) {
        ASSERT_TRUE(store.activate_region(owner, kSeed, 0));
        const auto cells = FieldPageState::cells_of_region(owner);
        const auto before = Values(store, cells);
        EXPECT_EQ(store.step_region(owner, kSeed, 54000), cells.size());
        const auto after = Values(store, cells);
        for (std::size_t i = 0; i < cells.size(); ++i) {
            for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                const auto index = i * kChannelCount + static_cast<std::size_t>(channel);
                const auto current = ReferenceChannelValue(channel, before[index]);
                const auto goal = ReferenceChannelValue(
                    channel,
                    FieldPageState::seed_value(
                        kSeed, channel, cells[i].first, cells[i].second, 6750));
                EXPECT_EQ(after[index],
                          static_cast<std::uint16_t>(
                              current + ((goal - current) >> FieldPageState::kRelaxShift)));
            }
        }
    }
    const auto bytes = store.serialize();
    for (const auto owner : {RegionKey{-32769, 0},
                             RegionKey{32768, 0},
                             RegionKey{0, -32769},
                             RegionKey{0, 32768},
                             RegionKey{0, 0}}) {
        EXPECT_EQ(store.step_region(owner, kSeed, 54000), 0u);
        EXPECT_EQ(store.serialize(), bytes);
    }
}

TEST(FieldPageStateTest, EvolvedWeatherAndWindRemainContinuousForOneDay) {
    struct Point {
        std::uint64_t seed;
        std::int32_t x, z;
    };
    constexpr std::array<Point, 8> points{{{1337, 0, 0},
                                           {0, -1, 63},
                                           {1, 63, -1},
                                           {42, 64, -64},
                                           {99, -64, 64},
                                           {123, -65, -65},
                                           {424242, 299, -300},
                                           {std::numeric_limits<std::uint64_t>::max(), -300, 299}}};
    const auto category = [](std::int32_t front) {
        return front < 13107 ? 0 : front < 26214 ? 1 : front < 39321 ? 2 : front < 52428 ? 3 : 4;
    };
    bool visits_multiple_categories = false;
    for (const auto& point : points) {
        SCOPED_TRACE(point.seed);
        SCOPED_TRACE(point.x);
        SCOPED_TRACE(point.z);
        FieldPageState store;
        const auto slot = ReferenceSlotOf(point.x, point.z);
        // One real initialized cell keeps the cadence regression bounded to eight points.
        auto& pages = const_cast<std::map<FieldPageKey, FieldPage>&>(store.pages());
        auto& page = pages[slot.key];
        ASSERT_LT(slot.index, FieldPage::kCells);
        page.mask.at(slot.index / 64) |= std::uint64_t{1} << (slot.index % 64);
        for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
            page.cells.at(static_cast<std::size_t>(channel)).at(slot.index) =
                FieldPageState::seed_value(point.seed, channel, point.x, point.z, 0);
        }
        const auto read = [&page, &slot] {
            return std::array<std::int64_t, 3>{
                ReferenceChannelValue(0, page.cells[0].at(slot.index)),
                ReferenceChannelValue(1, page.cells[1].at(slot.index)),
                page.cells[3].at(slot.index)};
        };
        auto previous = read();
        auto wind_previous = previous;
        unsigned category_changes = 0, sign_changes = 0, direction_flips = 0;
        std::int64_t max_delta = 0;
        bool work_matches = true;
        const auto owner = FieldPageState::region_of_cell(point.x, point.z);
        // One full default day, stepping at the eight-tick field seed cadence.
        for (std::uint64_t tick = 1; tick <= 162000; ++tick) {
            if (tick % FieldPageState::kCadenceTicks == 0) {
                work_matches &= store.step_region(owner, point.seed, tick) == 1;
                const auto current = read();
                category_changes += category(static_cast<std::int32_t>(current[2])) !=
                                    category(static_cast<std::int32_t>(previous[2]));
                sign_changes += (current[0] < 0) != (previous[0] < 0);
                const auto difference = current[2] - previous[2];
                max_delta = std::max(max_delta, difference < 0 ? -difference : difference);
                previous = current;
            }
            if (tick % 31 == 0) {
                const auto magnitude = [](const auto& wind) {
                    return wind[0] * wind[0] + wind[1] * wind[1];
                };
                // Keep the original raw-word direction threshold at exactly 53/96
                // of its previous value, comparing squared magnitudes as integers.
                constexpr std::int64_t threshold_squared = 512LL * 512 * 53 * 53;
                if (magnitude(previous) * 96 * 96 > threshold_squared &&
                    magnitude(wind_previous) * 96 * 96 > threshold_squared) {
                    direction_flips +=
                        previous[0] * wind_previous[0] + previous[1] * wind_previous[1] < 0;
                }
                wind_previous = previous;
            }
        }
        EXPECT_TRUE(work_matches);
        EXPECT_LE(category_changes, 24u);
        EXPECT_LE(sign_changes, 24u);
        EXPECT_EQ(direction_flips, 0u);
        EXPECT_LE(max_delta, 600);
        visits_multiple_categories |= category_changes != 0;
        RecordProperty("category_changes_" + std::to_string(point.seed),
                       static_cast<int>(category_changes));
        RecordProperty("wind_sign_changes_" + std::to_string(point.seed),
                       static_cast<int>(sign_changes));
    }
    EXPECT_TRUE(visits_multiple_categories);
}

TEST(FieldPageStateTest, ActivateSeedsOwnedCellsOnceAndNeverTouchesThemAgain) {
    FieldPageState store;
    EXPECT_TRUE(store.activate_region(RegionKey{0, 0}, kSeed, 0));
    EXPECT_EQ(store.page_count(), 4u);
    EXPECT_EQ(store.owned_initialized_cells(RegionKey{0, 0}), 441u);
    EXPECT_TRUE(store.owns_region(RegionKey{0, 0}));
    EXPECT_FALSE(store.owns_region(RegionKey{5, 5}));

    std::uint16_t value = 0;
    ASSERT_TRUE(store.sample(2, 7, 9, value));
    EXPECT_EQ(value, FieldPageState::seed_value(kSeed, 2, 7, 9, 0));

    const std::string before = store.region_bytes(RegionKey{0, 0});
    EXPECT_TRUE(store.activate_region(RegionKey{0, 0}, kSeed, 8));
    EXPECT_EQ(store.region_bytes(RegionKey{0, 0}), before);
    EXPECT_EQ(store.page_count(), 4u);
}

TEST(FieldPageStateTest, ActivatingANeighbourAddsOnlyItsMissingPages) {
    FieldPageState store = ActivatedStore();
    EXPECT_TRUE(store.activate_region(RegionKey{1, 0}, kSeed, 0));
    // Region {1,0} spans page columns 1 and 2, rows 0 and 1; columns 1 already exist.
    EXPECT_EQ(store.page_count(), 6u);
    EXPECT_EQ(store.owned_initialized_cells(RegionKey{1, 0}), 22u * 21u);
}

TEST(FieldPageStateTest, ActivationCandidatePublishesNewPagesAtomically) {
    FieldPageState fresh;
    fresh.adopt_scheduled_pages(FieldPageState{});
    EXPECT_TRUE(fresh.empty());
    auto initial = fresh.scheduled_snapshot(std::span<const RegionKey>{});
    ASSERT_TRUE(initial.activate_region({0, 0}, kSeed, 0));
    EXPECT_TRUE(fresh.empty());
    fresh.adopt_scheduled_pages(std::move(initial));
    EXPECT_EQ(fresh.serialize(), FourPageFile());

    FieldPageState live = ActivatedStore();
    // Unrelated resident pages must not enlarge the activation working set.
    for (std::int32_t x = 20; x < 36; ++x) {
        ASSERT_TRUE(live.activate_region({x, 20}, kSeed, 0));
    }
    ASSERT_TRUE(live.set_weather_age({0, 0}, 19));
    ASSERT_TRUE(live.set_scent({0, 0}, {std::bit_cast<std::uint64_t>(1.0), 0, 0, 0}));
    const RegionKey existing{0, 0}, entering{1, 0};
    const std::array participants{existing, entering};
    const std::map<RegionKey, ActiveRegionRecord> records{{existing, {}}, {entering, {}}};
    constexpr std::uint64_t tick = 24;
    const auto before = live.serialize();
    const auto previous = live.scheduled_snapshot(participants);
    const auto sealed = previous.serialize();
    ASSERT_EQ(previous.page_count(), 4u);
    {
        auto discarded = previous;
        ASSERT_TRUE(discarded.activate_region(entering, kSeed, tick));
        EXPECT_EQ(discarded.page_count(), 6u);
    }
    EXPECT_EQ(live.serialize(), before);

    auto candidate = previous;
    ASSERT_TRUE(candidate.activate_region(entering, kSeed, tick));
    ASSERT_EQ(candidate.page_count(), 6u); // Four shared/existing nodes and two new nodes.
    EXPECT_LT(candidate.page_count(), live.page_count());
    const auto seeded = candidate.region_bytes(entering);
    const auto work = candidate.step_scheduled(records, participants, kSeed, tick, &previous);
    ASSERT_TRUE(work.contains(existing));
    EXPECT_FALSE(work.contains(entering));
    EXPECT_EQ(candidate.region_bytes(entering), seeded);
    EXPECT_EQ(previous.serialize(), sealed);
    EXPECT_EQ(live.serialize(), before);

    auto reference = live;
    ASSERT_TRUE(reference.activate_region(entering, kSeed, tick));
    ASSERT_EQ(reference.step_scheduled(records, participants, kSeed, tick, &previous), work);
    // New nodes retain their addresses, proving publication transfers prepared storage.
    std::map<FieldPageKey, const FieldPage*> nodes;
    for (const auto& [key, page] : candidate.pages()) {
        if (!live.pages().contains(key)) {
            nodes.emplace(key, &page);
        }
    }
    ASSERT_EQ(nodes.size(), 2u);
    static_assert(noexcept(live.adopt_scheduled_pages(std::move(candidate))));
    live.adopt_scheduled_pages(std::move(candidate));
    EXPECT_EQ(live.serialize(), reference.serialize());
    for (const auto& [key, address] : nodes) {
        EXPECT_EQ(&live.pages().at(key), address);
    }
}

TEST(FieldPageStateTest, ActivationPreservesSharedFrozenMasks) {
    for (const RegionKey frozen : {RegionKey{0, 0}, RegionKey{-2, -2}}) {
        SCOPED_TRACE(::testing::Message() << frozen.x << ',' << frozen.z);
        const RegionKey entering{frozen.x + 1, frozen.z};
        FieldPageState live;
        ASSERT_TRUE(live.activate_region(frozen, kSeed, 0));
        const auto frozen_bytes = live.region_bytes(frozen);
        const auto before = live.serialize();
        const std::array participants{entering};
        // Empty capture exercises loading shared source pages omitted by the snapshot.
        const auto previous = live.scheduled_snapshot(std::span<const RegionKey>{});
        auto candidate = previous;
        ASSERT_TRUE(candidate.activate_region(entering, kSeed, 32));
        const auto seeded = candidate.region_bytes(entering);
        const std::map<RegionKey, ActiveRegionRecord> records{
            {frozen, {.state = RegionState::Frozen}}, {entering, {}}};
        EXPECT_TRUE(candidate.step_scheduled(records, participants, kSeed, 32, &previous).empty());
        EXPECT_EQ(candidate.region_bytes(entering), seeded);
        EXPECT_TRUE(previous.empty());
        EXPECT_EQ(live.serialize(), before);
        auto reference = live;
        ASSERT_TRUE(reference.activate_region(entering, kSeed, 32));
        live.adopt_scheduled_pages(std::move(candidate));
        EXPECT_EQ(live.pages(), reference.pages());
        EXPECT_EQ(live.region_bytes(frozen), frozen_bytes);
        EXPECT_EQ(live.region_bytes(entering), seeded);
        auto thaw = live.scheduled_snapshot(std::span<const RegionKey>{});
        ASSERT_TRUE(thaw.activate_region(entering, kSeed + 1, 48));
        EXPECT_EQ(thaw.region_bytes(entering), seeded); // Omitted live cells keep their epoch.

        // Sparse prepared masks must also preserve live bits absent from the candidate.
        FieldPageState sparse;
        ASSERT_TRUE(sparse.activate_region(entering, kSeed, 40));
        const auto replacement = sparse.region_bytes(entering);
        live.adopt_scheduled_pages(std::move(sparse));
        EXPECT_EQ(live.region_bytes(frozen), frozen_bytes);
        EXPECT_EQ(live.region_bytes(entering), replacement);
    }
}

TEST(FieldPageStateTest, SeedPrefixesMatchPublicSeedAcrossCoordinatesAndEpochs) {
    constexpr std::array<std::uint64_t, 5> seeds{0, 1, 1337, 424242, 0xFFFFFFFFFFFFFFFFULL};
    constexpr std::array<std::int32_t, 8> coordinates{-70000, -1, 0, 1, 15, 16, 31, 70000};
    constexpr std::array<std::uint64_t, 4> epochs{0, 1, 19, 123456789};
    std::set<RegionKey> owners;
    for (const auto x : coordinates) {
        for (const auto z : coordinates) {
            owners.insert(FieldPageState::region_of_cell(x, z));
        }
    }
    for (const auto seed : seeds) {
        for (const auto epoch : epochs) {
            SCOPED_TRACE(::testing::Message() << seed << ':' << epoch);
            FieldPageState state;
            for (const auto owner : owners) {
                ASSERT_TRUE(
                    state.activate_region(owner, seed, epoch * FieldPageState::kCadenceTicks));
            }
            for (const auto x : coordinates) {
                for (const auto z : coordinates) {
                    for (int channel = 0; channel < FieldPageState::kChannels; ++channel) {
                        std::uint16_t actual = 0;
                        ASSERT_TRUE(state.sample(channel, x, z, actual));
                        // Activation exercises the internal prefix/column helper directly
                        // through stored u16 values, without a production test seam.
                        EXPECT_EQ(actual, FieldPageState::seed_value(seed, channel, x, z, epoch));
                    }
                }
            }
        }
    }
}

TEST(FieldPageStateTest, ActivationMatchesCellReferenceForPlainAndSnapshotCandidates) {
    std::vector<RegionKey> owners;
    for (int z = -2; z < 2; ++z) {
        for (int x = -3; x < 3; ++x) {
            owners.push_back({x, z});
        }
    }
    owners.insert(owners.end(),
                  {{-100, 70},
                   {90, -80},
                   {-32768, 32767},
                   {32767, -32768},
                   {std::numeric_limits<std::int32_t>::min(), 0},
                   {0, std::numeric_limits<std::int32_t>::max()}});
    for (const bool snapshot : {false, true}) {
        FieldPageState live;
        // Adjacent initialized cells must be preserved when missing snapshot pages
        // are copied back from the live base during activation.
        ASSERT_TRUE(live.activate_region({-4, -2}, kSeed, 0));
        ASSERT_TRUE(live.activate_region(owners.front(), kSeed, 0));
        for (std::uint64_t tick = 1; tick <= 64; ++tick) {
            SCOPED_TRACE(::testing::Message() << snapshot << ':' << tick);
            // Intentionally omit other participants: their live pages are restored
            // by the slow path, then every repeat activation exercises the fast path.
            const std::array participants{owners.front()};
            auto candidate = snapshot ? live.scheduled_snapshot(participants) : live;
            ReferenceActivation reference{.pages = candidate.pages(),
                                          .base = snapshot ? &live.pages() : nullptr,
                                          .new_pages = 0};
            for (const auto owner : owners) {
                SCOPED_TRACE(::testing::Message() << owner.x << ',' << owner.z);
                for (int repeat = 0; repeat < 2; ++repeat) {
                    EXPECT_EQ(candidate.activate_region(owner, kSeed + tick, tick),
                              reference.activate(owner, kSeed + tick, tick));
                    EXPECT_EQ(candidate.owned_initialized_cells(owner),
                              reference.initialized_count(owner));
                    ASSERT_TRUE(candidate.pages() == reference.pages);
                }
            }
            if (snapshot) {
                live.adopt_scheduled_pages(std::move(candidate));
            } else {
                live = std::move(candidate);
            }
        }
    }
}

TEST(FieldPageStateTest, FullyInitializedAndEmptyActivationStillRefuseOverbookedBase) {
    FieldPageState live;
    {
        // Bounded by kMaxPages; one initialized zero cell per page avoids seed work.
        constexpr auto count = FieldPageState::kMaxPages - 10;
        std::string bytes(kPage0 + count * kPageBytes + 8, '\0');
        bytes.replace(0, kPage0, FourPageFile(), 0, kPage0);
        WriteU(bytes, 14, 4 + count * kPageBytes, 4);
        WriteU(bytes, 18, count, 4);
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = kPage0 + index * kPageBytes;
            WriteU(bytes, offset, 100 + index, 4);
            WriteU(bytes, offset + 4, 100, 4);
            WriteU(bytes, offset + kMaskOffset, 1, 8);
        }
        Reseal(bytes);
        std::string error;
        ASSERT_TRUE(FieldPageState::parse(bytes, live, error)) << error;
    }
    const RegionKey retained{30, 30}, first{0, 0}, second{1, 0};
    ASSERT_TRUE(live.activate_region(retained, kSeed, 0));
    const std::array participants{retained};
    auto candidate = live.scheduled_snapshot(participants);
    ReferenceActivation reference{
        .pages = candidate.pages(), .base = &live.pages(), .new_pages = 0};
    for (const auto owner : {first, second}) {
        ASSERT_EQ(candidate.activate_region(owner, kSeed, 24),
                  reference.activate(owner, kSeed, 24));
    }
    ASSERT_EQ(reference.new_pages, 6u);
    // At the combined cap, both zero-missing cases still succeed.
    const RegionKey empty{std::numeric_limits<std::int32_t>::max(), 0};
    for (const auto owner : {retained, first, empty}) {
        EXPECT_EQ(candidate.activate_region(owner, kSeed, 32),
                  reference.activate(owner, kSeed, 32));
        ASSERT_TRUE(candidate.pages() == reference.pages);
    }
    // Public APIs can grow the borrowed base after staging: zero missing must
    // still refuse when base.size() + staged-new exceeds the cap.
    ASSERT_TRUE(live.activate_region(first, kSeed, 24));
    const auto before = candidate.pages();
    for (const auto owner : {retained, first, empty}) {
        EXPECT_FALSE(reference.activate(owner, kSeed, 40));
        EXPECT_FALSE(candidate.activate_region(owner, kSeed, 40));
        EXPECT_TRUE(candidate.pages() == before);
    }
}

TEST(FieldPageStateTest, ScheduledIterationPreservesLazyMissingPageException) {
    FieldPageState previous;
    ASSERT_TRUE(previous.activate_region({0, 0}, kSeed, 0));
    FieldPageState candidate;
    std::map<RegionKey, ActiveRegionRecord> records;
    const std::array<RegionKey, 1> due{RegionKey{0, 0}};
    EXPECT_TRUE(candidate.step_scheduled(records, due, kSeed, 1, &previous).empty());
    records[{0, 0}].state = RegionState::Active;
    EXPECT_THROW((void)candidate.step_scheduled(records, due, kSeed, 1, &previous),
                 std::out_of_range);
    EXPECT_TRUE(candidate.pages().empty());
    // A greater current key is a missing page too, rather than cursor exhaustion.
    ASSERT_TRUE(candidate.activate_region({90, 90}, kSeed, 0));
    const auto before = candidate.pages();
    EXPECT_THROW((void)candidate.step_scheduled(records, due, kSeed, 1, &previous),
                 std::out_of_range);
    EXPECT_TRUE(candidate.pages() == before);
}

TEST(FieldPageStateTest, ScheduledIterationMatchesReferenceAcrossUnrelatedPages) {
    FieldPageState live;
    const std::array<RegionKey, 2> due{RegionKey{-30, -30}, RegionKey{30, 30}};
    std::map<RegionKey, ActiveRegionRecord> records;
    for (const auto owner : due) {
        ASSERT_TRUE(live.activate_region(owner, kSeed, 0));
        records[owner].state = RegionState::Active;
    }
    // These keys lie between the participants in map order and exceed the
    // cursor's bounded walk, exercising its tree-seek fallback in both passes.
    for (int x = -20; x < 20; ++x) {
        ASSERT_TRUE(live.activate_region({x, 10}, kSeed, 0));
    }
    const auto previous = live.scheduled_snapshot(due);
    ASSERT_GT(live.page_count(), previous.page_count() + FieldPageState::kPageCells);
    const auto expected = ReferenceScheduledStep(live, records, due, kSeed, 8, previous);
    EXPECT_EQ(live.step_scheduled(records, due, kSeed, 8, &previous), expected.work);
    EXPECT_TRUE(live.pages() == expected.pages);
}

TEST(FieldPageStateTest, SnapshotVectorKeepsSortedUniqueKeysForRepeatedAndEmptyOwners) {
    FieldPageState live;
    const std::array<RegionKey, 6> participants{RegionKey{1, 0},
                                                {-2, -1},
                                                {1, 0},
                                                {std::numeric_limits<std::int32_t>::max(), 0},
                                                {-2, -1},
                                                {0, 0}};
    std::set<FieldPageKey> keys;
    for (const auto owner : participants) {
        ASSERT_TRUE(live.activate_region(owner, kSeed, 0));
        for (const auto& [x, z] : FieldPageState::cells_of_region(owner)) {
            keys.insert(ReferenceSlotOf(x, z).key);
        }
    }
    ASSERT_TRUE(live.activate_region({90, 90}, kSeed, 0));
    std::map<FieldPageKey, FieldPage> expected;
    for (const auto key : keys) {
        expected.emplace(key, live.pages().at(key));
    }
    const auto snapshot = live.scheduled_snapshot(participants);
    EXPECT_TRUE(snapshot.pages() == expected);
    EXPECT_TRUE(live.scheduled_snapshot(std::span<const RegionKey>{}).pages().empty());
}

TEST(FieldPageStateTest, ActivationCapacityCountsLiveAndStagedPages) {
    FieldPageState live;
    {
        // One initialized zero cell per page builds a fast, bounded capacity fixture.
        constexpr auto count = FieldPageState::kMaxPages - 10;
        std::string bytes(kPage0 + count * kPageBytes + 8, '\0');
        bytes.replace(0, kPage0, FourPageFile(), 0, kPage0);
        WriteU(bytes, 14, 4 + count * kPageBytes, 4);
        WriteU(bytes, 18, count, 4);
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = kPage0 + index * kPageBytes;
            WriteU(bytes, offset, 100 + index, 4);
            WriteU(bytes, offset + 4, 100, 4);
            WriteU(bytes, offset + kMaskOffset, 1, 8);
        }
        Reseal(bytes);
        std::string error;
        ASSERT_TRUE(FieldPageState::parse(bytes, live, error)) << error;
    }
    const RegionKey retained{30, 30}, first{0, 0}, second{1, 0}, refused{2, 0};
    ASSERT_TRUE(live.activate_region(retained, kSeed, 0));
    ASSERT_EQ(live.page_count(), FieldPageState::kMaxPages - 6);
    const auto retained_bytes = live.region_bytes(retained);
    const std::array participants{retained};
    auto candidate = live.scheduled_snapshot(participants);
    ASSERT_EQ(candidate.page_count(), 4u);
    ASSERT_TRUE(candidate.activate_region(first, kSeed, 24));  // Four new pages.
    ASSERT_TRUE(candidate.activate_region(second, kSeed, 24)); // Two more; two overlap.
    EXPECT_EQ(candidate.page_count(), 10u);
    ASSERT_TRUE(candidate.activate_region(retained, kSeed + 1, 32)); // Live pages count once.
    ASSERT_TRUE(candidate.activate_region(first, kSeed + 1, 32));    // Staged pages count once.
    const auto before_refusal = candidate.serialize();
    EXPECT_FALSE(candidate.activate_region(refused, kSeed, 32));
    EXPECT_EQ(candidate.serialize(), before_refusal);
    EXPECT_EQ(candidate.owned_initialized_cells(refused), 0u);
    EXPECT_EQ(live.page_count(), FieldPageState::kMaxPages - 6);
    EXPECT_EQ(live.owned_initialized_cells(first), 0u);
    EXPECT_EQ(live.region_bytes(retained), retained_bytes);
    // Empty/out-of-domain owners remain harmless even at the combined cap.
    EXPECT_TRUE(
        candidate.activate_region({std::numeric_limits<std::int32_t>::max(), 0}, kSeed, 32));
    EXPECT_EQ(candidate.serialize(), before_refusal);
    live.adopt_scheduled_pages(std::move(candidate));
    EXPECT_EQ(live.page_count(), FieldPageState::kMaxPages);
    EXPECT_EQ(live.region_bytes(retained), retained_bytes);
    EXPECT_EQ(live.owned_initialized_cells(first), 441u);
    EXPECT_EQ(live.owned_initialized_cells(second), 22u * 21u);
    EXPECT_EQ(live.owned_initialized_cells(refused), 0u);
    candidate = FieldPageState{};
    ASSERT_TRUE(candidate.activate_region(refused, kSeed, 32));
    EXPECT_EQ(candidate.page_count(), 4u); // A fresh staging store keeps no activation bookkeeping.
}

TEST(FieldPageStateTest, OwnershipCountsOnlyRegionalMaskIntersectionsWithoutChangingBytes) {
    FieldPageState store;
    const std::array owners{RegionKey{-2, -2},
                            RegionKey{-1, 0},
                            RegionKey{0, -1},
                            RegionKey{0, 0},
                            RegionKey{1, 1},
                            RegionKey{2, 2},
                            RegionKey{-32768, -32768},
                            RegionKey{32767, 32767}};
    for (const auto owner : owners)
        ASSERT_TRUE(store.activate_region(owner, kSeed, 0));
    auto bytes = store.serialize();
    // Retain partial rows across every mask word, clearing uninitialized channel slots too.
    for (std::size_t page = kPage0; page < bytes.size() - 8; page += kPageBytes) {
        for (std::size_t cell = 0; cell < FieldPage::kCells; ++cell) {
            if (cell % 3 == 1)
                continue;
            const auto mask_at = page + kMaskOffset + (cell / 64) * 8;
            WriteU(
                bytes, mask_at, ReadU(bytes, mask_at, 8) & ~(std::uint64_t{1} << (cell % 64)), 8);
            for (std::size_t channel = 0; channel < kChannelCount; ++channel)
                WriteU(bytes,
                       page + kMaskOffset + 32 + 2 * (channel * FieldPage::kCells + cell),
                       0,
                       2);
        }
    }
    Reseal(bytes);
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, store, error)) << error;
    const auto before = store.serialize();
    auto probes = std::vector<RegionKey>(owners.begin(), owners.end());
    for (std::int32_t z = -3; z <= 3; ++z)
        for (std::int32_t x = -3; x <= 3; ++x)
            probes.push_back({x, z});
    probes.insert(probes.end(),
                  {{-32769, 0},
                   {32768, 0},
                   {0, -32769},
                   {0, 32768},
                   {std::numeric_limits<std::int32_t>::min(), 0},
                   {0, std::numeric_limits<std::int32_t>::max()}});
    for (const auto owner : probes) {
        SCOPED_TRACE(::testing::Message() << owner.x << ',' << owner.z);
        std::size_t expected = 0;
        for (const auto& [x, z] : FieldPageState::cells_of_region(owner))
            expected += static_cast<std::size_t>(store.initialized(x, z));
        EXPECT_EQ(store.owned_initialized_cells(owner), expected);
        EXPECT_EQ(store.owns_region(owner), expected != 0);
    }
    EXPECT_EQ(store.serialize(), before);
    store.clear();
    for (const auto owner : probes) {
        EXPECT_EQ(store.owned_initialized_cells(owner), 0u);
        EXPECT_FALSE(store.owns_region(owner));
    }
}

TEST(FieldPageStateTest, RegionsSharingAPhysicalPageOwnDisjointCells) {
    const auto a_cells = FieldPageState::cells_of_region(RegionKey{0, 0});
    const auto b_cells = FieldPageState::cells_of_region(RegionKey{1, 0});
    const std::set<Cell> a_set(a_cells.begin(), a_cells.end());
    for (const Cell& cell : b_cells) {
        EXPECT_EQ(a_set.count(cell), 0u);
    }

    FieldPageState store = ActivatedStore();
    // Region {1,0} has no initialized cells yet, so stepping it does nothing.
    EXPECT_EQ(store.step_region(RegionKey{1, 0}, kSeed, 8), 0u);
    EXPECT_TRUE(store.activate_region(RegionKey{1, 0}, kSeed, 0));

    const std::string b_before = store.region_bytes(RegionKey{1, 0});
    const std::string a_before = store.region_bytes(RegionKey{0, 0});
    ASSERT_EQ(store.step_region(RegionKey{0, 0}, kSeed, 8), 441u);
    EXPECT_EQ(store.region_bytes(RegionKey{1, 0}), b_before);
    EXPECT_NE(store.region_bytes(RegionKey{0, 0}), a_before);
}

TEST(FieldPageStateTest, StepMovesEveryOwnedCellTowardItsEpochTarget) {
    const auto cells = FieldPageState::cells_of_region(RegionKey{0, 0});
    for (const std::uint64_t tick : {0ULL, 7ULL, 8ULL, 9ULL, 16ULL}) {
        FieldPageState store = ActivatedStore();
        const std::vector<std::uint16_t> before = Values(store, cells);
        EXPECT_EQ(store.step_region(RegionKey{0, 0}, kSeed, tick), cells.size());
        const std::vector<std::uint16_t> after = Values(store, cells);
        const std::uint64_t epoch = tick / FieldPageState::kCadenceTicks;

        for (std::size_t c = 0; c < cells.size(); ++c) {
            for (std::size_t channel = 0; channel < kChannelCount; ++channel) {
                const std::size_t i = c * kChannelCount + channel;
                const std::uint16_t target = FieldPageState::seed_value(
                    kSeed, static_cast<int>(channel), cells[c].first, cells[c].second, epoch);
                EXPECT_LE(Gap(channel, target, after[i]), Gap(channel, target, before[i]));
            }
        }
    }
}

TEST(FieldPageStateTest, StepInTheSameEpochAsActivationChangesNothing) {
    FieldPageState store = ActivatedStore();
    const std::string before = store.region_bytes(RegionKey{0, 0});
    // Ticks 0..7 share epoch 0, the epoch the cells were seeded with.
    EXPECT_EQ(store.step_region(RegionKey{0, 0}, kSeed, 7), 441u);
    EXPECT_EQ(store.region_bytes(RegionKey{0, 0}), before);
}

TEST(FieldPageStateTest, TwoStepsInOneEpochConvergeMonotonically) {
    const auto cells = FieldPageState::cells_of_region(RegionKey{0, 0});
    FieldPageState store = ActivatedStore();
    const std::vector<std::uint16_t> v0 = Values(store, cells);
    store.step_region(RegionKey{0, 0}, kSeed, 8);
    const std::vector<std::uint16_t> v1 = Values(store, cells);
    store.step_region(RegionKey{0, 0}, kSeed, 9);
    const std::vector<std::uint16_t> v2 = Values(store, cells);

    for (std::size_t c = 0; c < cells.size(); ++c) {
        for (std::size_t channel = 0; channel < kChannelCount; ++channel) {
            const std::size_t i = c * kChannelCount + channel;
            const std::uint16_t target = FieldPageState::seed_value(
                kSeed, static_cast<int>(channel), cells[c].first, cells[c].second, 1);
            EXPECT_LE(Gap(channel, target, v1[i]), Gap(channel, target, v0[i]));
            EXPECT_LE(Gap(channel, target, v2[i]), Gap(channel, target, v1[i]));
        }
    }
}

TEST(FieldPageStateTest, ActivationIsRefusedAtCapacityAndLeavesStateUntouched) {
    FieldPageState store;
    RegionKey refused{};
    bool was_refused = false;
    for (std::int32_t i = 0; i < 128 && !was_refused; ++i) {
        for (std::int32_t j = 0; j < 128 && !was_refused; ++j) {
            const RegionKey key{2 * i, 2 * j};
            const std::size_t before = store.page_count();
            if (!store.activate_region(key, kSeed, 0)) {
                was_refused = true;
                refused = key;
                EXPECT_EQ(store.page_count(), before);
            }
        }
    }
    ASSERT_TRUE(was_refused);
    EXPECT_LE(store.page_count(), FieldPageState::kMaxPages);

    // The refused region owns nothing and steps nothing; the first region still steps.
    EXPECT_EQ(store.owned_initialized_cells(refused), 0u);
    EXPECT_EQ(store.step_region(refused, kSeed, 8), 0u);
    EXPECT_EQ(store.step_region(RegionKey{0, 0}, kSeed, 8), 441u);
}

TEST(FieldPageStateTest, SampleRefusesBadChannelsAndUninitializedCells) {
    const FieldPageState store = ActivatedStore();
    std::uint16_t value = 1234;
    EXPECT_FALSE(store.sample(-1, 0, 0, value));
    EXPECT_FALSE(store.sample(FieldPageState::kChannels, 0, 0, value));
    EXPECT_FALSE(store.sample(0, 100, 100, value));
    EXPECT_EQ(value, 1234);
    EXPECT_FALSE(store.initialized(100, 100));
    EXPECT_TRUE(store.initialized(0, 0));
}

TEST(FieldPageStateTest, SerializeParseRoundTripIsByteIdentical) {
    FieldPageState store = ActivatedStore();
    EXPECT_TRUE(store.activate_region(RegionKey{1, 0}, kSeed, 0));
    const std::string bytes = store.serialize();

    FieldPageState loaded;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, loaded, error)) << error;
    EXPECT_EQ(loaded.pages(), store.pages());
    EXPECT_EQ(loaded.serialize(), bytes);
    EXPECT_EQ(loaded.canonical_bytes(), store.canonical_bytes());
}

TEST(FieldPageStateTest, EmptyStoreWritesNothing) {
    const FieldPageState store{};
    EXPECT_TRUE(store.empty());
    EXPECT_EQ(store.serialize(), "");
    EXPECT_EQ(store.canonical_bytes(), "");
    EXPECT_TRUE(store.region_bytes(RegionKey{0, 0}).empty());
}

TEST(FieldPageStateTest, CanonicalAndRegionBytesAreStableAndFollowCellChanges) {
    FieldPageState store = ActivatedStore();
    const std::string canonical = store.canonical_bytes();
    EXPECT_EQ(canonical, std::string("field_pages:v2:") + store.serialize());
    EXPECT_EQ(store.canonical_bytes(), canonical);

    const std::string region = store.region_bytes(RegionKey{0, 0});
    // 441 cells, each i32 x, i32 z and five u16 channels: 18 bytes per cell.
    EXPECT_EQ(region.size(), 441u * 18u);
    EXPECT_EQ(store.region_bytes(RegionKey{0, 0}), region);
    ASSERT_GT(store.step_region(RegionKey{0, 0}, kSeed, 8), 0u);
    EXPECT_NE(store.region_bytes(RegionKey{0, 0}), region);
}

TEST(FieldPageStateTest, ParseRefusesEmptyTruncatedAndOversizedInput) {
    EXPECT_TRUE(RefusedUntouched(""));
    EXPECT_TRUE(RefusedUntouched("FPG1"));
    EXPECT_TRUE(RefusedUntouched(std::string(FieldPageState::kMaxFileBytes + 1, 'F')));
    EXPECT_TRUE(RefusedUntouched(std::string(100, 'Z')));
}

TEST(FieldPageStateTest, ParseRefusesWrongMagicVersionAndChannelCount) {
    std::string bytes = FourPageFile();
    bytes[0] = 'X';
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));

    bytes = FourPageFile();
    WriteU(bytes, 4, 1, 2);
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));

    bytes = FourPageFile();
    WriteU(bytes, 6, 4, 2);
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesPageCountAboveCap) {
    std::string bytes = FourPageFile();
    WriteU(bytes, kHeaderBytes + 6, FieldPageState::kMaxPages + 1, 4);
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesLengthMismatchAndFooterMismatch) {
    std::string shorter = FourPageFile();
    shorter.erase(shorter.size() - 9, 1);
    Reseal(shorter);
    EXPECT_TRUE(RefusedUntouched(shorter));

    std::string corrupt = FourPageFile();
    corrupt.back() = static_cast<char>(corrupt.back() ^ 1);
    EXPECT_TRUE(RefusedUntouched(corrupt));
}

TEST(FieldPageStateTest, ParseRefusesKeysNotStrictlyAscending) {
    std::string bytes = FourPageFile();
    for (std::size_t i = 0; i < 8; ++i) {
        std::swap(bytes[kPage0 + i], bytes[kPage0 + kPageBytes + i]);
    }
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesAnEmptyMask) {
    std::string bytes = FourPageFile();
    for (std::size_t i = kPage0 + kMaskOffset; i < kPage0 + kPageBytes; ++i) {
        bytes[i] = '\0';
    }
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesAValueOnAnUninitializedCell) {
    std::string bytes = FourPageFile();
    // Clear the mask bit of cell 0 on page 0; its nonzero channel 0 value stays behind.
    WriteU(bytes, kPage0 + kMaskOffset, ReadU(bytes, kPage0 + kMaskOffset, 8) & ~1ULL, 8);
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesAnInitializedCellOutsideTheValidRange) {
    std::string bytes = FourPageFile();
    // Page x 43700 covers cells from 699200, beyond kMaxCell. Keys stay ascending.
    WriteU(bytes, kPage0 + 3 * kPageBytes, 43700, 4);
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseRefusesAZeroPageFile) {
    const char header[] = {'F', 'P', 'G', '1', 2, 0, 31, 0, 0, 0, 0, 0};
    std::string bytes(header, sizeof(header));
    bytes.append(8, '\0');
    Reseal(bytes);
    EXPECT_TRUE(RefusedUntouched(bytes));
}

TEST(FieldPageStateTest, ParseAcceptsTheUntouchedFourPageFile) {
    const std::string bytes = FourPageFile();
    FieldPageState loaded;
    std::string error;
    EXPECT_TRUE(FieldPageState::parse(bytes, loaded, error)) << error;
    EXPECT_EQ(loaded.page_count(), 4u);
}

TEST(FieldPageStateTest, TypedEvolutionSectionsRoundTripExactBitsWithoutAmbientPages) {
    FieldPageState store;
    RegionalStorm storm;
    storm.owner = {3, -4};
    storm.center_x = std::bit_cast<std::uint32_t>(1600.25f);
    storm.center_z = std::bit_cast<std::uint32_t>(-1800.5f);
    storm.velocity_x = std::bit_cast<std::uint32_t>(-3.125f);
    storm.velocity_z = std::bit_cast<std::uint32_t>(2.5f);
    storm.intensity = std::bit_cast<std::uint32_t>(0.75f);
    storm.spawn_tick = 20;
    storm.lifetime_ticks = 100;
    storm.active_age = 9;
    storm.seed_salt = 31;
    RegionalStrike strike;
    strike.owner = storm.owner;
    strike.strike_tick = 29;
    strike.world_x = storm.center_x;
    strike.world_z = storm.center_z;
    strike.magnitude = std::bit_cast<std::uint32_t>(0.5f);
    strike.storm_salt = 31;
    strike.active_age = 1;
    ASSERT_TRUE(store.replace_weather({storm}, {strike}));
    const ScentCell values{
        std::bit_cast<std::uint64_t>(0.125), std::bit_cast<std::uint64_t>(100.5), 0, 0};
    ASSERT_TRUE(store.set_scent({-1, 512}, values));
    EXPECT_TRUE(store.owns_region(storm.owner));
    EXPECT_TRUE(store.owns_region({-1, 1}));
    const auto bytes = store.serialize();
    EXPECT_EQ(ReadU(bytes, 4, 2), 2u);
    EXPECT_EQ(ReadU(bytes, 8, 4), 3u);
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, restored, error)) << error;
    EXPECT_EQ(restored.storms(), store.storms());
    EXPECT_EQ(restored.strikes(), store.strikes());
    EXPECT_EQ(restored.scent_cells(), store.scent_cells());
    EXPECT_EQ(restored.serialize(), bytes);
    EXPECT_EQ(restored.region_bytes(storm.owner), store.region_bytes(storm.owner));
    EXPECT_FALSE(restored.region_bytes({-1, 1}).empty());
}

TEST(FieldPageStateTest, TypedSectionsRefuseUnsupportedTypesAndInvalidEvolutionAtomically) {
    FieldPageState store;
    ScentCell valid{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    ASSERT_TRUE(store.set_scent({0, 0}, valid));
    const auto bytes = store.serialize();
    for (const auto type : {0u, 5u, 6u}) {
        auto corrupt = bytes;
        WriteU(corrupt, 12, type, 2);
        Reseal(corrupt);
        EXPECT_TRUE(RefusedUntouched(corrupt));
    }
    auto nonfinite = bytes;
    WriteU(nonfinite, 30, std::bit_cast<std::uint64_t>(std::numeric_limits<double>::infinity()), 8);
    Reseal(nonfinite);
    EXPECT_TRUE(RefusedUntouched(nonfinite));
    EXPECT_FALSE(store.set_scent({0, 0}, {std::bit_cast<std::uint64_t>(-0.0), 0, 0, 0}));
    EXPECT_EQ(store.serialize(), bytes);
    EXPECT_TRUE(store.set_scent({0, 0}, {}));
    EXPECT_TRUE(store.empty());
}

TEST(FieldPageStateTest, BorderExchangeUsesGlobalCommonPhaseAndChargesBothOwners) {
    FieldPageState store;
    const RegionKey left{0, 0}, right{1, 0};
    ASSERT_TRUE(store.activate_region(left, kSeed, 0));
    ASSERT_TRUE(store.activate_region(right, kSeed, 0));
    std::map<RegionKey, ActiveRegionRecord> records;
    records[left].state = records[right].state = RegionState::Reduced;
    records[left].cadence_shift = 1;
    records[left].cadence_phase = 1;
    records[right].cadence_shift = 2;
    records[right].cadence_phase = 3;
    const auto before = store.serialize();
    // Neither interior is due, yet the edge runs at t mod 4 == 0.
    EXPECT_TRUE(store.step_scheduled(records, {}, kSeed, 2).empty());
    EXPECT_EQ(store.serialize(), before);
    std::array<std::int64_t, FieldPageState::kChannels> sum_before{};
    for (const auto& [key, page] : store.pages()) {
        (void)key;
        for (std::size_t c = 0; c < kChannelCount; ++c)
            for (const auto value : page.cells[c])
                sum_before[c] +=
                    c < 2 ? static_cast<std::int64_t>(std::bit_cast<std::int16_t>(value)) : value;
    }
    const auto work = store.step_scheduled(records, {}, kSeed, 4);
    ASSERT_EQ(work.size(), 2u);
    EXPECT_EQ(work.at(left), 21u);
    EXPECT_EQ(work.at(right), 21u);
    EXPECT_NE(store.serialize(), before);
    std::array<std::int64_t, FieldPageState::kChannels> sum_after{};
    for (const auto& [key, page] : store.pages()) {
        (void)key;
        for (std::size_t c = 0; c < kChannelCount; ++c)
            for (const auto value : page.cells[c])
                sum_after[c] +=
                    c < 2 ? static_cast<std::int64_t>(std::bit_cast<std::int16_t>(value)) : value;
    }
    EXPECT_EQ(sum_after, sum_before);
    records[right].state = RegionState::Frozen;
    const auto sealed = store.serialize();
    EXPECT_TRUE(store.step_scheduled(records, {}, kSeed, 8).empty());
    EXPECT_EQ(store.serialize(), sealed);
}

TEST(FieldPageStateTest, WeatherClockPersistsWithoutStormsAndRefusesInvalidAges) {
    FieldPageState store;
    ASSERT_TRUE(store.set_weather_age({0, 0}, 44));
    EXPECT_FALSE(store.empty());
    EXPECT_TRUE(store.owns_region({0, 0}));
    EXPECT_TRUE(store.storms().empty());
    const auto bytes = store.serialize();
    EXPECT_EQ(ReadU(bytes, 12, 2), 7u);
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, restored, error)) << error;
    EXPECT_EQ(restored.weather_clocks(), store.weather_clocks());
    EXPECT_EQ(restored.region_bytes({0, 0}), store.region_bytes({0, 0}));
    auto corrupt = bytes;
    WriteU(corrupt, 30, WorldClock::kTickLimit, 8);
    Reseal(corrupt);
    EXPECT_TRUE(RefusedUntouched(corrupt));
    EXPECT_FALSE(store.set_weather_age({0, 0}, WorldClock::kTickLimit));
    EXPECT_EQ(store.serialize(), bytes);
}

TEST(FieldPageStateTest, NewActivationCannotSupplyPreviousTickBorderExchange) {
    FieldPageState store;
    const RegionKey left{0, 0}, right{1, 0};
    ASSERT_TRUE(store.activate_region(left, kSeed, 0));
    const auto previous = store;
    ASSERT_TRUE(store.activate_region(right, kSeed, 4));
    std::map<RegionKey, ActiveRegionRecord> records{{left, {}}, {right, {}}};
    const auto before = store.serialize();
    EXPECT_TRUE(store.step_scheduled(records, {}, kSeed, 4, &previous).empty());
    EXPECT_EQ(store.serialize(), before);
}

TEST(FieldPageStateTest, ScheduledSnapshotMatchesFullSealedInputAndWork) {
    FieldPageState initial;
    std::map<RegionKey, ActiveRegionRecord> records;
    for (int z = -1; z <= 1; ++z)
        for (int x = -1; x <= 1; ++x) {
            const RegionKey key{x, z};
            ASSERT_TRUE(initial.activate_region(key, kSeed, 0));
            auto& record = records[key];
            record.state = x == -1 ? RegionState::Frozen : RegionState::Reduced;
            record.cadence_shift = static_cast<std::uint8_t>(z == 0 ? 1 : 2);
            record.cadence_phase = ActiveRegionLedger::phase(key, record.cadence_shift);
        }
    records[{0, 0}].state = RegionState::Active;
    records[{0, 0}].cadence_shift = std::uint8_t{0};
    records[{0, 0}].cadence_phase = std::uint32_t{0};
    // Absent authority and distant frozen pages must not join the sealed working set.
    ASSERT_TRUE(initial.activate_region({20, 20}, kSeed, 0));
    ASSERT_TRUE(initial.activate_region({100, 100}, kSeed, 0));
    records[{100, 100}].state = RegionState::Frozen;
    // This owner is admitted only AFTER the snapshot, including a shared page boundary.
    records[{2, 0}] = {};
    ASSERT_TRUE(initial.set_scent({0, 0}, {std::bit_cast<std::uint64_t>(1.0), 0, 0, 0}));
    ASSERT_TRUE(initial.set_weather_age({0, 0}, 19));
    for (std::uint64_t tick = 1; tick <= 8; ++tick) {
        SCOPED_TRACE(tick);
        std::vector<RegionKey> due;
        for (const auto& [key, record] : records)
            if (record.state != RegionState::Frozen &&
                (tick & ((std::uint64_t{1} << record.cadence_shift) - 1)) == record.cadence_phase)
                due.push_back(key);
        const auto full_previous = initial;
        const auto sparse_previous = initial.scheduled_snapshot(records, due, tick);
        EXPECT_LT(sparse_previous.page_count(), full_previous.page_count());
        EXPECT_TRUE(sparse_previous.scent_cells().empty());
        EXPECT_TRUE(sparse_previous.weather_clocks().empty());
        auto full = initial, sparse = initial;
        for (const auto key : due) {
            ASSERT_TRUE(full.activate_region(key, kSeed, tick));
            ASSERT_TRUE(sparse.activate_region(key, kSeed, tick));
            EXPECT_EQ(
                full.owned_initialized_cells(key) - full_previous.owned_initialized_cells(key),
                sparse.owned_initialized_cells(key) - sparse_previous.owned_initialized_cells(key));
        }
        EXPECT_EQ(full.step_scheduled(records, due, kSeed, tick, &full_previous),
                  sparse.step_scheduled(records, due, kSeed, tick, &sparse_previous));
        EXPECT_EQ(full.serialize(), sparse.serialize());
        // Also exercise standalone and aliased calls, which must seal their own input.
        auto standalone = initial, aliased = initial, reference = initial;
        const auto work = reference.step_scheduled(records, due, kSeed, tick, &full_previous);
        EXPECT_EQ(standalone.step_scheduled(records, due, kSeed, tick), work);
        EXPECT_EQ(aliased.step_scheduled(records, due, kSeed, tick, &aliased), work);
        EXPECT_EQ(standalone.serialize(), reference.serialize());
        EXPECT_EQ(aliased.serialize(), reference.serialize());
    }
}

TEST(FieldPageStateTest, ScheduledStepMatchesReferenceAcrossManyOwners) {
    FieldPageState live;
    std::map<RegionKey, ActiveRegionRecord> records;
    // 48 adjacent owners straddle both axes and share many physical pages.
    for (int z = -3; z < 3; ++z) {
        for (int x = -4; x < 4; ++x) {
            const RegionKey key{x, z};
            const int kind = (x + 4 + 8 * (z + 3)) % 5;
            auto& record = records[key];
            record.state = kind == 4 ? RegionState::Frozen
                                     : (kind == 0 ? RegionState::Active : RegionState::Reduced);
            record.cadence_shift = static_cast<std::uint8_t>(kind == 4 ? 3 : kind);
            record.cadence_phase = ActiveRegionLedger::phase(key, record.cadence_shift);
            // Leave one owner uninitialized until its first due tick.
            if (key != RegionKey{3, 2}) {
                ASSERT_TRUE(live.activate_region(key, kSeed, 0));
            }
        }
    }
    for (const RegionKey key : {RegionKey{20, 20}, {-20, -20}, {0, 20}}) {
        auto& record = records[key];
        record.state = RegionState::Reduced;
        record.cadence_shift = 2;
        record.cadence_phase = ActiveRegionLedger::phase(key, record.cadence_shift);
        ASSERT_TRUE(live.activate_region(key, kSeed, 0));
    }
    // Initialized cells without records border present owners; other outer neighbours
    // have no initialized cells at all. Neither kind may supply flux.
    ASSERT_TRUE(live.activate_region({4, -1}, kSeed, 0));
    ASSERT_TRUE(live.activate_region({0, 3}, kSeed, 0));
    for (std::uint64_t tick = 1; tick <= 64; ++tick) {
        SCOPED_TRACE(tick);
        std::vector<RegionKey> due;
        for (const auto& [key, record] : records) {
            if (record.state != RegionState::Frozen &&
                (tick & ((std::uint64_t{1} << record.cadence_shift) - 1)) == record.cadence_phase) {
                due.push_back(key);
            }
        }
        const auto previous = live.scheduled_snapshot(records, due, tick);
        auto candidate = previous;
        for (const auto owner : due) {
            if (records.at(owner).state != RegionState::Frozen) {
                ASSERT_TRUE(candidate.activate_region(owner, kSeed, tick));
            }
        }
        const auto reference =
            ReferenceScheduledStep(candidate, records, due, kSeed, tick, previous);
        EXPECT_EQ(candidate.step_scheduled(records, due, kSeed, tick, &previous), reference.work);
        ASSERT_EQ(candidate.pages().size(), reference.pages.size());
        for (const auto& [key, expected] : reference.pages) {
            SCOPED_TRACE(::testing::Message() << "page " << key.x << "," << key.z);
            const auto found = candidate.pages().find(key);
            ASSERT_NE(found, candidate.pages().end());
            EXPECT_EQ(found->second.mask, expected.mask);
            EXPECT_EQ(found->second.cells, expected.cells);
        }
        live.adopt_scheduled_pages(std::move(candidate));
    }
}

TEST(FieldPageStateTest, AdoptingScheduledPagesOverwritesOnlyTheStagedPages) {
    FieldPageState live;
    std::map<RegionKey, ActiveRegionRecord> records;
    for (const RegionKey key : {RegionKey{0, 0}, RegionKey{1, 0}, RegionKey{20, 20}}) {
        ASSERT_TRUE(live.activate_region(key, kSeed, 0));
        records[key].state = RegionState::Active;
        records[key].cadence_shift = 0;
        records[key].cadence_phase = 0;
    }
    records[{20, 20}].state = RegionState::Frozen;
    ASSERT_TRUE(live.set_scent({0, 0}, {std::bit_cast<std::uint64_t>(1.0), 0, 0, 0}));
    ASSERT_TRUE(live.set_weather_age({0, 0}, 19));
    const std::vector<RegionKey> due{{0, 0}, {1, 0}};
    constexpr std::uint64_t tick = 8;

    const auto previous = live.scheduled_snapshot(records, due, tick);
    auto staged = previous;
    const auto work = staged.step_scheduled(records, due, kSeed, tick, &previous);
    ASSERT_FALSE(work.empty());
    EXPECT_LT(staged.page_count(), live.page_count());

    // Reference: the same step applied to the whole store.
    auto reference = live;
    ASSERT_EQ(reference.step_scheduled(records, due, kSeed, tick, &previous), work);

    const auto frozen_bytes = live.region_bytes({20, 20});
    const auto scent = live.scent_cells();
    const auto clocks = live.weather_clocks();
    live.adopt_scheduled_pages(std::move(staged));
    EXPECT_EQ(live.serialize(), reference.serialize());
    EXPECT_EQ(live.region_bytes({20, 20}), frozen_bytes);
    EXPECT_EQ(live.scent_cells(), scent);
    EXPECT_EQ(live.weather_clocks(), clocks);
}

TEST(FieldPageStateTest, ScentBatchMatchesOrderedAdmissionsAndRejectsAtomically) {
    auto store = ActivatedStore();
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    const ScentCell two{0, std::bit_cast<std::uint64_t>(2.0), 0, 0};
    ASSERT_TRUE(store.set_scent({-1, -1}, one));
    ASSERT_TRUE(store.set_scent({0, 0}, one));
    auto expected = store;
    const std::vector<std::pair<ScentCellKey, ScentCell>> updates{
        {{-1, -1}, {}}, {{0, 0}, two}, {{-2, 1}, one}, {{1, 1}, two}};
    for (const auto& [key, values] : updates)
        ASSERT_TRUE(expected.set_scent(key, values));
    ASSERT_TRUE(store.update_scent(updates));
    EXPECT_EQ(store.serialize(), expected.serialize());
    const auto before = store.serialize();
    auto invalid = updates;
    invalid[1].second = one;
    invalid.back().second[0] = std::bit_cast<std::uint64_t>(-0.0);
    EXPECT_FALSE(store.update_scent(invalid));
    EXPECT_EQ(store.serialize(), before);
    invalid = updates;
    invalid[1].second = one;
    invalid.push_back(updates.back()); // duplicate admission
    EXPECT_FALSE(store.update_scent(invalid));
    EXPECT_EQ(store.serialize(), before);
}

TEST(FieldPageStateTest, WeatherClockBatchRefusesBeforeChangingAnyAuthority) {
    auto store = ActivatedStore();
    ASSERT_TRUE(store.set_weather_age({0, 0}, 19));
    const auto before = store.serialize();
    EXPECT_FALSE(store.replace_weather({}, {}, {{{0, 0}, WorldClock::kTickLimit}}));
    EXPECT_EQ(store.serialize(), before);
    EXPECT_FALSE(store.replace_weather({}, {}, {{{32768, 0}, 1}}));
    EXPECT_EQ(store.serialize(), before);
    auto expected = store;
    ASSERT_TRUE(expected.set_weather_age({0, 0}, 20));
    ASSERT_TRUE(store.replace_weather({}, {}, {{{0, 0}, 20}}));
    EXPECT_EQ(store.serialize(), expected.serialize());
}

TEST(FieldPageStateTest, AmbientAuthorityExcludesScentAndFoliageAcrossPersistence) {
    std::array<Luminumbra::world::FieldPageState, 9> stores;
    ASSERT_TRUE(stores[1].set_scent({1, 1}, {std::bit_cast<std::uint64_t>(1.0), 0, 0, 0}));
    const std::array<Luminumbra::world::ScentCell, 1> floor{Luminumbra::world::ScentCell{
        std::bit_cast<std::uint64_t>(Luminumbra::world::FieldPageState::kScentFloor), 0, 0, 0}};
    std::map<Luminumbra::world::RegionKey, std::uint64_t> work;
    ASSERT_TRUE(stores[2].capture_scent_window({1, 1}, 1, floor, work));
    ASSERT_TRUE(stores[3].set_soil({1, 1}, 999997));
    ASSERT_TRUE(stores[4].set_irrigation({1, 1}, 1));
    ASSERT_TRUE(stores[5].activate_region({0, 0}, 1337, 0));
    ASSERT_TRUE(stores[6].set_weather_age({0, 0}, 0));
    Luminumbra::world::RegionalStorm storm;
    storm.lifetime_ticks = 100;
    ASSERT_TRUE(stores[7].replace_weather({storm}, {}));
    ASSERT_TRUE(stores[8].replace_weather({}, {Luminumbra::world::RegionalStrike{}}));
    for (std::size_t index = 0; index < stores.size(); ++index) {
        SCOPED_TRACE(index);
        auto& store = stores[index];
        EXPECT_EQ(store.has_ambient(), index >= 5);
        EXPECT_EQ(store.empty(), index == 0);
        if (!store.empty()) {
            Luminumbra::world::FieldPageState restored;
            std::string error;
            ASSERT_TRUE(
                Luminumbra::world::FieldPageState::parse(store.serialize(), restored, error))
                << error;
            EXPECT_EQ(restored.has_ambient(), index >= 5);
        }
        store.clear();
        EXPECT_FALSE(store.has_ambient());
    }
}

TEST(FieldPageStateTest, WeatherCapacityIsOwnerAwareAndRefusesAtomically) {
    FieldPageState store;
    std::vector<RegionalStorm> storms;
    std::vector<RegionalStrike> strikes;
    for (int owner = 0; owner < 2; ++owner) {
        for (std::uint32_t salt = 0; salt < FieldPageState::kMaxOwnerStorms; ++salt)
            storms.push_back(
                {{owner, 0},
                 std::bit_cast<std::uint32_t>(static_cast<float>(owner) * 512.0f + 256.0f),
                 std::bit_cast<std::uint32_t>(256.0f),
                 0,
                 0,
                 0,
                 0,
                 240,
                 static_cast<std::uint32_t>(owner * 100) + salt,
                 0});
        for (std::uint32_t salt = 0; salt < FieldPageState::kMaxOwnerStrikes; ++salt)
            strikes.push_back(
                {{owner, 0},
                 0,
                 std::bit_cast<std::uint32_t>(static_cast<float>(owner) * 512.0f + 256.0f),
                 std::bit_cast<std::uint32_t>(256.0f),
                 0,
                 static_cast<std::uint32_t>(owner * 100) + salt,
                 0});
    }
    // Both owners can retain their full allowance; global legacy 16/32 caps would fail this.
    ASSERT_TRUE(store.replace_weather(storms, strikes));
    const auto before = store.serialize();
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(before, restored, error)) << error;
    EXPECT_EQ(restored.serialize(), before);
    auto excess_storms = storms;
    excess_storms.push_back({{0, 0},
                             std::bit_cast<std::uint32_t>(256.0f),
                             std::bit_cast<std::uint32_t>(256.0f),
                             0,
                             0,
                             0,
                             0,
                             240,
                             99,
                             0});
    EXPECT_FALSE(store.replace_weather(excess_storms, strikes));
    EXPECT_EQ(store.serialize(), before);
    auto excess_strikes = strikes;
    excess_strikes.push_back({{0, 0},
                              0,
                              std::bit_cast<std::uint32_t>(256.0f),
                              std::bit_cast<std::uint32_t>(256.0f),
                              0,
                              99,
                              0});
    EXPECT_FALSE(store.replace_weather(storms, excess_strikes));
    EXPECT_EQ(store.serialize(), before);
    EXPECT_FALSE(
        store.replace_weather(std::vector<RegionalStorm>(FieldPageState::kMaxStorms + 1), {}));
    EXPECT_FALSE(
        store.replace_weather({}, std::vector<RegionalStrike>(FieldPageState::kMaxStrikes + 1)));
    EXPECT_EQ(store.serialize(), before);
}

TEST(FieldPageStateTest, ScentRegionQueriesMatchCanonicalProjectionAtEveryBoundary) {
    FieldPageState store;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    const std::array cells{ScentCellKey{-16777216, -16777216},
                           ScentCellKey{-513, -513},
                           ScentCellKey{-512, -512},
                           ScentCellKey{-1, -1},
                           ScentCellKey{0, 0},
                           ScentCellKey{0, 511},
                           ScentCellKey{511, 0},
                           ScentCellKey{511, 511},
                           ScentCellKey{512, 512},
                           ScentCellKey{16777215, 16777215}};
    for (const auto cell : cells)
        ASSERT_TRUE(store.set_scent(cell, one));
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(store.serialize(), restored, error)) << error;
    for (const auto owner : {RegionKey{-32768, -32768},
                             RegionKey{-2, -2},
                             RegionKey{-1, -1},
                             RegionKey{0, 0},
                             RegionKey{1, 1},
                             RegionKey{32767, 32767}}) {
        FieldPageState expected;
        for (const auto cell : cells)
            if (FieldPageState::region_of_scent_cell(cell) == owner) {
                ASSERT_TRUE(expected.set_scent(cell, one));
            }
        EXPECT_TRUE(store.owns_evolution_state(owner));
        EXPECT_TRUE(restored.owns_evolution_state(owner));
        EXPECT_EQ(store.region_bytes(owner), expected.region_bytes(owner));
        EXPECT_EQ(restored.region_bytes(owner), expected.region_bytes(owner));
        const auto encoded = expected.serialize();
        EXPECT_EQ(store.region_bytes(owner),
                  "|evolution:v2:" +
                      encoded.substr(kHeaderBytes, encoded.size() - kHeaderBytes - 8));
    }
    for (const auto owner : {RegionKey{-32769, 0},
                             RegionKey{32768, 0},
                             RegionKey{0, -1},
                             RegionKey{-1, 0},
                             RegionKey{0, 1},
                             RegionKey{1, 0}}) {
        EXPECT_FALSE(store.owns_evolution_state(owner));
        EXPECT_TRUE(store.region_bytes(owner).empty());
    }
    EXPECT_FALSE(store.set_scent({16777216, 0}, one));
    const std::array<std::pair<ScentCellKey, ScentCell>, 2> removals{
        std::pair{ScentCellKey{0, 0}, ScentCell{}}, std::pair{ScentCellKey{511, 511}, ScentCell{}}};
    ASSERT_TRUE(store.update_scent(removals));
    EXPECT_TRUE(store.owns_evolution_state({0, 0}));
    ASSERT_TRUE(store.set_scent({0, 511}, {}));
    ASSERT_TRUE(store.set_scent({511, 0}, {}));
    EXPECT_FALSE(store.owns_evolution_state({0, 0}));
    EXPECT_TRUE(store.region_bytes({0, 0}).empty());
    restored.clear();
    EXPECT_FALSE(restored.owns_evolution_state({0, 0}));
    EXPECT_TRUE(restored.region_bytes({0, 0}).empty());
}

TEST(FieldPageStateTest, ScentRegionQueriesExcludeOtherColumnsAtFullCapacity) {
    FieldPageState store;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    for (std::int32_t cell = -32768; cell < 32768; ++cell)
        ASSERT_TRUE(store.set_scent({cell, 700}, one));
    ASSERT_EQ(store.scent_cells().size(), FieldPageState::kMaxScentCells);
    for (std::int32_t x = -65; x <= 64; ++x) {
        const RegionKey present{x, 1}, absent{x, 0};
        EXPECT_EQ(store.owns_evolution_state(present), x >= -64 && x < 64);
        EXPECT_FALSE(store.owns_evolution_state(absent));
        EXPECT_TRUE(store.region_bytes(absent).empty());
    }
    const auto before = store.serialize();
    EXPECT_FALSE(store.set_scent({32768, 700}, one));
    EXPECT_EQ(store.serialize(), before);
    EXPECT_FALSE(store.owns_evolution_state({64, 1}));
}

TEST(FieldPageStateTest, WeatherOwnerIndicesSurviveParseCopyRefusalReplacementAndClear) {
    FieldPageState store;
    const RegionalStorm storm{
        {-1, 0}, std::bit_cast<std::uint32_t>(-1.0f), 0, 0, 0, 0, 0, 20, 1, 0};
    const RegionalStrike strike{{1, 0}, 0, std::bit_cast<std::uint32_t>(512.0f), 0, 0, 2, 0};
    ASSERT_TRUE(store.replace_weather({storm}, {strike}));
    const auto before = store.serialize();
    auto copied = store;
    FieldPageState parsed;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(before, parsed, error)) << error;
    for (auto* state : {&store, &copied, &parsed}) {
        EXPECT_TRUE(state->owns_evolution_state(storm.owner));
        EXPECT_TRUE(state->owns_evolution_state(strike.owner));
        EXPECT_FALSE(state->owns_evolution_state({0, 0}));
        EXPECT_EQ(state->region_bytes(storm.owner), store.region_bytes(storm.owner));
        EXPECT_EQ(state->region_bytes(strike.owner), store.region_bytes(strike.owner));
        auto invalid = storm;
        invalid.owner = {0, 0}; // position and owner disagree
        EXPECT_FALSE(state->replace_weather({invalid}, {}));
        EXPECT_EQ(state->serialize(), before);
        EXPECT_TRUE(state->owns_evolution_state(storm.owner));
        EXPECT_TRUE(state->owns_evolution_state(strike.owner));
    }
    ASSERT_TRUE(copied.replace_weather({}, {}));
    EXPECT_FALSE(copied.owns_evolution_state(storm.owner));
    EXPECT_FALSE(copied.owns_evolution_state(strike.owner));
    EXPECT_TRUE(copied.region_bytes(storm.owner).empty());
    parsed.clear();
    EXPECT_FALSE(parsed.owns_evolution_state(storm.owner));
    EXPECT_FALSE(parsed.owns_evolution_state(strike.owner));
    EXPECT_TRUE(parsed.region_bytes(strike.owner).empty());
}

TEST(FieldPageStateTest, ColumnWindowMatchesSparseCaptureAndPreservesOutsideAuthority) {
    FieldPageState store, oracle;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    ASSERT_TRUE(store.set_scent({900, 900}, one));
    ASSERT_TRUE(oracle.set_scent({900, 900}, one));
    constexpr int side = 128;
    for (const ScentCellKey origin : {ScentCellKey{-64, -64}, {448, 448}}) {
        for (int pass = 0; pass < 3; ++pass) {
            ASSERT_NO_FATAL_FAILURE(CheckColumnWindowPass(store, oracle, origin, side, pass, one));
        }
    }
    const auto before = store.serialize();
    std::map<RegionKey, std::uint64_t> work{{{0, 0}, 71}};
    const auto previous_work = work;
    std::vector<ScentCell> cells(std::size_t{side} * side, one);
    cells.back()[0] = std::bit_cast<std::uint64_t>(-0.0);
    EXPECT_FALSE(store.capture_scent_window({0, 0}, side, cells, work));
    EXPECT_FALSE(store.capture_scent_window({0, 0}, 0, {}, work));
    EXPECT_FALSE(store.capture_scent_window({0, 0}, 129, cells, work));
    EXPECT_FALSE(store.capture_scent_window({16777215, 0}, side, cells, work));
    EXPECT_FALSE(store.capture_scent_window({0, 0}, side, {}, work));
    EXPECT_EQ(store.serialize(), before);
    EXPECT_EQ(work, previous_work);
    for (std::size_t index = store.scent_cells().size(); index < FieldPageState::kMaxScentCells;
         ++index)
        ASSERT_TRUE(store.set_scent({900, static_cast<std::int32_t>(1000 + index)}, one));
    const auto full = store.serialize();
    cells.assign(std::size_t{side} * side, one);
    EXPECT_FALSE(store.capture_scent_window({0, 0}, side, cells, work));
    EXPECT_EQ(store.serialize(), full);
    EXPECT_EQ(work, previous_work);
}

TEST(FieldPageStateTest, ColumnWindowPreservesEmptyWorldEdgesAndRefusesCoordinateOverflow) {
    constexpr int side = 128;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    for (const ScentCellKey origin : {ScentCellKey{-16777280, -64}, {16777152, -64}}) {
        FieldPageState store, oracle;
        std::vector<ScentCell> cells(std::size_t{side} * side);
        const int valid_column = origin.x < 0 ? 64 : 0;
        cells[std::size_t(valid_column) * side] = one;
        const ScentCellKey key{origin.x + valid_column, origin.z};
        ASSERT_TRUE(oracle.set_scent(key, one));
        std::map<RegionKey, std::uint64_t> work;
        ASSERT_TRUE(store.capture_scent_window(origin, side, cells, work));
        EXPECT_EQ(store.serialize(), oracle.serialize());
        EXPECT_EQ(
            work,
            (std::map<RegionKey, std::uint64_t>{{FieldPageState::region_of_scent_cell(key), 1}}));
        const auto before = store.serialize();
        const auto previous_work = work;
        const int invalid_column = origin.x < 0 ? 0 : 127;
        cells[std::size_t(invalid_column) * side] = one;
        EXPECT_FALSE(store.capture_scent_window(origin, side, cells, work));
        EXPECT_FALSE(store.capture_scent_window(
            {std::numeric_limits<std::int32_t>::max(), 0}, side, cells, work));
        EXPECT_FALSE(store.capture_scent_window(
            {0, std::numeric_limits<std::int32_t>::max()}, side, cells, work));
        // All-zero windows wholly outside the domain refuse rather than skip every cell.
        const std::vector<ScentCell> empty(std::size_t{side} * side);
        for (const ScentCellKey outside : {ScentCellKey{16777216, 0},
                                           {0, 16777216},
                                           {-16777216 - side, 0},
                                           {0, -16777216 - side}}) {
            EXPECT_FALSE(store.capture_scent_window(outside, side, empty, work));
        }
        for (const ScentCellKey edge : {ScentCellKey{16777215, 0}, {-16777216 - side + 1, 0}}) {
            std::map<RegionKey, std::uint64_t> edge_work;
            EXPECT_TRUE(store.capture_scent_window(edge, side, empty, edge_work));
            EXPECT_TRUE(edge_work.empty());
        }
        EXPECT_EQ(store.serialize(), before);
        EXPECT_EQ(work, previous_work);
    }
}

TEST(FieldPageStateTest, FoliageSnapshotAndRollbackPreserveAllBytesWithoutCopyingAmbientState) {
    auto store = ActivatedStore();
    ASSERT_TRUE(store.set_scent({-1, -1}, {std::bit_cast<std::uint64_t>(1.25), 0, 0, 0}));
    ASSERT_TRUE(store.set_weather_age({0, 0}, 13));
    ASSERT_TRUE(store.set_soil({-1, -1}, 999997));
    ASSERT_TRUE(store.set_irrigation({0, 0}, 12345));
    const auto before = store.serialize();
    auto saved = store.foliage_snapshot();
    EXPECT_TRUE(saved.pages().empty());
    EXPECT_TRUE(saved.scent_cells().empty());
    EXPECT_TRUE(saved.storms().empty());
    EXPECT_TRUE(saved.strikes().empty());
    EXPECT_TRUE(saved.weather_clocks().empty());
    EXPECT_EQ(saved.soil().records(), store.soil().records());
    EXPECT_EQ(saved.irrigation().records(), store.irrigation().records());
    // Cover both existing-cell evolution and admission of new pages during a birth.
    ASSERT_TRUE(store.set_soil({-1, -1}, 888888));
    ASSERT_TRUE(store.set_irrigation({512, 512}, 100));
    EXPECT_EQ(saved.soil().sample({-1, -1}, 0), 999997);
    EXPECT_FALSE(saved.irrigation().initialized({512, 512}));
    store.restore_foliage(std::move(saved));
    EXPECT_EQ(store.serialize(), before);
}

TEST(FieldPageStateTest, RecordsWithoutFoliageSectionsKeepExactEncoding) {
    // Fixed FPG1 v2 records for sections 1, 2, 3, 4 and 7. Build the wire fixture
    // independently of serialize(), including every combination of absent sections.
    const std::array<unsigned, 5> types{1, 2, 3, 4, 7};
    std::array<std::string, 5> records{std::string(2600, '\0'),
                                       std::string(48, '\0'),
                                       std::string(36, '\0'),
                                       std::string(40, '\0'),
                                       std::string(16, '\0')};
    WriteU(records[0], 8, 1, 8); // One initialized ambient cell.
    WriteU(records[0], 40, 0x1234, 2);
    WriteU(records[1], 28, 20, 8);
    WriteU(records[1], 36, 100, 4);
    WriteU(records[1], 40, 31, 4);
    WriteU(records[1], 44, 9, 4);
    WriteU(records[2], 8, 29, 8);
    WriteU(records[2], 24, 0x3f000000, 4);
    WriteU(records[2], 28, 31, 4);
    WriteU(records[2], 32, 1, 4);
    WriteU(records[3], 0, 0xffffffff, 4);
    WriteU(records[3], 4, 512, 4);
    WriteU(records[3], 8, 0x3fc0000000000000ULL, 8);
    WriteU(records[3], 16, 0x4059200000000000ULL, 8);
    WriteU(records[4], 8, 13, 8);
    for (unsigned present = 1; present < 32; ++present) {
        SCOPED_TRACE(present);
        std::string expected("FPG1\x02\x00\x1f\x00", 8);
        expected.resize(12, '\0');
        WriteU(expected, 8, static_cast<unsigned>(std::popcount(present)), 4);
        for (std::size_t index = 0; index < records.size(); ++index) {
            if ((present & (1u << index)) == 0) {
                continue;
            }
            const auto offset = expected.size();
            expected.resize(offset + 10, '\0');
            WriteU(expected, offset, types[index], 2);
            WriteU(expected, offset + 2, records[index].size() + 4, 4);
            WriteU(expected, offset + 6, 1, 4);
            expected += records[index];
        }
        expected.resize(expected.size() + 8, '\0');
        Reseal(expected);
        if (present == 31) {
            ASSERT_EQ(expected.size(), 2810u);
            EXPECT_EQ(ReadU(expected, expected.size() - 8, 8), 0x1697a10d6dc9b053ULL);
        }
        FieldPageState restored;
        std::string error;
        ASSERT_TRUE(FieldPageState::parse(expected, restored, error)) << error;
        EXPECT_TRUE(restored.soil().empty());
        EXPECT_TRUE(restored.irrigation().empty());
        EXPECT_EQ(restored.serialize(), expected);
        EXPECT_EQ(restored.canonical_bytes(), "field_pages:v2:" + expected);
    }
}

TEST(FieldPageStateTest, AllSevenSectionsRoundTripAndFoliageCorruptionRefusesAtomically) {
    auto store = ActivatedStore();
    RegionalStorm storm;
    storm.lifetime_ticks = 100;
    RegionalStrike strike;
    ASSERT_TRUE(store.replace_weather({storm}, {strike}));
    ASSERT_TRUE(store.set_scent({0, 0}, {std::bit_cast<std::uint64_t>(1.0), 0, 0, 0}));
    ASSERT_TRUE(store.set_weather_age({0, 0}, 13));
    ASSERT_TRUE(store.set_soil({-1, -1}, 999997));
    ASSERT_TRUE(store.set_irrigation({0, 0}, 3999999));
    const auto bytes = store.serialize();
    ASSERT_EQ(ReadU(bytes, 8, 4), 7u);
    std::array<std::size_t, 7> offsets{};
    std::size_t cursor = 12;
    for (std::size_t index = 0; index < offsets.size(); ++index) {
        offsets[index] = cursor;
        ASSERT_EQ(ReadU(bytes, cursor, 2), index + 1);
        cursor += 6 + static_cast<std::size_t>(ReadU(bytes, cursor + 2, 4));
    }
    ASSERT_EQ(cursor, bytes.size() - 8);
    EXPECT_EQ(ReadU(bytes, offsets[4] + 10 + 40 + 255 * 4, 4), 999997u);
    EXPECT_EQ(ReadU(bytes, offsets[5] + 10 + 40, 4), 3999999u);
    FieldPageState destination;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, destination, error)) << error;
    EXPECT_EQ(destination.serialize(), bytes);
    EXPECT_EQ(destination.region_bytes({-1, -1}), store.region_bytes({-1, -1}));
    EXPECT_EQ(destination.region_bytes({0, 0}), store.region_bytes({0, 0}));
    ASSERT_TRUE(destination.set_soil({512, 512}, 7));
    ASSERT_TRUE(destination.set_weather_age({1, 1}, 42));
    const auto before = destination.serialize();
    const auto refuses = [&](std::size_t offset, std::uint64_t value, std::size_t width) {
        auto corrupt = bytes;
        WriteU(corrupt, offset, value, width);
        Reseal(corrupt);
        EXPECT_FALSE(FieldPageState::parse(corrupt, destination, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(destination.serialize(), before);
    };
    for (const std::size_t index : {std::size_t{4}, std::size_t{5}}) {
        SCOPED_TRACE(index);
        const auto section = offsets[index];
        const auto record = section + 10;
        const auto cell = index == 4 ? std::size_t{255} : std::size_t{0};
        const auto limit =
            index == 4 ? FieldPageState::kSoilBaseline : FieldPageState::kIrrigationLimit;
        refuses(section, 8, 2);     // Unsupported section.
        refuses(section, index, 2); // Duplicate section.
        refuses(section + 2, 4, 4);
        refuses(section + 6, 0, 4);
        refuses(section + 6, FoliageFieldPages::kMaxPages + 1, 4);
        refuses(record, 1048576, 4);                    // Exclusive world edge.
        refuses(record + 4, 0xffefffff, 4);             // Below the negative world edge.
        refuses(record + 8 + (cell / 64) * 8, 0, 8);    // Empty mask.
        refuses(record + 40 + cell * 4, 0xffffffff, 4); // Negative units.
        refuses(record + 40 + cell * 4, static_cast<std::uint32_t>(limit) + 1u, 4);
        refuses(record + 40 + 4, 1, 4); // Nonzero uninitialized slot.
    }
    refuses(8, 8, 4);
}

namespace {

FieldPageState OwnerWeatherFixture() {
    FieldPageState fields;
    const RegionalStorm source{
        {0, 0}, std::bit_cast<std::uint32_t>(256.0f), 0, 0, 0, 0, 1, 240, 1, 0};
    auto frozen = source;
    frozen.owner = {2, 0};
    frozen.center_x = std::bit_cast<std::uint32_t>(1280.0f);
    frozen.seed_salt = 2;
    const RegionalStrike strike{{0, 0}, 2, source.center_x, 0, 0, 1, 0};
    EXPECT_TRUE(fields.replace_weather({frozen, source}, {strike}));
    EXPECT_TRUE(fields.set_weather_age(source.owner, 7));
    EXPECT_TRUE(fields.set_weather_age(frozen.owner, 19));
    return fields;
}

void CheckOwnerWeatherReplacement() {
    auto fields = OwnerWeatherFixture();
    const auto before = fields.serialize();
    const auto* frozen = fields.owner_weather({2, 0});
    FieldPageState candidate;
    candidate.begin_weather_update(fields);
    auto& source = candidate.stage_weather_owner({0, 0});
    ASSERT_EQ(source.storms.size(), 1u);
    auto transferred = source.storms.front();
    transferred.owner = {1, 0};
    transferred.center_x = std::bit_cast<std::uint32_t>(600.0f);
    source.storms.clear();
    source.strikes.clear();
    source.clock = 8;
    auto& target = candidate.stage_weather_owner(transferred.owner);
    target.storms.push_back(transferred);
    ASSERT_TRUE(candidate.prepare_weather_update());
    EXPECT_EQ(candidate.staged_weather_records(), 3u);
    auto expected = fields;
    auto storms = fields.storms();
    storms.front() = transferred;
    ASSERT_TRUE(expected.replace_weather(storms, {}));
    ASSERT_TRUE(expected.set_weather_age({0, 0}, 8));
    const FieldPageView view(fields, &candidate);
    EXPECT_EQ(view.owner_weather({2, 0}), frozen);
    EXPECT_EQ(view.owner_weather({1, 0}), &target);
    EXPECT_EQ(view.storms(), expected.storms());
    EXPECT_EQ(view.strikes(), expected.strikes());
    EXPECT_EQ(view.ambient_bytes(31, true), expected.ambient_bytes(31, true));
    EXPECT_EQ(fields.serialize(), before);
    fields.adopt_weather_state(candidate);
    EXPECT_EQ(fields.owner_weather({1, 0}), &target);
    EXPECT_EQ(fields.owner_weather({2, 0}), frozen);
    EXPECT_EQ(fields.storm_count(), expected.storms().size());
    EXPECT_EQ(fields.strike_count(), expected.strikes().size());
    EXPECT_EQ(fields.weather_clock_count(), expected.weather_clocks().size());
    EXPECT_EQ(fields.serialize(), expected.serialize());
    FieldPageState parsed;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(fields.serialize(), parsed, error)) << error;
    EXPECT_EQ(parsed.serialize(), expected.serialize());
}

void CheckOwnerWeatherRefusalAndRemoval() {
    auto fields = OwnerWeatherFixture();
    const auto before = fields.serialize();
    for (const int refusal : {0, 1, 2, 3}) {
        FieldPageState candidate;
        candidate.begin_weather_update(fields);
        auto& source = candidate.stage_weather_owner({0, 0});
        if (refusal == 0) {
            source.storms.front().seed_salt = 2; // collision with an untouched owner
        } else if (refusal == 1) {
            const auto storm = source.storms.front();
            source.storms.resize(FieldPageState::kMaxOwnerStorms + 1, storm);
        } else if (refusal == 2) {
            source.clock = WorldClock::kTickLimit;
        } else {
            source.strikes.push_back(source.strikes.front());
        }
        EXPECT_FALSE(candidate.prepare_weather_update());
        EXPECT_EQ(fields.serialize(), before);
    }
    {
        FieldPageState discarded;
        discarded.begin_weather_update(fields);
        discarded.stage_weather_owner({0, 0}) = {};
        ASSERT_TRUE(discarded.prepare_weather_update());
        const FieldPageView view(fields, &discarded);
        ASSERT_NE(view.owner_weather({0, 0}), nullptr);
        EXPECT_TRUE(view.owner_weather({0, 0})->storms.empty());
        EXPECT_FALSE(discarded.owns_weather({0, 0}));
    }
    EXPECT_EQ(fields.serialize(), before);
    FieldPageState candidate;
    candidate.begin_weather_update(fields);
    candidate.stage_weather_owner({0, 0}) = {};
    ASSERT_TRUE(candidate.prepare_weather_update());
    fields.adopt_weather_state(candidate);
    EXPECT_FALSE(fields.owns_weather({0, 0}));
    EXPECT_EQ(fields.owner_weather({0, 0}), nullptr);
    EXPECT_EQ(fields.storm_count(), 1u);
    EXPECT_EQ(fields.strike_count(), 0u);
    EXPECT_EQ(fields.weather_clock_count(), 1u);
}

} // namespace

TEST(FieldPageStateTest, OwnerWeatherReplacementBorrowsUntouchedAuthorityAndPreservesBytes) {
    ASSERT_NO_FATAL_FAILURE(CheckOwnerWeatherReplacement());
}

TEST(FieldPageStateTest, OwnerWeatherReplacementRefusesConflictsAndDiscardsUnpublishedChanges) {
    ASSERT_NO_FATAL_FAILURE(CheckOwnerWeatherRefusalAndRemoval());
}

namespace {
void CheckCompactScentFloorWindow(ScentCellKey origin) {
    constexpr int side = 128;
    const auto floor = std::bit_cast<std::uint64_t>(FieldPageState::kScentFloor);
    const ScentCell uniform{floor, floor, floor, floor};
    std::vector<ScentCell> cells(std::size_t{side} * side, uniform);
    cells[1] = {std::bit_cast<std::uint64_t>(2.0), 0, floor, 1};
    cells[2] = {};
    FieldPageState source, candidate;
    ScentWindowWork work;
    ASSERT_TRUE(candidate.stage_scent_window(source, origin, side, cells, work));
    EXPECT_TRUE(source.empty());
    source.adopt_scent_state(candidate);
    ASSERT_EQ(source.scent_cells().size(), 1u);
    EXPECT_LE(source.scent_floor_blocks(), 17u * 17u);
    EXPECT_FALSE(source.empty());
    std::map<RegionKey, std::uint64_t> expected_work;
    for (int x = 0; x < side; ++x) {
        for (int z = 0; z < side; ++z) {
            const ScentCellKey key{origin.x + x, origin.z + z};
            const auto& expected =
                cells[static_cast<std::size_t>(x) * side + static_cast<std::size_t>(z)];
            EXPECT_EQ(source.scent_at(key), expected);
            if (expected != ScentCell{}) {
                ++expected_work[FieldPageState::region_of_scent_cell(key)];
            }
        }
    }
    EXPECT_EQ((std::map<RegionKey, std::uint64_t>(work.begin(), work.end())), expected_work);
    EXPECT_EQ(source.scent_at({origin.x - 1, origin.z}), ScentCell{});
    EXPECT_EQ(source.scent_at({origin.x, origin.z - 1}), ScentCell{});
    const auto bytes = source.serialize();
    EXPECT_EQ(ReadU(bytes, 4, 2), 3u);
    EXPECT_LT(bytes.size(), 12000u);
    EXPECT_EQ(source.canonical_bytes(), "field_pages:v3:" + bytes);
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(bytes, restored, error)) << error;
    EXPECT_EQ(restored.serialize(), bytes);
    for (const auto& [owner, count] : expected_work) {
        (void)count;
        EXPECT_TRUE(restored.owns_evolution_state(owner));
        EXPECT_EQ(restored.region_bytes(owner), source.region_bytes(owner));
        EXPECT_FALSE(restored.region_bytes(owner).empty());
    }
    ASSERT_TRUE(candidate.stage_scent_window(source, origin, side, cells, work));
    EXPECT_EQ(work.count, 0u);
    EXPECT_EQ(candidate.staged_scent_cells(), 0u);
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.serialize(), bytes);
    const ScentCellKey first{origin.x, origin.z};
    ASSERT_TRUE(restored.set_scent(first, {}));
    EXPECT_EQ(restored.scent_at(first), ScentCell{});
    EXPECT_EQ(restored.scent_at({origin.x, origin.z + 3}), uniform);
    const std::array<std::pair<ScentCellKey, ScentCell>, 1> updates{
        std::pair{ScentCellKey{origin.x, origin.z + 3}, ScentCell{}}};
    ASSERT_TRUE(restored.update_scent(updates));
    EXPECT_EQ(restored.scent_at(updates.front().first), ScentCell{});
    restored.clear();
    EXPECT_TRUE(restored.empty());
    EXPECT_EQ(restored.scent_floor_blocks(), 0u);
}

void CheckBoundedScentHistory(bool floors) {
    constexpr int side = 128;
    const auto bits = std::bit_cast<std::uint64_t>(floors ? FieldPageState::kScentFloor : 1.0);
    const ScentCell value{bits, bits, bits, bits};
    std::vector<ScentCell> cells(std::size_t{side} * side, value);
    FieldPageState source;
    ScentChangeBuffers buffers;
    // Twenty disjoint windows exceed both retention limits, including the old fifth-window failure.
    for (int window = 0; window < 20; ++window) {
        SCOPED_TRACE(window);
        const ScentCellKey origin{window * 1024, 0};
        FieldPageState candidate;
        candidate.reuse_scent_buffers(buffers);
        ScentWindowWork work;
        const auto before = source.serialize();
        ASSERT_TRUE(candidate.stage_scent_window(
            source, origin, side, cells, work, [](RegionKey) { return true; }));
        EXPECT_EQ(source.serialize(), before);
        // At capacity, each retired entry and any protected window entry is visited once.
        EXPECT_LE(candidate.scent_capture_visits(), cells.size() * 3);
        source.adopt_scent_state(candidate);
        candidate.reuse_scent_buffers(buffers);
        EXPECT_EQ(source.scent_at(origin), value);
        EXPECT_LE(source.scent_cells().size(), FieldPageState::kMaxScentCells);
        EXPECT_LE(source.scent_floor_blocks(), FieldPageState::kMaxScentFloorBlocks);
        if (floors) {
            EXPECT_TRUE(source.scent_cells().empty());
        }
    }
    EXPECT_EQ(source.scent_at({0, 0}), ScentCell{});
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(source.serialize(), restored, error)) << error;
    EXPECT_EQ(restored.serialize(), source.serialize());
    // Strict admissions still refuse at capacity and retain prior output counts.
    FieldPageState strict;
    ScentWindowWork refused_work;
    refused_work.add({7, 7});
    const auto refused_entries = refused_work.entries;
    EXPECT_FALSE(strict.stage_scent_window(restored, {30000, 0}, side, cells, refused_work));
    EXPECT_EQ(refused_work.entries, refused_entries);
    EXPECT_EQ(strict.staged_scent_cells(), 0u);
    // Returning to retired space remains a valid capture at either storage limit.
    FieldPageState returning;
    ScentWindowWork work;
    ASSERT_TRUE(returning.stage_scent_window(
        restored, {0, 0}, side, cells, work, [](RegionKey) { return true; }));
    restored.adopt_scent_state(returning);
    EXPECT_EQ(restored.scent_at({0, 0}), value);
}

void CheckRetirementProtectsCurrentWindow() {
    constexpr int side = 128;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    FieldPageState source;
    for (int x = 0; x < side / 2; ++x) {
        for (int z = 0; z < side; ++z) {
            ASSERT_TRUE(source.set_scent({x, z}, one));
        }
    }
    for (std::size_t count = source.scent_cells().size(); count < FieldPageState::kMaxScentCells;
         ++count) {
        ASSERT_TRUE(source.set_scent({900, static_cast<std::int32_t>(count)}, one));
    }
    FieldPageState candidate;
    const std::vector<ScentCell> cells(std::size_t{side} * side, one);
    ScentWindowWork work;
    ASSERT_TRUE(candidate.stage_scent_window(
        source, {0, 0}, side, cells, work, [](RegionKey) { return true; }));
    EXPECT_LE(candidate.scent_capture_visits(), cells.size() * 2);
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.scent_cells().size(), FieldPageState::kMaxScentCells);
    for (int x = 0; x < side; ++x) {
        for (int z = 0; z < side; ++z) {
            EXPECT_EQ(source.scent_at({x, z}), one);
        }
    }
}

void CheckScentRetirementWork(bool floors, bool mixed) {
    SCOPED_TRACE(floors);
    SCOPED_TRACE(mixed);
    constexpr int history_side = 32;
    constexpr int side = 128;
    const int owners = floors ? 256 : 64;
    const auto one = std::bit_cast<std::uint64_t>(1.0);
    const auto floor = std::bit_cast<std::uint64_t>(FieldPageState::kScentFloor);
    FieldPageState source;
    std::map<RegionKey, std::uint64_t> ignored;
    std::vector<ScentCell> history(std::size_t{history_side} * history_side);
    for (int owner = 0; owner < owners; ++owner) {
        for (int x = 0; x < history_side; ++x) {
            for (int z = 0; z < history_side; ++z) {
                // Partial, overlapping channel masks distinguish cells from blocks/channels.
                auto& cell = history[static_cast<std::size_t>(x * history_side + z)];
                cell = floors ? ((x + z) % 2 == 0 ? ScentCell{0, floor, floor, 0} : ScentCell{})
                              : ScentCell{one, one, one, one};
                if (mixed && owner < 64) {
                    cell[0] = one;
                }
            }
        }
        ASSERT_TRUE(source.capture_scent_window(
            {(owner - owners) * 512, 0}, history_side, history, ignored));
    }
    EXPECT_EQ(source.scent_cells().size(), floors && !mixed ? 0u : FieldPageState::kMaxScentCells);
    EXPECT_EQ(source.scent_floor_blocks(), floors ? FieldPageState::kMaxScentFloorBlocks : 0u);

    const RegionKey frozen{-owners, 0};
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.mark_edited(frozen, WorldClock{});
    ledger.schedule(WorldClock(1));
    const std::array pressure{RegionWork{frozen, 1, 0, 0, 0}};
    const auto digest = [&source](RegionKey owner) {
        return Fnv(source.region_bytes(owner));
    };
    ledger.schedule(WorldClock(2), {}, pressure, digest);
    ledger.schedule(WorldClock(3), {}, pressure, digest);
    ASSERT_EQ(ledger.records().at(frozen).state, RegionState::Frozen);
    const auto frozen_bytes = source.region_bytes(frozen);
    for (int owner = 1; owner < owners; ++owner) {
        ledger.activate_owned({owner - owners, 0}, WorldClock(3));
    }
    const auto can_retire = [&ledger](RegionKey owner) {
        const auto found = ledger.records().find(owner);
        return found != ledger.records().end() && found->second.state != RegionState::Frozen;
    };
    const ScentCell admitted =
        floors ? ScentCell{mixed ? one : 0, floor, floor, 0} : ScentCell{one, one, one, one};
    const std::vector<ScentCell> cells(std::size_t{side} * side, admitted);
    FieldPageState candidate;
    ScentWindowWork work;
    ASSERT_TRUE(candidate.stage_scent_window(source, {448, 448}, side, cells, work, can_retire));
    std::map<RegionKey, std::uint64_t> expected;
    // Four new near owners each admit a 64 x 64 quadrant. Sixteen historical owners
    // each lose a 32 x 32 patch (half populated for compact floors without explicit cells).
    for (const RegionKey owner : {RegionKey{0, 0}, {0, 1}, {1, 0}, {1, 1}}) {
        expected[owner] = 4096;
    }
    for (int owner = 1; owner <= 16; ++owner) {
        expected[{owner - owners, 0}] = floors && !mixed ? 512 : 1024;
    }
    // Fails before the fix: only the four near owners are reported.
    EXPECT_EQ((std::map<RegionKey, std::uint64_t>(work.begin(), work.end())), expected);
    EXPECT_EQ(work.count, expected.size());
    EXPECT_LE(candidate.scent_capture_visits(), cells.size() * 3);
    const auto staged = candidate.staged_scent_cells();
    // An unsuccessful partial retirement must preserve previously staged work and authority.
    EXPECT_FALSE(candidate.stage_scent_window(
        source, {448, 448}, side, cells, work, [owners](RegionKey owner) {
            return owner == RegionKey{1 - owners, 0};
        }));
    EXPECT_EQ((std::map<RegionKey, std::uint64_t>(work.begin(), work.end())), expected);
    EXPECT_EQ(candidate.staged_scent_cells(), staged);
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.region_bytes(frozen), frozen_bytes);
    for (int owner = 1; owner <= 16; ++owner) {
        EXPECT_EQ(source.scent_at({(owner - owners) * 512, 0}), ScentCell{});
    }
    EXPECT_EQ(source.scent_at({448, 448}), admitted);
    // Reusing the output on an unchanged window must discard all retirement counts.
    ASSERT_TRUE(candidate.stage_scent_window(source, {448, 448}, side, cells, work, can_retire));
    EXPECT_EQ(work.count, 0u);
    EXPECT_EQ(work.begin(), work.end());
    EXPECT_EQ(work.begin(), work.entries.data());
    EXPECT_EQ(candidate.scent_capture_visits(), cells.size());
}

void CheckFrozenScentCapacity(bool floors, bool mixed, bool thawed) {
    SCOPED_TRACE(floors);
    SCOPED_TRACE(mixed);
    SCOPED_TRACE(thawed);
    constexpr int side = 128;
    const auto bits = std::bit_cast<std::uint64_t>(floors ? FieldPageState::kScentFloor : 1.0);
    const ScentCell value{bits, bits, bits, bits};
    const std::vector<ScentCell> cells(std::size_t{side} * side, value);
    FieldPageState source;
    std::map<RegionKey, std::uint64_t> counts;
    // Fill exactly one owner's capacity: 256 x 256 explicit cells or 512 x 512 floor cells.
    const int extent = floors ? 512 : 256;
    for (int x = 0; x < extent; x += side) {
        for (int z = 0; z < extent; z += side) {
            ASSERT_TRUE(source.capture_scent_window({x, z}, side, cells, counts));
        }
    }
    const RegionKey protected_owner = mixed ? RegionKey{-1, -1} : RegionKey{0, 0};
    if (mixed) {
        const int removed_side = floors ? 8 : 1;
        const std::vector<ScentCell> zero(static_cast<std::size_t>(removed_side * removed_side));
        ASSERT_TRUE(source.capture_scent_window({0, 0}, removed_side, zero, counts));
        const std::array<ScentCell, 1> historical{value};
        ASSERT_TRUE(source.capture_scent_window({-8, -8}, 1, historical, counts));
    }
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.mark_edited(protected_owner, WorldClock{});
    ledger.schedule(WorldClock(1)); // Consume the activation wake.
    const std::array pressure{RegionWork{protected_owner, 1, 0, 0, 0}};
    const auto digest = [&source](RegionKey owner) {
        return Fnv(source.region_bytes(owner));
    };
    ledger.schedule(WorldClock(2), {}, pressure, digest);
    ledger.schedule(WorldClock(3), {}, pressure, digest);
    ASSERT_EQ(ledger.records().at(protected_owner).state, RegionState::Frozen);
    const auto protected_bytes = source.region_bytes(protected_owner);
    const auto frozen_digest = ledger.records().at(protected_owner).frozen_digest;
    ASSERT_EQ(frozen_digest, Fnv(protected_bytes));
    if (mixed) {
        ledger.activate_owned({0, 0}, WorldClock(3));
    }
    if (thawed) {
        ledger.activate_owned(protected_owner, WorldClock(3));
        ledger.schedule(WorldClock(4), {}, {}, digest);
        ASSERT_EQ(ledger.records().at(protected_owner).state, RegionState::Active);
        ASSERT_EQ(ledger.records().at(protected_owner).frozen_digest, frozen_digest);
    }
    std::size_t retirement_queries = 0;
    const auto can_retire = [&ledger, &retirement_queries](RegionKey owner) {
        ++retirement_queries;
        const auto found = ledger.records().find(owner);
        return found != ledger.records().end() && found->second.state != RegionState::Frozen;
    };
    FieldPageState candidate;
    ScentWindowWork work;
    work.add({9, 9});
    const auto previous_work = work.entries;
    const auto before = source.serialize();
    const bool same_owner = !floors && !mixed && thawed;
    const ScentCellKey origin{same_owner ? 256 : 1024, 0};
    const bool admitted =
        candidate.stage_scent_window(source, origin, side, cells, work, can_retire);
    EXPECT_EQ(admitted, mixed || thawed);
    EXPECT_LE(retirement_queries, cells.size() * 2);
    EXPECT_EQ(source.serialize(), before);
    if (!mixed && !thawed) {
        EXPECT_EQ(work.entries, previous_work);
        EXPECT_EQ(work.count, 1u);
        EXPECT_EQ(candidate.staged_scent_cells(), 0u);
    }
    if (same_owner) {
        const std::map<RegionKey, std::uint64_t> expected{{protected_owner, cells.size() * 2}};
        EXPECT_EQ((std::map<RegionKey, std::uint64_t>(work.begin(), work.end())), expected);
    }
    source.adopt_scent_state(candidate);
    if (thawed) {
        EXPECT_NE(source.region_bytes(protected_owner), protected_bytes);
    } else {
        EXPECT_EQ(source.region_bytes(protected_owner), protected_bytes);
        EXPECT_EQ(Fnv(source.region_bytes(protected_owner)), frozen_digest);
    }
    EXPECT_EQ(ledger.records().at(protected_owner).frozen_digest, frozen_digest);
    FieldPageState reopened;
    ActiveRegionLedger reopened_ledger;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(source.serialize(), reopened, error)) << error;
    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), reopened_ledger, error)) << error;
    EXPECT_EQ(reopened.serialize(), source.serialize());
    EXPECT_EQ(reopened_ledger.canonical_bytes(), ledger.canonical_bytes());
    EXPECT_EQ(reopened.region_bytes(protected_owner), source.region_bytes(protected_owner));
    EXPECT_EQ(reopened_ledger.records().at(protected_owner).frozen_digest, frozen_digest);
    if (!thawed) {
        EXPECT_EQ(Fnv(reopened.region_bytes(protected_owner)),
                  reopened_ledger.records().at(protected_owner).frozen_digest);
    }
}

void CheckFloorEncodingRefusalsAndRollback() {
    const auto floor = std::bit_cast<std::uint64_t>(FieldPageState::kScentFloor);
    const ScentCell value{floor, floor, floor, floor};
    const std::array<ScentCell, 1> cells{value};
    FieldPageState source, candidate;
    ScentWindowWork work;
    ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, 1, cells, work));
    source.adopt_scent_state(candidate);
    const auto bytes = source.serialize();
    // The sole section is a 40-byte floor record: key then four masks.
    EXPECT_EQ(ReadU(bytes, 12, 2), 8u);
    for (const auto offset : {std::size_t{4}, std::size_t{22}, std::size_t{26}, std::size_t{30}}) {
        auto corrupt = bytes;
        if (offset == 4) {
            WriteU(corrupt, offset, 2, 2); // Floor blocks require version 3.
        } else if (offset == 30) {
            for (std::size_t channel = 0; channel < 4; ++channel) {
                WriteU(corrupt, offset + channel * 8, 0, 8); // No empty floor block records.
            }
        } else {
            WriteU(corrupt, offset, 1, 4); // Unaligned block origin on either axis.
        }
        Reseal(corrupt);
        EXPECT_TRUE(RefusedUntouched(corrupt));
    }
    auto excessive_count = bytes;
    WriteU(excessive_count, 18, FieldPageState::kMaxScentFloorBlocks + 1, 4);
    Reseal(excessive_count);
    EXPECT_TRUE(RefusedUntouched(excessive_count));
    FieldPageState mixed;
    const std::array<ScentCell, 1> mixed_cells{
        ScentCell{std::bit_cast<std::uint64_t>(1.0), floor, floor, floor}};
    std::map<RegionKey, std::uint64_t> mixed_work;
    ASSERT_TRUE(mixed.capture_scent_window({0, 0}, 1, mixed_cells, mixed_work));
    auto conflict = mixed.serialize();
    // Section 4 occupies bytes [12,62); section 8's first channel mask starts at 80.
    WriteU(conflict, 80, 1, 8);
    Reseal(conflict);
    EXPECT_TRUE(RefusedUntouched(conflict));
    std::array<ScentCell, 1> changed{ScentCell{}};
    ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, 1, changed, work));
    const auto staged = candidate.staged_scent_cells();
    const auto completed = work.entries;
    changed[0][0] = std::bit_cast<std::uint64_t>(-0.0);
    EXPECT_FALSE(candidate.stage_scent_window(
        source, {0, 0}, 1, changed, work, [](RegionKey) { return true; }));
    EXPECT_EQ(source.serialize(), bytes);
    EXPECT_EQ(candidate.staged_scent_cells(), staged);
    EXPECT_EQ(work.entries, completed);
    source.adopt_scent_state(candidate);
    EXPECT_TRUE(source.empty());
    // Unchanged legacy floor cells keep their exact encoding, including in frozen authority.
    ASSERT_TRUE(source.set_scent({0, 0}, value));
    const auto legacy = source.serialize();
    ASSERT_TRUE(candidate.stage_scent_window(source, {0, 0}, 1, cells, work));
    source.adopt_scent_state(candidate);
    EXPECT_EQ(work.count, 0u);
    EXPECT_EQ(source.serialize(), legacy);
}
} // namespace

void CheckFloorValuesDoNotConsumeSparseCapacity() {
    constexpr int side = 128;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    const auto floor_bits = std::bit_cast<std::uint64_t>(FieldPageState::kScentFloor);
    const ScentCell floor{floor_bits, floor_bits, floor_bits, floor_bits};
    FieldPageState source;
    for (std::size_t count = 0; count < FieldPageState::kMaxScentCells; ++count) {
        ASSERT_TRUE(source.set_scent({900, static_cast<std::int32_t>(count)}, one));
    }
    ASSERT_EQ(source.scent_cells().size(), FieldPageState::kMaxScentCells);
    // A window of uniform floor values lives in compact blocks, so a strict capture at the
    // sparse limit must still be admitted without retiring or refusing anything.
    const std::vector<ScentCell> cells(std::size_t{side} * side, floor);
    FieldPageState candidate;
    ScentWindowWork work;
    ASSERT_TRUE(candidate.stage_scent_window(source, {30000, 0}, side, cells, work));
    source.adopt_scent_state(candidate);
    EXPECT_EQ(source.scent_cells().size(), FieldPageState::kMaxScentCells);
    EXPECT_EQ(source.scent_floor_blocks(), 256u);
    EXPECT_EQ(source.scent_at({30000, 0}), floor);
    EXPECT_EQ(source.scent_at({900, 0}), one);
}

TEST(FieldPageStateTest, CompactScentFloorsPreserveExactChannelsOwnersAndReopen) {
    for (const ScentCellKey origin : {ScentCellKey{0, 0}, {-13, -67}, {448, 448}}) {
        ASSERT_NO_FATAL_FAILURE(CheckCompactScentFloorWindow(origin));
    }
}

TEST(FieldPageStateTest, ScentHistoryRetiresOutsideTheCurrentWindowAtBothLimits) {
    ASSERT_NO_FATAL_FAILURE(CheckBoundedScentHistory(false));
    ASSERT_NO_FATAL_FAILURE(CheckBoundedScentHistory(true));
    ASSERT_NO_FATAL_FAILURE(CheckRetirementProtectsCurrentWindow());
}

TEST(FieldPageStateTest, ScentRetirementCountsHistoricalOwnersAndPreservesFrozenAuthority) {
    ASSERT_NO_FATAL_FAILURE(CheckScentRetirementWork(false, false));
    ASSERT_NO_FATAL_FAILURE(CheckScentRetirementWork(true, false));
    ASSERT_NO_FATAL_FAILURE(CheckScentRetirementWork(true, true));
}

TEST(FieldPageStateTest, CompactScentFloorValuesDoNotConsumeSparseCapacity) {
    ASSERT_NO_FATAL_FAILURE(CheckFloorValuesDoNotConsumeSparseCapacity());
}

TEST(FieldPageStateTest, ScentFloorEncodingRefusalsLeaveAuthorityAndCandidateUntouched) {
    ASSERT_NO_FATAL_FAILURE(CheckFloorEncodingRefusalsAndRollback());
}

TEST(FieldPageStateTest, ScentCapacityPreservesFrozenOwnerBytesAndDigestAcrossReload) {
    for (const bool floors : {false, true}) {
        ASSERT_NO_FATAL_FAILURE(CheckFrozenScentCapacity(floors, false, false));
        ASSERT_NO_FATAL_FAILURE(CheckFrozenScentCapacity(floors, true, false));
    }
}

TEST(FieldPageStateTest, ScentCapacityRetiresThawedOwnerHistoryAcrossReload) {
    for (const bool floors : {false, true}) {
        for (const bool mixed : {false, true}) {
            ASSERT_NO_FATAL_FAILURE(CheckFrozenScentCapacity(floors, mixed, true));
        }
    }
}

namespace {
TEST(FieldPageStateTest, DenseScentBatchPreservesBytesAcrossEraseInsertAndMovingDomains) {
    FieldPageState store, reference;
    for (int tick = 0; tick < 6; ++tick) {
        std::vector<std::pair<ScentCellKey, ScentCell>> updates;
        for (int z = -8 + tick; z < 8 + tick; ++z)
            for (int x = -8 - tick; x < 8 - tick; ++x) {
                ScentCell value{};
                if ((x + z + tick) % 3 != 0)
                    value[static_cast<std::size_t>(tick % 4)] =
                        std::bit_cast<std::uint64_t>(1.0 + tick);
                updates.emplace_back(ScentCellKey{x, z}, value);
                ASSERT_TRUE(reference.set_scent({x, z}, value));
            }
        ASSERT_TRUE(store.update_scent(updates));
        EXPECT_EQ(store.serialize(), reference.serialize());
        EXPECT_EQ(store.canonical_bytes(), reference.canonical_bytes());
    }
}

TEST(FieldPageStateTest, InitializationCountsFollowMasksAcrossPartialSnapshotsLoadAndClear) {
    FieldPageState store;
    const std::vector<RegionKey> keys{{-32768, 0}, {-2, -1}, {-1, 0}, {0, 0}, {1, 0}, {32767, 0}};
    const auto check = [&keys](const FieldPageState& state) {
        for (const auto key : keys) {
            std::size_t count = 0;
            for (const auto& [x, z] : FieldPageState::cells_of_region(key))
                count += state.initialized(x, z);
            EXPECT_EQ(state.owned_initialized_cells(key), count);
            EXPECT_EQ(state.owns_region(key), count != 0);
        }
    };
    for (const auto key : keys) {
        ASSERT_TRUE(store.activate_region(key, kSeed, 0));
        check(store);
        const auto before = store.serialize();
        ASSERT_TRUE(store.activate_region(key, 9999, 800));
        EXPECT_EQ(store.serialize(), before); // Fully initialized admission must not reseed.
    }
    std::map<RegionKey, ActiveRegionRecord> records;
    records[{0, 0}] = {};
    const std::vector<RegionKey> due{{0, 0}};
    auto subset = store.scheduled_snapshot(records, due, 1);
    check(subset); // Shared pages can contain only part of another owner's cells.
    const auto partial = subset.owned_initialized_cells({1, 0});
    EXPECT_GT(partial, 0u);
    EXPECT_LT(partial, FieldPageState::cells_of_region({1, 0}).size());
    ASSERT_TRUE(subset.activate_region({1, 0}, kSeed, 2));
    check(subset);
    EXPECT_EQ(subset.owned_initialized_cells({1, 0}),
              FieldPageState::cells_of_region({1, 0}).size());
    const auto bytes = store.serialize();
    std::string error;
    FieldPageState restored;
    ASSERT_TRUE(FieldPageState::parse(bytes, restored, error)) << error;
    check(restored);
    FieldPageState assigned;
    ASSERT_TRUE(assigned.activate_region({7, 7}, kSeed, 0));
    assigned = restored;
    check(assigned);
    EXPECT_EQ(assigned.owned_initialized_cells({7, 7}), 0u);
    EXPECT_EQ(assigned.serialize(), bytes);
    const auto& self = assigned;
    assigned = self;
    check(assigned);
    auto copied = assigned;
    check(copied);
    assigned = std::move(copied);
    check(assigned);
    auto corrupt = bytes;
    corrupt.back() ^= 1;
    EXPECT_FALSE(FieldPageState::parse(corrupt, restored, error));
    check(restored);
    EXPECT_EQ(restored.serialize(), bytes);
    restored.clear();
    check(restored);
    ASSERT_TRUE(restored.activate_region({0, 0}, kSeed, 9));
    check(restored);
}

TEST(FieldPageStateTest, ScentColumnWalkHandlesEmptyColumnsErasureEditsLoadAndWideFallback) {
    FieldPageState store, reference;
    const ScentCell one{std::bit_cast<std::uint64_t>(1.0), 0, 0, 0};
    // Empty columns' lower_bound would alias the node erased in the adjacent column.
    ASSERT_TRUE(store.set_scent({1, 0}, one));
    ASSERT_TRUE(reference.set_scent({1, 0}, one));
    const auto apply = [&store, &reference](const auto& updates) {
        for (const auto& [key, value] : updates)
            ASSERT_TRUE(reference.set_scent(key, value));
        ASSERT_TRUE(store.update_scent(updates));
        EXPECT_EQ(store.serialize(), reference.serialize());
    };
    apply(std::vector<std::pair<ScentCellKey, ScentCell>>{
        {{0, 0}, {}}, {{1, 0}, {}}, {{0, 1}, one}, {{1, 1}, one}});
    ASSERT_TRUE(store.set_scent({0, 1}, {}));
    ASSERT_TRUE(reference.set_scent({0, 1}, {}));
    FieldPageState restored;
    std::string error;
    ASSERT_TRUE(FieldPageState::parse(store.serialize(), restored, error)) << error;
    store = std::move(restored);
    apply(std::vector<std::pair<ScentCellKey, ScentCell>>{
        {{-2, -1}, one}, {{1, 1}, {}}, {{-2, 4}, one}, {{1, 4}, {}}});
    apply(std::vector<std::pair<ScentCellKey, ScentCell>>{
        {{-200, -2}, one}, {{200, -2}, one}, {{-200, 9}, {}}, {{200, 9}, one}});
}
} // namespace
