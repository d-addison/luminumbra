#include "ActiveRegionLedger.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
void Append(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (i * 8)) & 255));
}
std::uint64_t Hash(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char character : bytes) {
        const auto byte = static_cast<unsigned char>(character);
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}
std::uint64_t Sum(std::uint64_t a, std::uint64_t b) {
    return a + std::min(b, std::numeric_limits<std::uint64_t>::max() - a);
}
bool ValidConfig(RegionSchedulerConfig config) {
    return config.hold_ticks > 0 && config.reduced_shift > 0 && config.reduced_shift <= 16;
}
bool ValidKey(RegionKey key) {
    // Existing packed chunk identity: [-2^20, 2^20) chunks / 32.
    return key.x >= -32768 && key.x < 32768 && key.z >= -32768 && key.z < 32768;
}
int Rank(const ActiveRegionRecord& record) {
    return record.pinned ? 0 : record.edited ? 1 : 2;
}
class Reader {
public:
    explicit Reader(std::string_view bytes)
        : m_bytes(bytes) {}
    std::uint64_t read(unsigned width) {
        if (m_offset + width > m_bytes.size())
            throw std::invalid_argument("truncated ledger");
        std::uint64_t value = 0;
        for (unsigned i = 0; i < width; ++i)
            value |= std::uint64_t{static_cast<unsigned char>(m_bytes[m_offset++])} << (8 * i);
        return value;
    }

private:
    std::string_view m_bytes;
    std::size_t m_offset = 0;
};
bool ReadFoliageCompletions(std::string_view value,
                            const std::map<RegionKey, ActiveRegionRecord>& records,
                            std::uint64_t ceiling,
                            std::map<RegionKey, std::uint64_t>& completions) {
    if (value.size() < 4)
        return false;
    Reader stamps(value);
    const auto owners = stamps.read(4);
    // Check the <= 2^20 owner bound before size arithmetic or node allocation.
    if (owners == 0 || owners > records.size() || value.size() != 4 + 16 * owners)
        return false;
    std::optional<RegionKey> prior;
    for (std::uint64_t entry = 0; entry < owners; ++entry) {
        const RegionKey key{
            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(stamps.read(4))),
            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(stamps.read(4)))};
        const auto stamp = stamps.read(8);
        if (!records.contains(key) || (prior && key <= *prior) || stamp >= WorldClock::kTickLimit ||
            stamp > ceiling)
            return false;
        completions.emplace(key, stamp);
        prior = key;
    }
    return true;
}
} // namespace

ActiveRegionLedger::ActiveRegionLedger(RegionSchedulerConfig config, const WorldClock& clock)
    : m_config(config)
    , m_tick(clock.tick())
    , m_headerTick(clock.tick()) {
    if (!ValidConfig(config))
        throw std::invalid_argument("Invalid active-region scheduler configuration");
}
ActiveRegionLedger::ActiveRegionLedger(const ActiveRegionLedger& other)
    : m_completedWork(other.completed_work())
    , m_foliageCompletions(other.m_foliageCompletions)
    , m_energyAges(other.energy_ages())
    , m_waterDebts(other.m_waterDebts)
    , m_config(other.m_config)
    , m_records(other.m_records)
    , m_legacyFrozenDigests(other.m_legacyFrozenDigests)
    , m_frozenHistoryCount(other.m_frozenHistoryCount)
    , m_localAnchor(other.m_localAnchor)
    , m_tick(other.m_tick)
    , m_headerTick(other.m_headerTick)
    , m_nextPersistentId(other.m_nextPersistentId)
    , m_creatureContent(other.m_creatureContent)
    , m_populationHistory(other.m_populationHistory)
    , m_collectActivations(other.m_collectActivations) {}

ActiveRegionLedger& ActiveRegionLedger::operator=(const ActiveRegionLedger& other) {
    if (this != &other) {
        ActiveRegionLedger next(other);
        *this = std::move(next);
    }
    return *this;
}
ActiveRegionLedger::ActiveRegionLedger(ActiveRegionLedger&& other) noexcept
    : ActiveRegionLedger() {
    swap(other);
}
ActiveRegionLedger& ActiveRegionLedger::operator=(ActiveRegionLedger&& other) noexcept {
    if (this != &other) {
        ActiveRegionLedger next(std::move(other));
        swap(next);
    }
    return *this;
}
void ActiveRegionLedger::swap(ActiveRegionLedger& other) noexcept {
    using std::swap;
    swap(m_scheduleScratch, other.m_scheduleScratch);
    swap(m_ownersSinceSchedule, other.m_ownersSinceSchedule);
    swap(m_energyPublication, other.m_energyPublication);
    swap(m_completedWork, other.m_completedWork);
    swap(m_foliageCompletions, other.m_foliageCompletions);
    swap(m_energyAges, other.m_energyAges);
    swap(m_waterDebts, other.m_waterDebts);
    swap(m_config, other.m_config);
    swap(m_records, other.m_records);
    swap(m_legacyFrozenDigests, other.m_legacyFrozenDigests);
    swap(m_frozenHistoryCount, other.m_frozenHistoryCount);
    swap(m_capacityRecordVisits, other.m_capacityRecordVisits);
    swap(m_localAnchor, other.m_localAnchor);
    swap(m_tick, other.m_tick);
    swap(m_headerTick, other.m_headerTick);
    swap(m_nextPersistentId, other.m_nextPersistentId);
    swap(m_creatureContent, other.m_creatureContent);
    swap(m_populationHistory, other.m_populationHistory);
    swap(m_collectActivations, other.m_collectActivations);
}
bool ActiveRegionLedger::valid_anchor(const Vec3& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && p.x >= -16777216.0f &&
           p.x < 16777216.0f && p.z >= -16777216.0f && p.z < 16777216.0f;
}
RegionKey ActiveRegionLedger::region_at(const Vec3& position) {
    if (!valid_anchor(position))
        throw std::invalid_argument("Invalid simulation anchor");
    return {static_cast<std::int32_t>(std::floor(static_cast<double>(position.x) / 512.0)),
            static_cast<std::int32_t>(std::floor(static_cast<double>(position.z) / 512.0))};
}
void ActiveRegionLedger::set_local_anchor(const Vec3& walking_feet) {
    if (!valid_anchor(walking_feet))
        throw std::invalid_argument("Invalid simulation anchor");
    m_localAnchor = walking_feet;
    // Canonicalise signed zero, including anchor hashes and persisted bits.
    for (int axis = 0; axis < 3; ++axis)
        if ((*m_localAnchor)[axis] == 0.0f)
            (*m_localAnchor)[axis] = 0.0f;
}
bool ActiveRegionLedger::try_set_local_anchor(const Vec3& walking_feet) noexcept {
    if (!valid_anchor(walking_feet))
        return false;
    set_local_anchor(walking_feet);
    return true;
}
bool ActiveRegionLedger::can_activate(RegionKey key) const {
    return ValidKey(key) &&
           (m_records.contains(key) ||
            (m_records.size() < kMaxRegions && encodable_with_counts(energy_ages().size(),
                                                                     m_waterDebts.size(),
                                                                     std::nullopt,
                                                                     false,
                                                                     m_records.size() + 1)));
}
void ActiveRegionLedger::activate_owned(RegionKey key, const WorldClock& clock) {
    activate(key, clock).wake_pending = true;
}
void ActiveRegionLedger::mark_edited(RegionKey key, const WorldClock& clock) {
    auto& record = activate(key, clock);
    record.edited = true;
    // Preserve historical record bookkeeping while a resume is pending.
    // These matching stamps are not foliage completion evidence.
    if (record.frozen_at == 0 || record.last_edit == 0 || record.last_edit != record.last_ticked) {
        record.last_edit = clock.tick();
    }
    record.wake_pending = true;
}
void ActiveRegionLedger::wake_frozen(RegionKey key) noexcept {
    const auto record = m_records.find(key);
    if (record != m_records.end() && record->second.state == RegionState::Frozen)
        record->second.wake_pending = true;
}
void ActiveRegionLedger::pin(RegionKey key, bool pinned, const WorldClock& clock) {
    if (!pinned && !m_records.contains(key))
        return;
    auto& record = activate(key, clock);
    record.pinned = pinned;
    if (pinned)
        record.wake_pending = true;
}
void ActiveRegionLedger::set_populated(RegionKey key, bool populated) {
    m_records.at(key).populated = populated;
}
void ActiveRegionLedger::replace_population(std::span<const RegionKey> previous,
                                            std::span<const RegionKey> current) {
    if (!prepare_owner_adoption(current))
        throw std::length_error("Creature population exceeds region capacity");
    commit_owner_adoption();
    for (const auto key : previous) {
        if (auto found = m_records.find(key); found != m_records.end())
            found->second.populated = false;
    }
    for (const auto key : current)
        set_populated(key, true);
}

void ActiveRegionLedger::set_water_cursor(RegionKey key, std::uint64_t cursor) {
    m_records.at(key).water_cursor = cursor;
}
bool ActiveRegionLedger::set_water_debts(const WaterDebts& debts) {
    if (debts.size() > kMaxRegions)
        return false;
    for (const auto& [key, debt] : debts)
        if (!m_records.contains(key) || debt == 0 || debt > kMaxWaterDebt)
            return false;
    if (!encodable_with_counts(m_energyAges.size(), debts.size()))
        return false;
    auto next = debts;
    m_waterDebts.swap(next);
    return true;
}
bool ActiveRegionLedger::acknowledge_resume(const RegionKey& key, std::uint64_t frozen_at) {
    const auto it = m_records.find(key);
    if (it == m_records.end() || it->second.state == RegionState::Frozen || frozen_at == 0 ||
        it->second.frozen_at != frozen_at)
        return false;
    it->second.frozen_at = 0;
    if (!inspect_frozen_history(it->second))
        --m_frozenHistoryCount;
    it->second.last_ticked = m_tick;
    return true;
}
void ActiveRegionLedger::mark_saved(const WorldClock& clock) {
    for (auto& [key, record] : m_records) {
        (void)key;
        record.last_save = clock.tick();
    }
    // The ceiling is deliberately not raised here. A save whose clock runs ahead
    // of everything this ledger knows about must stamp a last_save above the
    // ceiling and fail its own decode check, which is how an inconsistent
    // metadata/ledger pair is refused rather than written.
}
struct ActiveRegionLedger::EnergyPublication {
    using Registers = std::map<RegionKey, std::uint64_t>;
    Registers completed, new_ages;
    std::map<RegionKey, ActiveRegionRecord> adopted_owners;
    std::vector<Registers::node_type> spare;
    std::vector<std::pair<RegionKey, std::uint64_t>> ages;
    // Prepared foliage completion nodes, with the stamp tick and the count of new owners.
    Registers foliage;
    std::uint64_t foliage_tick = 0;
    std::size_t foliage_new = 0;
    std::size_t growths = 0;
    std::uint64_t next_id = 1;
    void recycle(Registers& registers) {
        if (spare.capacity() < spare.size() + registers.size()) {
            spare.reserve((std::max)(spare.capacity() * 2, spare.size() + registers.size()));
            ++growths;
        }
        while (!registers.empty())
            spare.push_back(registers.extract(registers.begin()));
    }
    std::uint64_t& work(RegionKey key) {
        if (const auto found = completed.find(key); found != completed.end())
            return found->second;
        if (spare.empty()) {
            ++growths;
            return completed[key];
        }
        auto node = std::move(spare.back());
        spare.pop_back();
        node.key() = key;
        node.mapped() = 0;
        return completed.insert(std::move(node)).position->second;
    }
};

bool ActiveRegionLedger::prepare_water_patch(std::span<const WaterPatch> patches,
                                             WaterDebts& scratch,
                                             std::span<const RegionWork> pending_work) const {
    if (patches.size() > kMaxRegions || &scratch == &m_waterDebts) {
        return false;
    }
    auto count = m_waterDebts.size();
    for (std::size_t i = 0; i < patches.size(); ++i) {
        const auto& patch = patches[i];
        const auto record = m_records.find(patch.key);
        if ((i != 0 && patches[i - 1].key >= patch.key) || record == m_records.end() ||
            record->second.state == RegionState::Frozen || patch.debt > kMaxWaterDebt) {
            return false;
        }
        count -= m_waterDebts.contains(patch.key) ? std::size_t{1} : std::size_t{0};
        if (patch.debt != 0) {
            ++count;
        }
    }
    // Every count is <= 2^20; the full envelope sum fits even 32-bit size_t.
    const auto extension_bytes = [](std::size_t owners) {
        return owners == 0 ? std::size_t{0} : 10u + 16u * owners;
    };
    const auto bytes = kHeaderBytes + m_records.size() * kRecordBytes + 8u + 4u + 7u +
                       (m_nextPersistentId == 1 ? 0u : 14u) + creature_extension_bytes() +
                       extension_bytes(energy_ages().size()) + extension_bytes(count) +
                       extension_bytes(completed_work().size()) +
                       extension_bytes(m_foliageCompletions.size());
    if (count > kMaxRegions || bytes > kMaxFileBytes) {
        return false;
    }
    if (!pending_work.empty()) {
        // Saturating nonnegative sums stay positive across duplicate owner entries.
        // Known-owner validation bounds this set to kMaxRegions nodes.
        std::set<RegionKey> owners;
        for (const auto& work : pending_work) {
            if (!m_records.contains(work.key)) {
                return false;
            }
            const auto total = Sum(Sum(work.region_ticks, work.entity_updates),
                                   Sum(work.water_cells, work.page_updates));
            if (total != 0) {
                owners.insert(work.key);
            }
        }
        std::size_t additions = 0;
        if (m_energyPublication) {
            for (const auto& [key, record] : m_energyPublication->adopted_owners) {
                (void)record;
                additions += m_records.contains(key) ? 0u : 1u;
            }
        }
        if (additions > kMaxRegions - m_records.size() ||
            !encodable_with_counts(energy_ages().size(),
                                   count,
                                   owners.size(),
                                   next_persistent_id() != 1,
                                   m_records.size() + additions)) {
            return false;
        }
    }
    WaterDebts next;
    for (const auto& patch : patches) {
        if (patch.debt != 0) {
            next.emplace(patch.key, patch.debt);
        }
    }
    scratch.swap(next);
    return true;
}

void ActiveRegionLedger::reserve_owner_additions(std::size_t count) {
    // A key can enter the records only once between schedules. Leave publication
    // allocation-free even when a callback activates an owner during adoption.
    const auto required = m_ownersSinceSchedule.size() + count;
    if (required > m_ownersSinceSchedule.capacity()) {
        const auto growth = std::max(required, m_ownersSinceSchedule.capacity() * 2);
        m_ownersSinceSchedule.reserve(std::min<std::size_t>(kMaxRegions, growth));
    }
}

void ActiveRegionLedger::mark_materialized_edit(RegionKey key, const WorldClock& clock) {
    if (!ValidKey(key) || clock.tick() < m_headerTick)
        throw std::invalid_argument("Invalid region activation");
    const auto records = m_records.size() + (m_records.contains(key) ? 0u : 1u);
    const auto completions =
        m_foliageCompletions.size() + (m_foliageCompletions.contains(key) ? 0u : 1u);
    if (!encodable_with_counts(
            m_energyAges.size(), m_waterDebts.size(), std::nullopt, false, records, completions))
        throw std::length_error("Active-region ledger file capacity reached");
    // Prepare the single bounded node before activation can change any live state.
    std::map<RegionKey, std::uint64_t> prepared;
    if (!m_foliageCompletions.contains(key))
        prepared.emplace(key, clock.tick());
    // A thaw is a new owner for the next preflight, which reads this list instead of
    // the schedule. Reserve before any state changes so the push below cannot throw.
    const auto existing = m_records.find(key);
    const bool thaws = existing != m_records.end() && existing->second.state == RegionState::Frozen;
    if (thaws && m_scheduleScratch)
        reserve_owner_additions(
            1 + (m_energyPublication ? m_energyPublication->adopted_owners.size() : 0u));
    mark_edited(key, clock);
    m_foliageCompletions.merge(prepared);
    m_foliageCompletions.find(key)->second = clock.tick();
    auto& record = m_records.at(key);
    record.last_edit = clock.tick();
    record.last_ticked = clock.tick();
    if (record.state == RegionState::Frozen) {
        if (const auto prior = m_populationHistory.find(key); prior != m_populationHistory.end())
            prior->second = true;
        record.state = RegionState::Active;
        record.cadence_shift = 0;
        record.cadence_phase = 0;
        if (m_scheduleScratch)
            m_ownersSinceSchedule.push_back(key);
    }
}
ActiveRegionRecord& ActiveRegionLedger::activate(RegionKey key, const WorldClock& clock) {
    if (!ValidKey(key) || clock.tick() < m_headerTick)
        throw std::invalid_argument("Invalid region activation");
    auto it = m_records.find(key);
    if (it == m_records.end()) {
        if (!can_activate(key))
            throw std::length_error("Active-region ledger capacity reached");
        if (m_scheduleScratch) {
            const auto pending =
                m_energyPublication ? m_energyPublication->adopted_owners.size() : 0u;
            reserve_owner_additions(pending + 1);
        }
        it = m_records.try_emplace(key).first;
        it->second.first_active = clock.tick();
        if (m_scheduleScratch)
            m_ownersSinceSchedule.push_back(key);
    }
    m_headerTick = clock.tick();
    return it->second;
}

bool ActiveRegionLedger::prepare_owner_adoption(std::span<const RegionKey> owners) {
    if (owners.size() > kMaxRegions)
        return false;
    std::size_t additions = 0;
    for (std::size_t index = 0; index < owners.size(); ++index) {
        const auto key = owners[index];
        if (!ValidKey(key) || (index != 0 && owners[index - 1] >= key))
            return false;
        additions += m_records.contains(key) ? 0u : 1u;
    }
    if (additions > kMaxRegions - m_records.size() ||
        !encodable_with_counts(m_energyAges.size(),
                               m_waterDebts.size(),
                               std::nullopt,
                               false,
                               m_records.size() + additions))
        return false;
    // At most kMaxRegions nodes, checked against the combined envelope before allocation.
    std::map<RegionKey, ActiveRegionRecord> staged;
    for (const auto key : owners) {
        if (!m_records.contains(key)) {
            auto& record = staged[key];
            record.first_active = m_tick;
            record.last_ticked = m_tick;
        }
    }
    if (!m_energyPublication)
        m_energyPublication = std::make_shared<EnergyPublication>();
    reserve_owner_additions(additions);
    m_energyPublication->adopted_owners.swap(staged);
    return true;
}

void ActiveRegionLedger::commit_owner_adoption() noexcept {
    if (!m_energyPublication)
        return;
    auto& staged = m_energyPublication->adopted_owners;
    while (!staged.empty()) {
        const auto result = m_records.insert(staged.extract(staged.begin()));
        if (m_scheduleScratch && result.inserted)
            m_ownersSinceSchedule.push_back(result.position->first);
    }
}

void ActiveRegionLedger::prepare_foliage_completions(std::span<const RegionKey> owners,
                                                     const WorldClock& clock) {
    if (!m_energyPublication)
        m_energyPublication = std::make_shared<EnergyPublication>();
    auto& prepared = *m_energyPublication;
    prepared.foliage.clear();
    prepared.foliage_new = 0;
    prepared.foliage_tick = 0;
    if (owners.empty())
        return;
    if (clock.tick() >= WorldClock::kTickLimit)
        throw std::invalid_argument("Invalid foliage completion tick");
    std::size_t added = 0;
    for (const auto key : owners) {
        const auto record = m_records.find(key);
        if (record == m_records.end() || record->second.state == RegionState::Frozen)
            throw std::invalid_argument("Foliage completion requires a thawed ledger record");
        added += m_foliageCompletions.contains(key) ? 0u : 1u;
    }
    // Owners are known records, so every count is <= 2^20 before any node is allocated.
    if (!encodable_with_counts(m_energyAges.size(),
                               m_waterDebts.size(),
                               std::nullopt,
                               false,
                               std::nullopt,
                               m_foliageCompletions.size() + added))
        throw std::length_error("Active-region ledger file capacity reached");
    for (const auto key : owners)
        prepared.foliage.emplace(key, clock.tick());
    prepared.foliage_tick = clock.tick();
    for (const auto& staged : prepared.foliage)
        prepared.foliage_new += m_foliageCompletions.contains(staged.first) ? 0u : 1u;
}
void ActiveRegionLedger::commit_foliage_completions() noexcept {
    if (!m_energyPublication)
        return;
    auto& prepared = *m_energyPublication;
    while (!prepared.foliage.empty()) {
        auto node = prepared.foliage.extract(prepared.foliage.begin());
        const auto key = node.key();
        const auto found = m_foliageCompletions.find(key);
        if (found != m_foliageCompletions.end())
            found->second = prepared.foliage_tick;
        else
            m_foliageCompletions.insert(std::move(node));
    }
    prepared.foliage_new = 0;
    // The stamp is the published tick, so the validation ceiling must cover it.
    m_headerTick = (std::max)(m_headerTick, prepared.foliage_tick);
    prepared.foliage_tick = 0;
}

bool ActiveRegionLedger::prepare_energy_work(
    std::span<const std::pair<RegionKey, std::uint64_t>> ages,
    std::span<const RegionWork> work,
    std::optional<std::uint64_t> next_id) {
    const auto candidate_id = next_id.value_or(m_nextPersistentId);
    if (candidate_id < m_nextPersistentId || candidate_id > kPersistentIdLimit) {
        return false;
    }
    if (!m_energyPublication)
        m_energyPublication = std::make_shared<EnergyPublication>();
    auto& prepared = *m_energyPublication;
    prepared.next_id = candidate_id;
    prepared.recycle(prepared.completed);
    prepared.new_ages.clear();
    prepared.ages.clear();
    if (prepared.ages.capacity() < ages.size()) {
        prepared.ages.reserve(ages.size());
        ++prepared.growths;
    }
    std::optional<RegionKey> previous;
    for (const auto& [key, age] : ages) {
        if (!m_records.contains(key) || age >= WorldClock::kTickLimit ||
            (previous && key <= previous.value_or(RegionKey{})))
            return false;
        if (!m_energyAges.contains(key)) {
            prepared.new_ages.emplace(key, age);
            ++prepared.growths;
        }
        prepared.ages.emplace_back(key, age);
        previous = key;
    }
    for (const auto& units : work) {
        if (!m_records.contains(units.key))
            return false;
        const auto total = Sum(Sum(units.region_ticks, units.entity_updates),
                               Sum(units.water_cells, units.page_updates));
        if (total != 0) {
            auto& count = prepared.work(units.key);
            count = Sum(count, total);
        }
    }
    // Callbacks can admit an owner between preparation and final publication.
    std::size_t additions = 0;
    for (const auto& [key, record] : prepared.adopted_owners) {
        (void)record;
        additions += m_records.contains(key) ? 0u : 1u;
    }
    return additions <= kMaxRegions - m_records.size() &&
           encodable_with_counts(m_energyAges.size() + prepared.new_ages.size(),
                                 m_waterDebts.size(),
                                 prepared.completed.size(),
                                 candidate_id != 1,
                                 m_records.size() + additions);
}
void ActiveRegionLedger::commit_energy_work() noexcept {
    auto& prepared = *m_energyPublication;
    for (const auto& [key, age] : prepared.ages) {
        const auto found = m_energyAges.find(key);
        if (found != m_energyAges.end())
            found->second = age;
        else
            m_energyAges.insert(prepared.new_ages.extract(key));
    }
    m_completedWork.swap(prepared.completed);
    m_nextPersistentId = prepared.next_id;
}
std::size_t ActiveRegionLedger::energy_publication_growths() const noexcept {
    return m_energyPublication ? m_energyPublication->growths : 0;
}

std::size_t ActiveRegionLedger::energy_publication_age_visits() const noexcept {
    return m_energyPublication ? m_energyPublication->ages.size() : 0;
}

void ActiveRegionLedger::restore_clock(const WorldClock& clock) {
    if (clock.tick() < m_headerTick)
        throw std::invalid_argument("Cannot restore a region ledger ahead of the world clock");
    // Only the validation ceiling moves. The canonical tick belongs to the
    // scheduler, so an accepted state keeps the hash projection it was saved
    // with and recovery cannot rewrite history.
    m_headerTick = clock.tick();
}
void ActiveRegionLedger::acknowledge_world_clock(const WorldClock& clock) noexcept {
    m_headerTick = std::max(m_headerTick, clock.tick());
}
bool ActiveRegionLedger::allocate_creature_id(RegionKey key,
                                              std::string_view content,
                                              std::uint64_t& id) {
    if (m_nextPersistentId >= kPersistentIdLimit || !can_activate(key))
        return false;
    const bool unbound = m_creatureContent.empty();
    if (!bind_creature_content(content))
        return false;
    const auto count = m_records.size() + (m_records.contains(key) ? 0u : 1u);
    if (!encodable_with_counts(
            m_energyAges.size(), m_waterDebts.size(), std::nullopt, true, count)) {
        if (unbound)
            m_creatureContent.clear();
        return false;
    }
    return allocate_persistent_id(id);
}

bool ActiveRegionLedger::allocate_persistent_id(std::uint64_t& id) {
    if (m_nextPersistentId >= kPersistentIdLimit)
        return false;
    if (!encodable_with_counts(m_energyAges.size(), m_waterDebts.size(), std::nullopt, true))
        throw std::length_error("Active-region ledger file capacity reached");
    id = m_nextPersistentId++;
    return true;
}
bool ActiveRegionLedger::reserve_persistent_ids(std::uint64_t next_id) noexcept {
    if (next_id < m_nextPersistentId || next_id > kPersistentIdLimit)
        return false;
    if (!encodable_with_counts(
            m_energyAges.size(), m_waterDebts.size(), std::nullopt, next_id != 1))
        return false;
    m_nextPersistentId = next_id;
    return true;
}
bool ActiveRegionLedger::energy_age(const RegionKey& key, std::uint64_t& age) const noexcept {
    const auto found = m_energyAges.find(key);
    if (found == m_energyAges.end())
        return false;
    age = found->second;
    return true;
}
bool ActiveRegionLedger::set_energy_age(const RegionKey& key, std::uint64_t age) {
    if (!m_records.contains(key) || age >= WorldClock::kTickLimit)
        return false;
    if (!m_energyAges.contains(key) &&
        !encodable_with_counts(m_energyAges.size() + 1, m_waterDebts.size()))
        return false;
    m_energyAges.insert_or_assign(key, age);
    return true;
}
bool ActiveRegionLedger::set_energy_ages(const EnergyAges& ages) {
    for (const auto& [key, age] : ages)
        if (!m_records.contains(key) || age >= WorldClock::kTickLimit)
            return false;
    if (!encodable_with_counts(ages.size(), m_waterDebts.size()))
        return false;
    auto next = ages;
    m_energyAges.swap(next);
    return true;
}
std::uint32_t ActiveRegionLedger::phase(RegionKey key, std::uint8_t shift) {
    if (shift > 16)
        throw std::invalid_argument("Invalid region cadence shift");
    std::string bytes;
    Append(bytes, static_cast<std::uint32_t>(key.x), 4);
    Append(bytes, static_cast<std::uint32_t>(key.z), 4);
    return static_cast<std::uint32_t>(Hash(bytes)) & ((std::uint32_t{1} << shift) - 1);
}
RegionResumeWindow ActiveRegionLedger::resume_window(RegionKey key,
                                                     std::uint64_t frozen_at,
                                                     const WorldClock& clock,
                                                     std::uint64_t system_cap) {
    if (frozen_at > clock.tick())
        throw std::invalid_argument("Region resume precedes freeze");
    return {key,
            frozen_at,
            clock.tick(),
            std::min({clock.tick() - frozen_at,
                      system_cap,
                      std::uint64_t{clock.calendar().dayLengthTicks}})};
}
ActivationRegions ActiveRegionLedger::activation_regions(const Vec3& anchor) {
    ActivationRegions keys;
    if (!valid_anchor(anchor))
        return keys;
    const auto centre = region_at(anchor);
    // The fixed disc intersects a region's closed XZ square; corner-only
    // AABB candidates outside the circle are excluded. Streaming is unrelated.
    for (int x = centre.x - 2; x <= centre.x + 1; ++x)
        for (int z = centre.z - 2; z <= centre.z + 1; ++z) {
            const RegionKey key{x, z};
            if (!ValidKey(key))
                continue;
            const double dx = std::max({x * 512.0 - anchor.x, 0.0, anchor.x - (x + 1) * 512.0});
            const double dz = std::max({z * 512.0 - anchor.z, 0.0, anchor.z - (z + 1) * 512.0});
            if (dx * dx + dz * dz > 512.0 * 512.0)
                continue;
            keys.push_back(key);
        }
    return keys;
}
void ActiveRegionLedger::visit(const Vec3& anchor,
                               const WorldClock& clock,
                               RegionRejections& rejected) {
    for (const RegionKey key : activation_regions(anchor)) {
        if (!can_activate(key)) {
            ++rejected.capacity;
            continue;
        }
        auto& record = activate(key, clock);
        record.visited = true;
        record.last_proximity = clock.tick();
    }
}
struct ActiveRegionLedger::ScheduleScratch {
    struct Row {
        RegionKey key;
        ActiveRegionRecord* record;
        // Current effective stamp is observational within the index: only the
        // separate ordering stamp and rank participate in comparisons.
        mutable std::uint64_t proximity;
        int rank;
        std::uint64_t order_proximity;
        // Stable map nodes. A cold index resolves each decision once. A successful
        // first activation fills the pointer without rebuilding the priority row.
        mutable bool* pending_activation = nullptr;
    };
    struct PriorityLess {
        std::uint64_t* comparisons;
        bool operator()(const Row& a, const Row& b) const noexcept {
            ++*comparisons;
            // Subtracting both proximities from the same tick preserves this order.
            return std::tuple(a.rank, ~a.order_proximity, a.key) <
                   std::tuple(b.rank, ~b.order_proximity, b.key);
        }
    };
    std::uint64_t priorityComparisons = 0;
    using Rows = std::set<Row, PriorityLess>;
    // Both indexes and new nodes are bounded by kMaxRegions. Priority snapshots
    // keep comparisons independent of record writes and failed preparations.
    Rows rows{PriorityLess{&priorityComparisons}};
    std::map<RegionKey, Rows::iterator> by_key;
    void erase(RegionKey key) {
        const auto entry = by_key.find(key);
        if (entry != by_key.end()) {
            if (entry->second != rows.end()) {
                rows.erase(entry->second);
            }
            by_key.erase(entry);
        }
    }
    // An unchanged visited cohort remains ahead of every unvisited stamp.
    // Its ordering epoch stays fixed while effective proximity advances.
    std::vector<RegionKey> previous_visits;
    std::uint64_t visit_epoch = 0;
    std::vector<RegionKey> visits, evictions;
    std::vector<RegionWork> work;
    std::map<RegionKey, ActiveRegionRecord> added;
    RegionSchedule result;
    std::string trace;
};

std::uint64_t ActiveRegionLedger::priority_comparisons() const noexcept {
    return m_scheduleScratch ? m_scheduleScratch->priorityComparisons : 0;
}

const RegionSchedule* ActiveRegionLedger::last_schedule() const noexcept {
    return m_scheduleScratch ? &m_scheduleScratch->result : nullptr;
}

const RegionSchedule&
ActiveRegionLedger::schedule(const WorldClock& clock,
                             std::optional<std::span<const Vec3>> replicated_anchors,
                             std::span<const RegionWork> work,
                             const DurableDigest& durable_digest,
                             const OwnershipProbe& owned) {
    // The ceiling, not the canonical tick, is the latest world time this ledger
    // knows about. After reconciling an interrupted save the canonical tick is
    // older, and scheduling at an already elapsed tick would re-run it.
    if (clock.tick() <= m_headerTick)
        throw std::invalid_argument("Region schedule requires a new absolute tick");
    if (!m_scheduleScratch)
        m_scheduleScratch = std::make_shared<ScheduleScratch>();
    auto& scratch = *m_scheduleScratch;
    auto& result = scratch.result;
    result.tick = clock.tick();
    result.work = 0;
    result.rejected = {};
    result.due.clear();
    result.prior_ticks.clear();
    result.transitions.clear();
    result.evicted.clear();
    result.activations.clear();
    if (m_collectActivations)
        result.activations.reserve(kActivationBudget);
    // A failed preparation can leave unpublished nodes indexed. Remove their
    // rows before releasing storage; committed record nodes keep stable addresses.
    for (const auto& [key, record] : scratch.added) {
        (void)record;
        scratch.erase(key);
    }
    scratch.added.clear();
    auto& visits = scratch.visits;
    visits.clear();
    scratch.evictions.clear();
    const auto visit_anchor = [&](const Vec3& anchor) {
        if (!valid_anchor(anchor)) {
            ++result.rejected.anchors;
            return;
        }
        for (const auto key : activation_regions(anchor)) {
            if (!m_records.contains(key) && !scratch.added.contains(key)) {
                const auto count = m_records.size() + scratch.added.size();
                if (count == kMaxRegions ||
                    !encodable_with_counts(
                        m_energyAges.size(), m_waterDebts.size(), std::nullopt, false, count + 1)) {
                    ++result.rejected.capacity;
                    continue;
                }
                scratch.added[key].first_active = clock.tick();
            }
            visits.push_back(key);
        }
    };
    if (m_localAnchor && !replicated_anchors)
        visit_anchor(*m_localAnchor);
    const auto all_anchors = replicated_anchors.value_or(std::span<const Vec3>{});
    for (const auto& anchor : all_anchors)
        visit_anchor(anchor);
    std::sort(visits.begin(), visits.end());
    visits.erase(std::unique(visits.begin(), visits.end()), visits.end());
    const bool same_visits = visits == scratch.previous_visits;
    const auto visit_epoch = same_visits ? scratch.visit_epoch : clock.tick();
    // Both visit sets contain at most kMaxRegions unique admitted keys.
    scratch.previous_visits.reserve(visits.size());
    auto& accepted_work = scratch.work;
    accepted_work.clear();
    // Size for every candidate report, so a warm tick that accepts more of the
    // same inputs does not grow the retained storage.
    accepted_work.reserve(work.size() + m_completedWork.size());
    const auto accept_work = [&](const RegionWork& units) {
        // Work is filtered against records present before this call's anchors.
        if (m_records.contains(units.key)) {
            accepted_work.push_back(units);
            const auto total = Sum(Sum(units.region_ticks, units.entity_updates),
                                   Sum(units.water_cells, units.page_updates));
            result.work = Sum(result.work, total);
        } else
            ++result.rejected.work;
    };
    for (const auto& units : work)
        accept_work(units);
    if (m_tick + 1 == clock.tick())
        for (const auto& [key, total] : m_completedWork)
            accept_work(RegionWork{key, total, 0, 0, 0});

    auto& rows = scratch.rows;
    const auto record_count = m_records.size() + scratch.added.size();
    // Publication swaps these buffers; retain both capacities for warm calls.
    scratch.evictions.reserve(record_count);
    result.evicted.reserve(record_count);
    auto cached = scratch.by_key.begin();
    auto existing = m_records.begin();
    auto added = scratch.added.begin();
    auto next_visit = visits.begin();
    std::size_t rollback_capacity = 0;
    while (existing != m_records.end() || added != scratch.added.end()) {
        const auto current = added == scratch.added.end() ||
                                     (existing != m_records.end() && existing->first < added->first)
                                 ? existing++
                                 : added++;
        const auto& key = current->first;
        auto& r = current->second;
        const bool nearby = next_visit != visits.end() && *next_visit == key;
        if (nearby)
            ++next_visit;
        // Forced wakes run Active. The later budget decision can admit at
        // most one additional due owner; frozen residents need no stamp space.
        if (nearby || r.wake_pending ||
            (r.state != RegionState::Frozen &&
             (clock.tick() & ((std::uint64_t{1} << r.cadence_shift) - 1)) == r.cadence_phase)) {
            ++rollback_capacity;
        }
        const auto proximity = nearby ? clock.tick() : r.last_proximity;
        const bool idle =
            clock.tick() >= proximity && clock.tick() - proximity >= kIdleEvictionTicks;
        const bool evict =
            !r.pinned && !r.edited && !r.populated && r.water_cursor == 0 && idle &&
            !m_energyAges.contains(key) && !m_waterDebts.contains(key) &&
            !m_completedWork.contains(key) &&
            // A stamp only guards a pending resume; afterwards it leaves with the record.
            !(r.frozen_at != 0 && m_foliageCompletions.contains(key));
        if (evict)
            scratch.evictions.push_back(key);
        // Walk the key index alongside the existing admission pass: unchanged
        // records need neither tree searches nor priority comparisons.
        if (cached == scratch.by_key.end() || cached->first != key) {
            cached = scratch.by_key.emplace_hint(cached, key, rows.end());
        }
        const auto rank = Rank(r);
        const auto order_proximity = nearby ? visit_epoch : r.last_proximity;
        if (cached->second == rows.end()) {
            const auto history = m_populationHistory.find(key);
            auto* pending = history == m_populationHistory.end() ? nullptr : &history->second;
            cached->second =
                rows.insert({key, &r, proximity, rank, order_proximity, pending}).first;
        } else if (cached->second->rank != rank ||
                   cached->second->order_proximity != order_proximity) {
            auto node = rows.extract(cached->second);
            node.value().rank = rank;
            node.value().order_proximity = order_proximity;
            cached->second = rows.insert(std::move(node)).position;
        }
        // Select in the existing signed-key merge, independently of rank or input
        // order. A weather or energy owner alone is not a game activation.
        if (m_collectActivations && result.activations.size() < kActivationBudget &&
            (nearby || r.visited || r.edited || r.pinned) &&
            (nearby || r.wake_pending || r.state == RegionState::Active)) {
            const auto* pending = cached->second->pending_activation;
            if (!pending || *pending || r.state == RegionState::Frozen)
                result.activations.push_back(key);
        }
        cached->second->proximity = proximity;
        ++cached;
    }
    const bool over = result.work > m_config.work_limit;
    // Select at most one budget transition from the complete tick's totals.
    // Degrade the lowest priority eligible region; recover the highest. Then
    // apply all transitions (including forced wakes) in the forward total order.
    std::optional<RegionKey> selected;
    const auto eligible = [&](const ScheduleScratch::Row& row) {
        const auto& r = *row.record;
        if (row.proximity == clock.tick() || r.wake_pending)
            return false;
        return over ? r.state != RegionState::Frozen && r.over_hold >= m_config.hold_ticks - 1
                    : r.state != RegionState::Active && r.under_hold >= m_config.hold_ticks - 1;
    };
    if (over) {
        for (auto it = rows.rbegin(); it != rows.rend(); ++it)
            if (eligible(*it)) {
                selected = it->key;
                break;
            }
    } else {
        for (const auto& row : rows)
            if (eligible(row)) {
                selected = row.key;
                break;
            }
    }
    std::uint64_t frozen_digest = 0;
    if (over && selected && m_records.at(*selected).state == RegionState::Reduced) {
        if (!durable_digest)
            throw std::invalid_argument("Freezing requires a durable region digest provider");
        frozen_digest = durable_digest(*selected);
    }
    std::erase_if(scratch.evictions, [&](const RegionKey& key) { return !owned || owned(key); });
    // Complete every throwing operation before publishing any record changes.
    result.due.reserve(rows.size());
    result.prior_ticks.reserve(std::min(rows.size(), rollback_capacity + (selected ? 1u : 0u)));
    result.transitions.reserve(rows.size());
    result.digest.resize(16);
    auto& trace = scratch.trace;
    trace.clear();
    // At most 20 trace bytes per record, plus the fixed header and rejection counters.
    static_assert(kMaxRegions <= (std::numeric_limits<std::size_t>::max() - 55) / 20);
    trace.reserve(55 + 20 * rows.size());
    if (m_energyPublication)
        m_energyPublication->recycle(m_completedWork);
    else
        m_completedWork.clear();
    m_records.merge(scratch.added);
    for (const auto& row : rows) {
        auto& r = *row.record;
        r.pressure = 0;
        if (row.proximity == clock.tick()) {
            r.visited = true;
            r.last_proximity = clock.tick();
        }
    }
    for (const auto& units : accepted_work) {
        auto& r = m_records.at(units.key);
        r.pressure = Sum(r.pressure,
                         Sum(Sum(units.region_ticks, units.entity_updates),
                             Sum(units.water_cells, units.page_updates)));
    }
    for (const auto& row : rows) {
        auto& r = *row.record;
        const bool nearby = r.visited && r.last_proximity == clock.tick();
        if (nearby || r.wake_pending) {
            r.over_hold = r.under_hold = 0;
        } else if (over) {
            r.over_hold = std::min(r.over_hold, m_config.hold_ticks - 1) + 1;
            r.under_hold = 0;
        } else {
            r.under_hold = std::min(r.under_hold, m_config.hold_ticks - 1) + 1;
            r.over_hold = 0;
        }
    }
    for (const auto& row : rows) {
        const auto key = row.key;
        auto& r = *row.record;
        const auto previous = r.state;
        if ((r.visited && r.last_proximity == clock.tick()) || r.wake_pending) {
            r.state = RegionState::Active;
        } else if (selected == key) {
            if (over) {
                if (r.state == RegionState::Reduced && !inspect_frozen_history(r))
                    ++m_frozenHistoryCount;
                r.state =
                    r.state == RegionState::Active ? RegionState::Reduced : RegionState::Frozen;
            } else
                r.state =
                    r.state == RegionState::Frozen ? RegionState::Reduced : RegionState::Active;
        }
        if (previous != r.state) {
            if (r.state == RegionState::Frozen) {
                r.frozen_digest = frozen_digest;
                m_legacyFrozenDigests.erase(key);
                // An unpublished resume still owns its original history. A new
                // freeze must not discard it before foliage commits its stamp.
                if (r.frozen_at == 0 || r.last_ticked >= r.frozen_at) {
                    r.frozen_at = clock.tick();
                }
            }
            r.over_hold = r.under_hold = 0;
            r.cadence_shift = r.state == RegionState::Active ? 0 : m_config.reduced_shift;
            r.cadence_phase = phase(key, r.cadence_shift);
            result.transitions.push_back({key, previous, r.state});
        }
        // A direct thaw can fall beyond the delivery budget. Preserve it across saves.
        if (previous == RegionState::Frozen && r.state == RegionState::Active &&
            row.pending_activation)
            *row.pending_activation = true;
        r.wake_pending = false;
        r.last_decision = clock.tick();
        if (r.state != RegionState::Frozen &&
            (clock.tick() & ((std::uint64_t{1} << r.cadence_shift) - 1)) == r.cadence_phase) {
            result.prior_ticks.push_back(r.last_ticked);
            r.last_ticked = clock.tick();
            result.due.push_back(key);
        }
    }
    m_tick = clock.tick();
    m_headerTick = std::max(m_headerTick, clock.tick());
    trace = "region_schedule:v1:";
    Append(trace, result.tick, 8);
    Append(trace, result.work, 8);
    Append(trace, rows.size(), 4);
    for (const auto& row : rows) {
        const auto key = row.key;
        const auto& r = *row.record;
        Append(trace, static_cast<std::uint32_t>(key.x), 4);
        Append(trace, static_cast<std::uint32_t>(key.z), 4);
        Append(trace, static_cast<std::uint8_t>(r.state), 1);
        Append(trace, r.last_ticked == clock.tick(), 1);
    }
    Append(trace, result.transitions.size(), 4);
    for (const auto& transition : result.transitions) {
        Append(trace, static_cast<std::uint32_t>(transition.key.x), 4);
        Append(trace, static_cast<std::uint32_t>(transition.key.z), 4);
        Append(trace, static_cast<std::uint8_t>(transition.from), 1);
        Append(trace, static_cast<std::uint8_t>(transition.to), 1);
    }
    if (result.rejected.any()) {
        Append(trace, result.rejected.anchors, 4);
        Append(trace, result.rejected.work, 4);
        Append(trace, result.rejected.capacity, 4);
    }
    const auto digest = Hash(trace);
    constexpr std::string_view digits = "0123456789abcdef";
    for (unsigned digit = 0; digit < 16; ++digit)
        result.digest[digit] = digits[(digest >> (4 * (15 - digit))) & 15];
    // Retention runs after the digest so the trace describes the pre-eviction state.
    for (const auto& key : scratch.evictions) {
        m_legacyFrozenDigests.erase(key);
        m_foliageCompletions.erase(key);
        const auto record = m_records.find(key);
        if (inspect_frozen_history(record->second))
            --m_frozenHistoryCount;
        if (const auto prior = m_populationHistory.find(key); prior != m_populationHistory.end())
            prior->second = true;
        scratch.erase(key);
        m_records.erase(record);
    }
    // Compact the parallel rollback stamps together with the surviving due
    // keys. This replaces the existing retention pass without another scan.
    std::size_t retained = 0;
    for (std::size_t index = 0; index < result.due.size(); ++index) {
        if (m_records.contains(result.due[index])) {
            result.due[retained] = result.due[index];
            result.prior_ticks[retained] = result.prior_ticks[index];
            ++retained;
        }
    }
    result.due.resize(retained);
    result.prior_ticks.resize(retained);
    std::erase_if(result.activations, [this](RegionKey key) {
        const auto owner = m_records.find(key);
        return owner == m_records.end() || owner->second.state != RegionState::Active;
    });
    result.evicted.swap(scratch.evictions);
    result.ledger_records = m_records.size();
    m_ownersSinceSchedule.clear();
    if (!same_visits) {
        scratch.previous_visits.assign(visits.begin(), visits.end());
        scratch.visit_epoch = visit_epoch;
    }
    return result;
}

void ActiveRegionLedger::publish_completed_work(std::span<const RegionWork> work) {
    std::map<RegionKey, std::uint64_t> completed;
    for (const auto& units : work) {
        if (!m_records.contains(units.key))
            throw std::invalid_argument("Completed work requires an owned ledger record");
        const auto total = Sum(Sum(units.region_ticks, units.entity_updates),
                               Sum(units.water_cells, units.page_updates));
        if (total != 0)
            completed[units.key] = Sum(completed[units.key], total);
    }
    if (!encodable_with_counts(m_energyAges.size(), m_waterDebts.size(), completed.size()))
        throw std::length_error("Active-region ledger file capacity reached");
    m_completedWork = std::move(completed);
}

std::string ActiveRegionLedger::payload(bool observational) const {
    std::string bytes;
    Append(bytes, m_tick, 8);
    if (observational)
        Append(bytes, m_headerTick, 8);
    Append(bytes, m_config.work_limit, 8);
    Append(bytes, m_config.hold_ticks, 4);
    Append(bytes, m_config.reduced_shift, 1);
    Append(bytes, m_localAnchor.has_value(), 1);
    Append(bytes, 0, 2);
    const auto anchor = m_localAnchor.value_or(Vec3{});
    for (int axis = 0; axis < 3; ++axis)
        Append(bytes, std::bit_cast<std::uint32_t>(anchor[axis]), 4);
    Append(bytes, m_records.size(), 4);
    for (const auto& [key, r] : m_records) {
        Append(bytes, static_cast<std::uint32_t>(key.x), 4);
        Append(bytes, static_cast<std::uint32_t>(key.z), 4);
        const auto flags = static_cast<std::uint8_t>(r.visited) |
                           (static_cast<std::uint8_t>(r.edited) << 1) |
                           (static_cast<std::uint8_t>(r.pinned) << 2) |
                           (static_cast<std::uint8_t>(r.populated) << 3);
        Append(bytes, static_cast<std::uint64_t>(flags), 1);
        Append(bytes, static_cast<std::uint8_t>(r.state), 1);
        Append(bytes, r.cadence_shift, 1);
        Append(bytes, r.wake_pending, 1);
        Append(bytes, r.cadence_phase, 4);
        for (const auto stamp :
             {r.first_active, r.last_proximity, r.last_edit, r.last_ticked, r.frozen_at})
            Append(bytes, stamp, 8);
        if (observational)
            Append(bytes, r.last_save, 8);
        Append(bytes, r.last_decision, 8);
        Append(bytes, r.pressure, 8);
        Append(bytes, r.over_hold, 4);
        Append(bytes, r.under_hold, 4);
        Append(bytes, r.water_cursor, 8);
        Append(bytes, r.frozen_digest, 8);
    }
    return bytes;
}
void ActiveRegionLedger::commit_activation(RegionKey key,
                                           std::uint64_t next_id,
                                           const std::function<void()>& enqueue) {
    if (m_creatureContent.empty() || m_records.at(key).state != RegionState::Active)
        throw std::invalid_argument("Unbound or inactive population owner");
    const auto [it, first] = m_populationHistory.try_emplace(key, false);
    const auto before = m_nextPersistentId;
    try {
        if (!first && (!it->second || next_id != before))
            throw std::invalid_argument("Duplicate population decision");
        if (m_populationHistory.size() > kMaxRegions || !reserve_persistent_ids(next_id))
            throw std::length_error("Regional population exceeds ledger capacity");
        enqueue();
        it->second = false;
        if (m_scheduleScratch) {
            const auto row = m_scheduleScratch->by_key.find(key);
            if (row != m_scheduleScratch->by_key.end() &&
                row->second != m_scheduleScratch->rows.end())
                row->second->pending_activation = &it->second;
        }
    } catch (...) {
        m_nextPersistentId = before;
        if (first)
            m_populationHistory.erase(it);
        throw;
    }
}

void ActiveRegionLedger::append_population(std::string& bytes) const {
    Append(bytes, m_populationHistory.size(), 4);
    for (const auto& [key, pending] : m_populationHistory) {
        Append(bytes, static_cast<std::uint32_t>(key.x), 4);
        Append(bytes, static_cast<std::uint32_t>(key.z), 4);
        Append(bytes, pending, 1);
    }
}

bool ActiveRegionLedger::bind_creature_content(std::string_view content) {
    if (!m_creatureContent.empty())
        return content == m_creatureContent;
    if (content.size() != kCreatureContentBytes ||
        content.find_first_not_of("0123456789abcdef") != std::string_view::npos)
        return false;
    m_creatureContent = content;
    if (encodable_with_counts(m_energyAges.size(), m_waterDebts.size()))
        return true;
    m_creatureContent.clear();
    return false;
}

void ActiveRegionLedger::adopt_frozen_projection(const DurableDigest& digest) {
    if (m_legacyFrozenDigests.empty())
        return;
    auto candidate = *this;
    for (const auto key : m_legacyFrozenDigests)
        candidate.m_records.at(key).frozen_digest = digest(key);
    candidate.m_legacyFrozenDigests.clear();
    // The declaration must still fit within the existing ledger envelope.
    (void)candidate.encode();
    *this = std::move(candidate);
}

std::string ActiveRegionLedger::canonical_bytes() const {
    if (m_records.empty() && m_nextPersistentId == 1 && m_creatureContent.empty())
        return {};
    std::string bytes = "active_regions:v1:" + payload(false);
    if (!m_creatureContent.empty())
        bytes += "|distant-v1:" + m_creatureContent;
    if (!m_populationHistory.empty()) {
        bytes += "|population:v1:";
        append_population(bytes);
    }
    if (m_nextPersistentId != 1)
        bytes += "|next_id:" + std::to_string(m_nextPersistentId);
    if (!m_completedWork.empty()) {
        bytes += "|completed_work:";
        Append(bytes, m_completedWork.size(), 4);
        for (const auto& [key, total] : m_completedWork) {
            Append(bytes, static_cast<std::uint32_t>(key.x), 4);
            Append(bytes, static_cast<std::uint32_t>(key.z), 4);
            Append(bytes, total, 8);
        }
    }

    if (!m_energyAges.empty()) {
        bytes += "|energy_age:";
        Append(bytes, m_energyAges.size(), 4);
        for (const auto& [key, age] : m_energyAges) {
            Append(bytes, static_cast<std::uint32_t>(key.x), 4);
            Append(bytes, static_cast<std::uint32_t>(key.z), 4);
            Append(bytes, age, 8);
        }
    }
    if (!m_waterDebts.empty()) {
        bytes += "|water_debt:";
        Append(bytes, m_waterDebts.size(), 4);
        for (const auto& [key, debt] : m_waterDebts) {
            Append(bytes, static_cast<std::uint32_t>(key.x), 4);
            Append(bytes, static_cast<std::uint32_t>(key.z), 4);
            Append(bytes, debt, 8);
        }
    }
    if (!m_foliageCompletions.empty()) {
        bytes += "|foliage_completion:";
        Append(bytes, m_foliageCompletions.size(), 4);
        for (const auto& [key, stamp] : m_foliageCompletions) {
            Append(bytes, static_cast<std::uint32_t>(key.x), 4);
            Append(bytes, static_cast<std::uint32_t>(key.z), 4);
            Append(bytes, stamp, 8);
        }
    }
    return bytes;
}
bool ActiveRegionLedger::any_frozen_history() const {
    return m_frozenHistoryCount != 0;
}
bool ActiveRegionLedger::inspect_frozen_history(const ActiveRegionRecord& record) noexcept {
    ++m_capacityRecordVisits;
    return record.state == RegionState::Frozen || record.frozen_at != 0 ||
           record.frozen_digest != 0;
}
bool ActiveRegionLedger::encodable_with_counts(std::size_t owners,
                                               std::size_t debts,
                                               std::optional<std::size_t> completed_owners,
                                               bool allocator_advanced,
                                               std::optional<std::size_t> record_count,
                                               std::optional<std::size_t> foliage_owners) const {
    // Owner/record counts are bounded by 2^20, so the full sum fits 32-bit size_t.
    // Cached history keeps even the exact near-capacity fallback O(1).
    const std::size_t completed_count = completed_owners.value_or(completed_work().size());
    // Prepared stamps count until they publish, so every other register's admission sees them.
    const auto foliage_count =
        foliage_owners.value_or(m_foliageCompletions.size() +
                                (m_energyPublication ? m_energyPublication->foliage_new : 0u));
    const auto records = record_count.value_or(m_records.size());
    if (records > kMaxRegions || owners > records || debts > records || completed_count > records ||
        foliage_count > records)
        return false;
    // All counts are now <= 2^20; the combined envelope fits 32-bit size_t.
    const std::size_t foliage = foliage_count == 0 ? 0u : 10u + 16u * foliage_count;
    const std::size_t completed = completed_count == 0 ? 0u : 10u + 16u * completed_count;
    const std::size_t allocator = (allocator_advanced || m_nextPersistentId != 1) ? 14u : 0u;
    const std::size_t base = kHeaderBytes + records * kRecordBytes + 8;
    const std::size_t extension_payload =
        completed + foliage + allocator + creature_extension_bytes() +
        (owners == 0 ? 0u : 10u + 16u * owners) + (debts == 0 ? 0u : 10u + 16u * debts);
    if (base + 4u + 7u + extension_payload <= kMaxFileBytes)
        return true;
    const bool declare_projection = any_frozen_history() && m_legacyFrozenDigests.empty();
    const bool extension = declare_projection || extension_payload != 0;
    return base + (extension ? 4u : 0u) + (declare_projection ? 7u : 0u) + extension_payload <=
           kMaxFileBytes;
}
std::string ActiveRegionLedger::encode() const {
    constexpr std::uint8_t kDigestProjection = 2;
    // Encoded bytes come from the records themselves, never from the derived capacity cache.
    // The payload below is already linear in the record count.
    bool frozen_history = false;
    for (const auto& [key, r] : m_records) {
        (void)key;
        if (r.state == RegionState::Frozen || r.frozen_at != 0 || r.frozen_digest != 0) {
            frozen_history = true;
            break;
        }
    }
    const bool declare_projection = frozen_history && m_legacyFrozenDigests.empty();
    const bool allocator_advanced = m_nextPersistentId != 1;
    const bool extended_contract = allocator_advanced || !m_energyAges.empty() ||
                                   !m_waterDebts.empty() || !m_completedWork.empty() ||
                                   !m_foliageCompletions.empty();
    const bool extension = declare_projection || extended_contract || !m_creatureContent.empty();
    if (!encodable_with_counts(m_energyAges.size(), m_waterDebts.size()))
        throw std::length_error("Active-region ledger file capacity reached");
    std::string bytes = "ARL1";
    Append(bytes,
           !m_creatureContent.empty() ? kCreatureContentVersion
           : extended_contract        ? 3
           : declare_projection       ? 2
                                      : 1,
           2);
    Append(bytes, 0, 2);
    bytes += payload(true);
    if (extension) {
        // Extension block: u32 length, then ascending TLVs (u16 type, u32 length, value).
        std::string tlvs;
        if (allocator_advanced) {
            Append(tlvs, 1, 2);
            Append(tlvs, 8, 4);
            Append(tlvs, m_nextPersistentId, 8);
        }
        if (declare_projection) {
            Append(tlvs, 2, 2);
            Append(tlvs, 1, 4);
            Append(tlvs, kDigestProjection, 1);
        }
        if (!m_creatureContent.empty()) {
            Append(tlvs, 3, 2);
            Append(tlvs, kCreatureContentBytes, 4);
            tlvs += m_creatureContent;
        }
        if (!m_energyAges.empty()) {
            Append(tlvs, 4, 2);
            Append(tlvs, 4 + 16 * m_energyAges.size(), 4);
            Append(tlvs, m_energyAges.size(), 4);
            for (const auto& [key, age] : m_energyAges) {
                Append(tlvs, static_cast<std::uint32_t>(key.x), 4);
                Append(tlvs, static_cast<std::uint32_t>(key.z), 4);
                Append(tlvs, age, 8);
            }
        }
        if (!m_waterDebts.empty()) {
            Append(tlvs, 5, 2);
            Append(tlvs, 4 + 16 * m_waterDebts.size(), 4);
            Append(tlvs, m_waterDebts.size(), 4);
            for (const auto& [key, debt] : m_waterDebts) {
                Append(tlvs, static_cast<std::uint32_t>(key.x), 4);
                Append(tlvs, static_cast<std::uint32_t>(key.z), 4);
                Append(tlvs, debt, 8);
            }
        }
        if (!m_completedWork.empty()) {
            Append(tlvs, 6, 2);
            Append(tlvs, 4 + 16 * m_completedWork.size(), 4);
            Append(tlvs, m_completedWork.size(), 4);
            for (const auto& [key, total] : m_completedWork) {
                Append(tlvs, static_cast<std::uint32_t>(key.x), 4);
                Append(tlvs, static_cast<std::uint32_t>(key.z), 4);
                Append(tlvs, total, 8);
            }
        }
        if (!m_foliageCompletions.empty()) {
            Append(tlvs, 7, 2);
            Append(tlvs, 4 + 16 * m_foliageCompletions.size(), 4);
            Append(tlvs, m_foliageCompletions.size(), 4);
            for (const auto& [key, stamp] : m_foliageCompletions) {
                Append(tlvs, static_cast<std::uint32_t>(key.x), 4);
                Append(tlvs, static_cast<std::uint32_t>(key.z), 4);
                Append(tlvs, stamp, 8);
            }
        }
        if (!m_populationHistory.empty()) {
            Append(tlvs, 8, 2);
            Append(tlvs, 4 + 9 * m_populationHistory.size(), 4);
            append_population(tlvs);
        }
        Append(bytes, tlvs.size(), 4);
        bytes += tlvs;
    }
    Append(bytes, Hash(bytes), 8);
    return bytes;
}
bool ActiveRegionLedger::decode(std::string_view bytes,
                                ActiveRegionLedger& out,
                                std::string& error) {
    error = kCorruptMessage;
    if (bytes.size() < 6 || bytes.substr(0, 4) != "ARL1")
        return false;
    Reader version_reader(bytes.substr(4));
    const auto version = version_reader.read(2);
    if (version > kCreatureContentVersion) {
        error = kFutureMessage;
        return false;
    }
    // Versions 2 through 4 share the extension layout and the original file cap.
    const std::size_t extension_prefix = version >= 2 ? 4 : 0;
    if (version == 0 || bytes.size() < kHeaderBytes + extension_prefix + 8 ||
        bytes.size() > kMaxFileBytes)
        return false;
    try {
        Reader checksum(bytes.substr(bytes.size() - 8));
        if (checksum.read(8) != Hash(bytes.substr(0, bytes.size() - 8)))
            return false;
        Reader in(bytes.substr(6));
        if (in.read(2) != 0)
            return false;
        ActiveRegionLedger result;
        result.m_tick = in.read(8);
        result.m_headerTick = in.read(8);
        result.m_config.work_limit = in.read(8);
        result.m_config.hold_ticks = static_cast<std::uint32_t>(in.read(4));
        result.m_config.reduced_shift = static_cast<std::uint8_t>(in.read(1));
        const auto has_anchor = in.read(1);
        if (in.read(2) != 0 || has_anchor > 1 || !ValidConfig(result.m_config) ||
            result.m_tick >= WorldClock::kTickLimit ||
            result.m_headerTick >= WorldClock::kTickLimit || result.m_headerTick < result.m_tick)
            return false;
        Vec3 anchor{};
        for (int axis = 0; axis < 3; ++axis)
            anchor[axis] = std::bit_cast<float>(static_cast<std::uint32_t>(in.read(4)));
        if (!valid_anchor(anchor) || (!has_anchor && anchor != Vec3{}))
            return false;
        if (has_anchor)
            result.set_local_anchor(anchor);
        const auto count = in.read(4);
        if (count > kMaxRegions)
            return false;
        // Records end here; versions 2 and 3 append an extension length (checked below).
        const std::uint64_t records_end = kHeaderBytes + count * kRecordBytes;
        if (bytes.size() < records_end + extension_prefix + 8 ||
            (version == 1 && bytes.size() != records_end + 8))
            return false;
        RegionKey previous{};
        for (std::uint64_t i = 0; i < count; ++i) {
            RegionKey key;
            key.x = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(in.read(4)));
            key.z = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(in.read(4)));
            const auto flags = in.read(1), state = in.read(1), shift = in.read(1),
                       wake = in.read(1);
            if (!ValidKey(key) || (i > 0 && key <= previous) || flags > 15 || state > 2 ||
                shift > 16 || wake > 1)
                return false;
            previous = key;
            ActiveRegionRecord r;
            r.visited = (flags & 1) != 0;
            r.edited = (flags & 2) != 0;
            r.pinned = (flags & 4) != 0;
            r.populated = (flags & 8) != 0;
            r.state = static_cast<RegionState>(state);
            r.cadence_shift = static_cast<std::uint8_t>(shift);
            r.wake_pending = wake != 0;
            r.cadence_phase = static_cast<std::uint32_t>(in.read(4));
            r.first_active = in.read(8);
            r.last_proximity = in.read(8);
            r.last_edit = in.read(8);
            r.last_ticked = in.read(8);
            r.frozen_at = in.read(8);
            r.last_save = in.read(8);
            r.last_decision = in.read(8);
            r.pressure = in.read(8);
            r.over_hold = static_cast<std::uint32_t>(in.read(4));
            r.under_hold = static_cast<std::uint32_t>(in.read(4));
            r.water_cursor = in.read(8);
            r.frozen_digest = in.read(8);
            for (const auto tick : {r.first_active,
                                    r.last_proximity,
                                    r.last_edit,
                                    r.last_ticked,
                                    r.frozen_at,
                                    r.last_save,
                                    r.last_decision})
                if (tick > result.m_headerTick)
                    return false;
            if (r.over_hold > result.m_config.hold_ticks ||
                r.under_hold > result.m_config.hold_ticks || (r.over_hold && r.under_hold) ||
                r.cadence_shift !=
                    (r.state == RegionState::Active ? 0 : result.m_config.reduced_shift) ||
                r.cadence_phase != phase(key, r.cadence_shift) ||
                (r.state == RegionState::Frozen && r.last_ticked >= r.frozen_at))
                return false;
            result.m_records.emplace(key, r);
            if (result.inspect_frozen_history(r))
                ++result.m_frozenHistoryCount;
        }
        bool declared_projection = false;
        if (version >= 2) {
            const auto extension_length = in.read(4);
            const auto extension_begin = records_end + 4;
            if (extension_length == 0 || bytes.size() != extension_begin + extension_length + 8)
                return false;
            const std::string_view extension = bytes.substr(extension_begin, extension_length);
            // Each TLV is u16 type, u32 length, value. The TLVs must exactly fill the block.
            std::size_t at = 0;
            bool have_previous = false;
            std::uint64_t previous_type = 0;
            while (at < extension.size()) {
                if (extension.size() - at < 6)
                    return false;
                Reader tlv(extension.substr(at, 6));
                const auto type = tlv.read(2);
                const auto length = tlv.read(4);
                at += 6;
                if (length > extension.size() - at)
                    return false;
                const auto value = extension.substr(at, length);
                at += length;
                // Strictly ascending types refuse duplicates; unsupported types refuse.
                // Foliage completion stamps (type 7) arrived with version 3, so a
                // version 4 creature ledger may carry them too.
                if ((have_previous && type <= previous_type) ||
                    ((type < 1 || type > 6) && !(type == 7 && version >= 3) &&
                     !(type == 8 && version == kCreatureContentVersion)))
                    return false;
                have_previous = true;
                previous_type = type;
                if (type == 1) {
                    // Persistent id allocator: the next id, in [2, 2^63].
                    if (length != 8)
                        return false;
                    Reader next_id(value);
                    const auto next = next_id.read(8);
                    if (next < 2 || next > kPersistentIdLimit)
                        return false;
                    result.m_nextPersistentId = next;
                    continue;
                }
                if (type == 3) {
                    if (version != kCreatureContentVersion || !result.bind_creature_content(value))
                        return false;
                    continue;
                }
                if (type == 8) {
                    if (length < 4 || result.m_creatureContent.empty())
                        return false;
                    Reader history(value);
                    const auto decisions = history.read(4);
                    if (!decisions || decisions > kMaxRegions || length != 4 + 9 * decisions)
                        return false;
                    for (std::uint64_t entry = 0; entry < decisions; ++entry) {
                        const auto coordinate = [&history] {
                            return std::bit_cast<std::int32_t>(
                                static_cast<std::uint32_t>(history.read(4)));
                        };
                        const RegionKey key{coordinate(), coordinate()};
                        const auto pending = history.read(1);
                        auto& rows = result.m_populationHistory;
                        if (!ValidKey(key) || pending > 1 ||
                            (!rows.empty() && key <= rows.rbegin()->first))
                            return false;
                        rows.emplace_hint(rows.end(), key, pending != 0);
                    }
                    continue;
                }
                if (type == 7) {
                    if (!ReadFoliageCompletions(value,
                                                result.m_records,
                                                result.m_headerTick,
                                                result.m_foliageCompletions))
                        return false;
                    continue;
                }
                if (type == 6) {
                    if (length < 4)
                        return false;
                    Reader completed(value);
                    const auto completed_count = completed.read(4);
                    if (completed_count == 0 || completed_count > result.m_records.size() ||
                        length != 4 + 16 * completed_count)
                        return false;
                    std::optional<RegionKey> prior;
                    for (std::uint64_t entry = 0; entry < completed_count; ++entry) {
                        const RegionKey key{std::bit_cast<std::int32_t>(
                                                static_cast<std::uint32_t>(completed.read(4))),
                                            std::bit_cast<std::int32_t>(
                                                static_cast<std::uint32_t>(completed.read(4)))};
                        const auto total = completed.read(8);
                        if (!result.m_records.contains(key) || (prior && key <= *prior) ||
                            total == 0)
                            return false;
                        result.m_completedWork.emplace(key, total);
                        prior = key;
                    }
                    continue;
                }
                if (type == 5) {
                    if (length < 4)
                        return false;
                    Reader debts(value);
                    const auto owners = debts.read(4);
                    if (owners == 0 || owners > result.m_records.size() ||
                        length != 4 + 16 * owners)
                        return false;
                    std::optional<RegionKey> prior;
                    for (std::uint64_t entry = 0; entry < owners; ++entry) {
                        const RegionKey key{
                            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(debts.read(4))),
                            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(debts.read(4)))};
                        const auto debt = debts.read(8);
                        if (!result.m_records.contains(key) || (prior && key <= *prior) ||
                            debt == 0 || debt > kMaxWaterDebt)
                            return false;
                        result.m_waterDebts.emplace(key, debt);
                        prior = key;
                    }
                    continue;
                }
                if (type == 4) {
                    if (length < 4)
                        return false;
                    Reader ages(value);
                    const auto owners = ages.read(4);
                    if (owners == 0 || owners > result.m_records.size() ||
                        length != 4 + 16 * owners)
                        return false;
                    std::optional<RegionKey> prior;
                    for (std::uint64_t entry = 0; entry < owners; ++entry) {
                        const RegionKey key{
                            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(ages.read(4))),
                            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(ages.read(4)))};
                        const auto age = ages.read(8);
                        if (!result.m_records.contains(key) || (prior && key <= *prior) ||
                            age >= WorldClock::kTickLimit)
                            return false;
                        result.m_energyAges.emplace(key, age);
                        prior = key;
                    }
                    continue;
                }
                if (length != 1)
                    return false;
                const auto projection = static_cast<unsigned char>(value[0]);
                if (projection > 2) {
                    error = kProjectionMessage;
                    return false;
                }
                if (projection < 2)
                    return false;
                declared_projection = true;
            }
        }
        if (!declared_projection) {
            for (const auto& [key, record] : result.m_records)
                if (record.state == RegionState::Frozen || record.frozen_at != 0 ||
                    record.frozen_digest != 0)
                    result.m_legacyFrozenDigests.insert(key);
        }
        // An envelope without a projection TLV preserves historical digests verbatim, even
        // when allocator or consumer registers require version 3. Do not
        // label them projection 2 until cold adoption or a later freeze has rebuilt them.
        // Also refuses alternate encodings (negative zero, reserved bytes).
        auto canonical = result.encode();
        if (version == 2 && canonical[4] == 3) {
            // Historical extended-v2 saves keep the same strict canonical validation.
            // Only their version and checksum differ from new v3 output; this buffer
            // remains bounded by kMaxFileBytes, as checked by encode().
            canonical[4] = 2;
            canonical.resize(canonical.size() - 8);
            Append(canonical, Hash(canonical), 8);
        }
        if (canonical != bytes)
            return false;
        // A ledger without the completion register has no completion evidence. Its matching
        // last_edit/last_ticked stamps can only come from ordinary edits (no earlier writer
        // materialized a window), so they are never read as a completed window.
        out = std::move(result);
        error.clear();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}
} // namespace Luminumbra::world
