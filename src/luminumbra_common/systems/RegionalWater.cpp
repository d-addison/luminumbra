#include "RegionalWater.h"

#include "../components/CoreComponents.h"
#include "../core/WaterSeedInputs.h"
#include "../persistence/WorldSaveService.h"
#include "../world/Chunk.h"
#include "SHIELD_WorldSystem.h"
#include "WeatherSystem.h"

#include <algorithm>
#include <atomic>
#include <cfenv>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Luminumbra::Systems::RegionalWater {
Columns SelectColumns(std::span<const Vec3> anchors,
                      std::span<const Vec3> sources,
                      const world::ActiveRegionLedger& ledger,
                      std::span<const ChunkID> crest_columns) {
    if (anchors.size() > kMaxSimulationAnchors || sources.size() > kMaxSimulationSources) {
        throw std::invalid_argument("Regional water simulation input cap exceeded");
    }
    Columns columns;
    const auto append = [&](int x, int z) {
        if (x < Chunk::kPackedMinXz || x > Chunk::kPackedMaxXz || z < Chunk::kPackedMinXz ||
            z > Chunk::kPackedMaxXz) {
            return false;
        }
        const auto owner = world::ActiveRegionLedger::region_at(
            {static_cast<float>(x * CHUNK_SIZE_X), 0.0f, static_cast<float>(z * CHUNK_SIZE_Z)});
        const auto found = ledger.records().find(owner);
        if (found != ledger.records().end() && found->second.state != world::RegionState::Frozen) {
            columns.ids[columns.size++] = Chunk::calculate_id({x, 0, z});
            return true;
        }
        return false;
    };
    for (const auto& anchor : anchors) {
        ++columns.inputs_visited;
        if (!world::ActiveRegionLedger::valid_anchor(anchor)) {
            continue;
        }
        const auto centre = SHIELD_WorldSystem::world_to_chunk_coords({anchor.x, 0.0f, anchor.z});
        for (int dz = -kSimulationRingRadius; dz <= kSimulationRingRadius; ++dz) {
            for (int dx = -kSimulationRingRadius; dx <= kSimulationRingRadius; ++dx) {
                append(centre.x + dx, centre.z + dz);
            }
        }
    }
    for (const auto& source : sources) {
        ++columns.inputs_visited;
        if (!world::ActiveRegionLedger::valid_anchor(source)) {
            throw std::invalid_argument("Invalid regional water source position");
        }
        const auto coords = SHIELD_WorldSystem::world_to_chunk_coords({source.x, 0.0f, source.z});
        append(coords.x, coords.z);
    }
    const auto crest_cap = kMaxSimulationSources - sources.size();
    std::size_t admitted_crests = 0;
    for (const auto id : crest_columns) {
        if (admitted_crests == crest_cap) {
            break;
        }
        const auto coords = Chunk::decode_id(id);
        if (coords.y != 0) {
            continue;
        }
        // append validates packed coordinates and the ledger before spending a slot.
        if (append(coords.x, coords.z)) {
            ++admitted_crests;
        }
    }
    const auto end = columns.ids.begin() + static_cast<std::ptrdiff_t>(columns.size);
    std::sort(columns.ids.begin(), end);
    columns.size =
        static_cast<std::size_t>(std::unique(columns.ids.begin(), end) - columns.ids.begin());
    return columns;
}

namespace {
using world::ActiveRegionLedger;
using world::RegionKey;
using world::RegionState;

[[noreturn]] void Refuse() {
    throw std::invalid_argument("Regional water planning input refused");
}

world::RegionSchedule FilterSchedule(const Columns& columns,
                                     const world::RegionSchedule& schedule) {
    // Each selected column has one owner: at most kMaxSimulationColumns owners,
    // independent of ledger size. Only this bounded set is allocated or passed to planning.
    std::map<RegionKey, bool> owners;
    for (std::size_t i = 0; i < columns.size; ++i) {
        const auto coords = Chunk::decode_id(columns.ids[i]);
        const auto owner =
            ActiveRegionLedger::region_at({static_cast<float>(coords.x * CHUNK_SIZE_X),
                                           0.0f,
                                           static_cast<float>(coords.z * CHUNK_SIZE_Z)});
        owners.emplace(owner, false);
    }
    // Due keys are in scheduler priority order, not owner order. Inspect the
    // supplied schedule (<= kMaxRegions), without copying it or scanning records.
    for (const auto owner : schedule.due) {
        const auto found = owners.find(owner);
        if (found != owners.end()) {
            if (found->second) {
                Refuse();
            }
            found->second = true;
        }
    }
    world::RegionSchedule filtered;
    filtered.tick = schedule.tick;
    filtered.due.reserve(owners.size());
    for (const auto& [owner, due] : owners) {
        if (due) {
            filtered.due.push_back(owner);
        }
    }
    return filtered;
}

bool LegalResolution(int resolution) {
    return resolution == 4 || resolution == 8 || resolution == 16 || resolution == 32;
}

struct Entry {
    Resident resident{};
    IVec3 coords{};
    RegionKey owner{};
    const world::ActiveRegionRecord* record = nullptr;
    bool admitted = false, preparation = false, source = false, candidate = false, selected = false;
};
struct Group {
    const world::ActiveRegionRecord* record = nullptr;
    bool ready = true, due = false;
    std::vector<std::size_t> candidates;
    std::vector<const Face*> pairs;
};
using Groups = std::map<RegionKey, Group>;

bool OnPhase(std::uint64_t tick, const world::ActiveRegionRecord& record) {
    return tick % (std::uint64_t{1} << record.cadence_shift) == record.cadence_phase;
}

bool Awake(const Entry& entry) {
    return entry.resident.initialized && entry.resident.awake;
}

const world::ActiveRegionRecord* FindRecord(const ActiveRegionLedger& ledger, RegionKey owner) {
    const auto found = ledger.records().find(owner);
    if (found == ledger.records().end()) {
        return nullptr;
    }
    const auto& record = found->second;
    if (record.cadence_shift > 16 ||
        record.cadence_phase >= (std::uint32_t{1} << record.cadence_shift) ||
        (record.state != RegionState::Active && record.state != RegionState::Reduced &&
         record.state != RegionState::Frozen)) {
        Refuse();
    }
    return &record;
}

Entry* Find(std::vector<Entry>& entries, const IVec3& coords) {
    // Packed coordinates must never wrap onto the opposite world boundary.
    if (coords.x < -1048576 || coords.x >= 1048576 || coords.z < -1048576 || coords.z >= 1048576) {
        return nullptr;
    }
    const auto id = Chunk::calculate_id(coords);
    const auto found =
        std::lower_bound(entries.begin(), entries.end(), id, [](const auto& e, ChunkID key) {
            return e.resident.id < key;
        });
    return found == entries.end() || found->resident.id != id ? nullptr : &*found;
}

std::vector<Entry> Admit(std::span<const Resident> residents,
                         const ActiveRegionLedger& ledger,
                         const Inputs& inputs,
                         Groups& groups,
                         std::size_t& visits) {
    std::vector<Entry> entries;
    entries.reserve(residents.size());
    for (const auto& resident : residents) {
        ++visits;
        if (resident.initialized && !LegalResolution(resident.resolution)) {
            Refuse();
        }
        Entry entry;
        entry.resident = resident;
        entry.coords = Chunk::decode_id(resident.id);
        entry.owner =
            ActiveRegionLedger::region_at({static_cast<float>(entry.coords.x * CHUNK_SIZE_X),
                                           0.0f,
                                           static_cast<float>(entry.coords.z * CHUNK_SIZE_Z)});
        entry.record = FindRecord(ledger, entry.owner);
        // Resolution zero is an intentional Off stamp, including retained integer
        // water. Neither preparation, sources, rain nor adjacent activity re-enable it.
        entry.admitted = resident.available && resident.resolution != 0 &&
                         entry.record != nullptr && entry.record->state != RegionState::Frozen;
        entry.preparation = !resident.initialized || resident.resolution != inputs.resolution;
        if (entry.admitted) {
            auto& group = groups[entry.owner];
            group.record = entry.record;
            group.ready = group.ready && (!entry.preparation || resident.preparation_ready);
        }
        entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.resident.id < b.resident.id;
    });
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i - 1].resident.id == entries[i].resident.id) {
            Refuse();
        }
    }
    for (auto& entry : entries) {
        if (entry.admitted && !groups.at(entry.owner).ready) {
            entry.admitted = false;
        }
    }
    return entries;
}

std::int32_t SourceAmount(const SourceInput& source, int resolution) {
    const auto& position = source.position;
    if (!std::isfinite(position.y) || !ActiveRegionLedger::valid_anchor(position) ||
        static_cast<double>(position.y) < -2097152.0 * CHUNK_SIZE_Y ||
        static_cast<double>(position.y) >= 2097152.0 * CHUNK_SIZE_Y) {
        Refuse();
    }
    const float flow = source.physical.flow_rate;
    const float cell_area = (static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(resolution)) *
                            (static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(resolution));
    const float quantized = flow * SECONDS_PER_TICK / cell_area * 1000.0f + 0.5f;
    if (!std::isfinite(flow) || flow < 0.0f || !std::isfinite(quantized) ||
        static_cast<double>(quantized) > std::numeric_limits<std::int32_t>::max()) {
        Refuse();
    }
    return static_cast<std::int32_t>(quantized);
}

void PlanSources(std::span<const SourceInput> sources,
                 int resolution,
                 std::vector<Entry>& entries,
                 Plan& plan) {
    // IDs are validated even when a source has no resident destination.
    std::vector<std::uint64_t> ids;
    ids.reserve(sources.size());
    for (const auto& source : sources) {
        ids.push_back(source.id);
        const auto amount = SourceAmount(source, resolution);
        const auto& position = source.position;
        IVec3 coords{static_cast<int>(std::floor(static_cast<double>(position.x) / CHUNK_SIZE_X)),
                     static_cast<int>(std::floor(static_cast<double>(position.y) / CHUNK_SIZE_Y)),
                     static_cast<int>(std::floor(static_cast<double>(position.z) / CHUNK_SIZE_Z))};
        auto* target = Find(entries, coords);
        if (!target || !target->admitted || !target->resident.initialized) {
            coords.y = 0;
            target = Find(entries, coords);
        }
        if (!target || !target->admitted || amount == 0) {
            continue;
        }
        // Floor before subtracting the integer origin: a tiny negative position
        // can otherwise round up to the chunk width when the origin is added.
        const auto x = static_cast<int>(std::floor(static_cast<double>(position.x) * resolution /
                                                   CHUNK_SIZE_X)) -
                       coords.x * resolution;
        const auto z = static_cast<int>(std::floor(static_cast<double>(position.z) * resolution /
                                                   CHUNK_SIZE_Z)) -
                       coords.z * resolution;
        if (x < 0 || x >= resolution || z < 0 || z >= resolution) {
            Refuse();
        }
        plan.sources.push_back(
            {target->resident.id, static_cast<std::size_t>(z * resolution + x), amount});
        target->source = true;
    }
    std::sort(ids.begin(), ids.end());
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
        Refuse();
    }
    std::sort(plan.sources.begin(), plan.sources.end());
}

void PlanCandidates(std::vector<Entry>& entries,
                    Groups& groups,
                    const ActiveRegionLedger& ledger,
                    const world::RegionSchedule& schedule,
                    bool raining) {
    auto due = schedule.due;
    std::sort(due.begin(), due.end());
    if (std::adjacent_find(due.begin(), due.end()) != due.end()) {
        Refuse();
    }
    for (const auto owner : due) {
        if (owner.x < -32768 || owner.x >= 32768 || owner.z < -32768 || owner.z >= 32768) {
            Refuse();
        }
        const auto* record = FindRecord(ledger, owner);
        if (!record || record->state == RegionState::Frozen || !OnPhase(schedule.tick, *record)) {
            continue;
        }
        auto& group = groups[owner];
        group.record = record;
        group.due = group.ready;
    }
    constexpr IVec3 offsets[] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        if (!entry.admitted || !groups.at(entry.owner).due) {
            continue;
        }
        bool eligible = entry.preparation || Awake(entry) || entry.source || raining;
        for (const auto& offset : offsets) {
            const auto* neighbor = Find(entries, entry.coords + offset);
            eligible = eligible || (neighbor && neighbor->admitted && Awake(*neighbor));
        }
        if (eligible) {
            entries[i].candidate = true;
            groups.at(entry.owner).candidates.push_back(i);
        }
    }
}

std::vector<Face> Topology(std::vector<Entry>& entries, const Groups& groups) {
    std::vector<Face> faces;
    for (const auto& entry : entries) {
        if (!entry.admitted || !groups.at(entry.owner).due) {
            continue;
        }
        for (const bool is_x : {false, true}) {
            const auto* other =
                Find(entries, entry.coords + (is_x ? IVec3(1, 0, 0) : IVec3(0, 0, 1)));
            if (!other || !other->admitted || !groups.at(other->owner).due) {
                continue;
            }
            faces.push_back({entry.owner,
                             other->owner,
                             entry.resident.id,
                             other->resident.id,
                             is_x,
                             std::max(entry.record->cadence_shift, other->record->cadence_shift)});
        }
    }
    std::sort(faces.begin(), faces.end());
    return faces;
}

void PlanInteriorPairs(const std::vector<Face>& faces,
                       std::vector<Entry>& entries,
                       Groups& groups) {
    // At most 2*kMaxResidents faces. Filter before rotation so sealed or
    // ineligible endpoints cannot occupy a service slot.
    for (const auto& face : faces) {
        if (face.owner == face.neighbor &&
            Find(entries, Chunk::decode_id(face.positive))->candidate &&
            Find(entries, Chunk::decode_id(face.other))->candidate) {
            groups.at(face.owner).pairs.push_back(&face);
        }
    }
}

std::uint64_t SelectInteriorPair(const Group& group,
                                 std::vector<Entry>& entries,
                                 std::uint64_t tick,
                                 std::uint64_t windows) {
    const auto opportunity = tick >> group.record->cadence_shift;
    if (windows < 2 || group.pairs.empty() || opportunity % 2 == 0) {
        return 0;
    }
    const auto& face =
        *group.pairs[static_cast<std::size_t>((opportunity / 2) % group.pairs.size())];
    // The owner's grant pays for both endpoints; pair selection cannot change
    // any owner's credit, debt service or granted windows.
    Find(entries, Chunk::decode_id(face.positive))->selected = true;
    Find(entries, Chunk::decode_id(face.other))->selected = true;
    return 2;
}

// Keep the shared allocator's credit and fixed debt ranking, but cap funding
// before spending windows: every candidate can resolve/execute only once.
void CapFundingGrants(std::span<const world::water_share::Claim> claims,
                      ActiveRegionLedger::WaterDebts& debts,
                      std::vector<world::water_share::Grant>& grants,
                      std::uint64_t windows) {
    for (const auto& grant : grants) {
        debts[grant.key] += grant.windows * world::water_share::kQ32;
    }
    std::vector<world::water_share::Claim> ranked(claims.begin(), claims.end());
    const auto debt_for = [&debts](RegionKey owner) {
        const auto found = debts.find(owner);
        return found == debts.end() ? 0 : found->second;
    };
    std::sort(ranked.begin(), ranked.end(), [&](const auto& a, const auto& b) {
        const auto first = debt_for(a.key), second = debt_for(b.key);
        return first != second ? first > second : a.key < b.key;
    });
    grants.clear();
    // At most one pass over the bounded candidate owners; never recredit debt.
    for (const auto& claim : ranked) {
        const auto awarded =
            std::min({claim.awake, debt_for(claim.key) / world::water_share::kQ32, windows});
        if (awarded == 0) {
            continue;
        }
        auto debt = debts.find(claim.key);
        debt->second -= awarded * world::water_share::kQ32;
        if (debt->second == 0) {
            debts.erase(debt);
        }
        grants.push_back({claim.key, awarded});
        windows -= awarded;
    }
}

void Allocate(Groups& groups,
              const ActiveRegionLedger& ledger,
              std::uint64_t windows,
              std::uint64_t tick,
              std::vector<Entry>& entries,
              Plan& plan,
              bool funding_columns) {
    std::vector<world::water_share::Claim> claims;
    // All positive candidate demand competes for credit and saved debt service.
    ActiveRegionLedger::WaterDebts debts;
    std::uint64_t serviceable_demand = 0;
    for (const auto& [owner, group] : groups) {
        if (!group.due || group.candidates.empty()) {
            continue;
        }
        claims.push_back({owner, static_cast<std::uint64_t>(group.candidates.size())});
        // Each admitted due candidate can use one interior window per plan.
        // Candidate groups partition the snapshot, so the sum is <= kMaxResidents.
        serviceable_demand += claims.back().awake;
        const auto found = ledger.water_debts().find(owner);
        if (found != ledger.water_debts().end()) {
            debts.emplace(owner, found->second);
        }
    }
    std::vector<world::water_share::Grant> grants;
    if (!world::water_share::allocate(
            std::min(windows, serviceable_demand), claims, debts, grants)) {
        Refuse();
    }
    if (funding_columns) {
        CapFundingGrants(claims, debts, grants, std::min(windows, serviceable_demand));
    }
    std::sort(
        grants.begin(), grants.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    auto grant = grants.begin();
    for (const auto& [owner, group] : groups) {
        if (!group.due) {
            continue;
        }
        const auto granted = grant != grants.end() && grant->key == owner ? (grant++)->windows : 0;
        const auto count = static_cast<std::uint64_t>(group.candidates.size());
        const auto awarded = std::min(granted, count);
        plan.allocated_windows += awarded;
        const auto reserved = SelectInteriorPair(group, entries, tick, awarded);
        auto cursor = group.record->water_cursor;
        if (awarded > reserved) {
            const auto start = cursor % count;
            std::uint64_t selected = reserved, scanned = 0;
            // At most count entries: only the two funded
            // endpoints may already be selected in this candidate group.
            for (; selected < awarded; ++scanned) {
                auto& entry =
                    entries[group.candidates[static_cast<std::size_t>((start + scanned) % count)]];
                if (entry.selected) {
                    continue;
                }
                entry.selected = true;
                ++selected;
            }
            cursor = (start + scanned) % count;
        }
        const auto& carried = count == 0 ? ledger.water_debts() : debts;
        const auto debt = carried.find(owner);
        // Grants are budget-bounded. Restoring their unselected Q32 units cannot
        // exceed the allocator's checked post-credit debt (at most kMaxDebt).
        const auto carried_debt = (debt == carried.end() ? 0 : debt->second) +
                                  (granted - awarded) * world::water_share::kQ32;
        plan.regions.push_back({owner,
                                group.record->cadence_shift,
                                group.record->cadence_phase,
                                count,
                                awarded,
                                cursor,
                                carried_debt});
    }
}

void Reconcile(const Groups& groups,
               std::vector<Entry>& entries,
               const Plan& funding,
               std::uint64_t windows,
               Plan& plan) {
    // Only funding sees the full rings; execution may have no admitted group
    // for an owner that received no windows.
    // Never recredit owners or advance a cursor against the narrowed snapshot.
    // Simulation admission bounds this pass to kMaxSimulationColumns owners and candidates.
    for (const auto& funded : funding.regions) {
        const auto found = groups.find(funded.owner);
        if (found == groups.end()) {
            if (funded.windows != 0) {
                Refuse();
            }
            plan.regions.push_back(funded);
            continue;
        }
        const auto& group = found->second;
        const auto limit = std::min(
            {funded.windows, static_cast<std::uint64_t>(group.candidates.size()), windows});
        std::uint64_t awarded = 0, demand = 0;
        // At most kMaxResidents candidates across all groups. The canonical
        // funding identities include pair endpoints; border-only participants
        // cannot replace a funded interior, even if it resolves to an idle grid.
        for (const auto candidate : group.candidates) {
            auto& entry = entries[candidate];
            if (std::binary_search(
                    funding.interiors.begin(), funding.interiors.end(), entry.resident.id)) {
                ++demand;
                if (awarded < limit) {
                    entry.selected = true;
                    ++awarded;
                }
            }
        }
        windows -= awarded;
        plan.allocated_windows += awarded;
        auto region = funded;
        region.windows = awarded;
        // Restoring unused grants cannot exceed funding's checked post-credit
        // debt (<= kMaxDebt).
        region.debt += (funded.windows - awarded) * world::water_share::kQ32;
        if (demand < funded.windows) {
            // Resolved idle grants must not keep earning credit and outrank
            // executable owners forever. Keep at most one window per executable
            // candidate (<= kMaxResidents, so this Q32 product fits uint64_t).
            // Without a grant, demand is still unknown: retain fractional credit
            // and saved debt until a later funded snapshot can execute it.
            region.debt = std::min(region.debt, demand * world::water_share::kQ32);
        }
        plan.regions.push_back(region);
    }
}

Plan BuildPlan(std::span<const Resident> residents,
               std::span<const SourceInput> sources,
               const ActiveRegionLedger& ledger,
               const world::RegionSchedule& schedule,
               const Inputs& inputs,
               const Plan* funding,
               bool funding_columns = false) {
    if (residents.size() > kMaxResidents || sources.size() > kMaxSources ||
        schedule.due.size() > ActiveRegionLedger::kMaxRegions ||
        !LegalResolution(inputs.resolution) || schedule.tick >= world::WorldClock::kTickLimit) {
        Refuse();
    }
    const auto resolution = static_cast<std::uint64_t>(inputs.resolution);
    const auto cells = resolution * resolution;
    const auto capacity = 2 * cells + 4 * resolution;
    Plan plan;
    plan.global_windows = inputs.cell_budget / capacity;
    if (plan.global_windows > world::water_share::kMaxWindowBudget) {
        Refuse();
    }
    Groups groups;
    auto entries = Admit(residents, ledger, inputs, groups, plan.residents_visited);
    PlanSources(sources, inputs.resolution, entries, plan);
    PlanCandidates(entries, groups, ledger, schedule, inputs.raining);
    bool positive_claim = false;
    for (const auto& [owner, group] : groups) {
        if (!group.ready) {
            plan.refused_preparation.push_back(owner);
        }
        positive_claim = positive_claim || !group.candidates.empty();
    }
    const auto faces = Topology(entries, groups);
    auto remaining = plan.global_windows;
    const std::uint64_t keep = positive_claim && remaining > 0 ? 1 : 0;
    for (const auto& face : faces) {
        if (face.owner == face.neighbor) {
            continue;
        }
        const auto* a = Find(entries, Chunk::decode_id(face.positive));
        const auto* b = Find(entries, Chunk::decode_id(face.other));
        // Funding must reserve both endpoints and their worst-case preparation
        // costs together, before either payload can be read. Execution still seals
        // borders until both grids are initialized at the requested resolution.
        if (!funding_columns &&
            (a->preparation || b->preparation ||
             (!Awake(*a) && !Awake(*b) && !inputs.raining && !a->source && !b->source))) {
            continue;
        }
        plan.faces.push_back(face);
    }
    if (!plan.faces.empty()) {
        std::uint8_t common_shift = 0;
        for (const auto& face : plan.faces) {
            common_shift = std::max(common_shift, face.common_shift);
        }
        const auto opportunity = schedule.tick >> common_shift;
        const auto start =
            static_cast<std::vector<Face>::difference_type>(opportunity % plan.faces.size());
        std::rotate(plan.faces.begin(), plan.faces.begin() + start, plan.faces.end());
        const auto pairs =
            std::min(static_cast<std::uint64_t>(plan.faces.size()), (remaining - keep) / 2);
        plan.faces.resize(static_cast<std::size_t>(pairs));
        remaining -= 2 * pairs;
    }
    plan.border_windows = plan.global_windows - remaining;
    PlanInteriorPairs(faces, entries, groups);
    if (funding) {
        Reconcile(groups, entries, *funding, remaining, plan);
    } else {
        Allocate(groups, ledger, remaining, schedule.tick, entries, plan, funding_columns);
    }
    for (const auto& entry : entries) {
        if (entry.selected) {
            plan.interiors.push_back(entry.resident.id);
            plan.participants.push_back(entry.resident.id);
            if (entry.preparation) {
                plan.preparation_cells += cells;
            }
        }
    }
    for (const auto& face : faces) {
        if (face.owner == face.neighbor &&
            Find(entries, Chunk::decode_id(face.positive))->selected &&
            Find(entries, Chunk::decode_id(face.other))->selected) {
            plan.faces.push_back(face);
        }
    }
    std::sort(plan.faces.begin(), plan.faces.end());
    for (const auto& face : plan.faces) {
        plan.participants.push_back(face.positive);
        plan.participants.push_back(face.other);
    }
    std::sort(plan.participants.begin(), plan.participants.end());
    plan.participants.erase(std::unique(plan.participants.begin(), plan.participants.end()),
                            plan.participants.end());
    plan.total_cells = plan.preparation_cells +
                       static_cast<std::uint64_t>(plan.interiors.size()) * cells +
                       static_cast<std::uint64_t>(plan.faces.size()) * 2 * resolution;
    return plan;
}
} // namespace

Plan Build(std::span<const Resident> residents,
           std::span<const SourceInput> sources,
           const ActiveRegionLedger& ledger,
           const world::RegionSchedule& schedule,
           const Inputs& inputs) {
    return BuildPlan(residents, sources, ledger, schedule, inputs, nullptr);
}

namespace {
void ValidateStageGrid(const Chunk& chunk) {
    if (!chunk.has_water_sim.load()) {
        if (!chunk.water_depth_mm.empty() || !chunk.water_bed_mm.empty() ||
            !chunk.water_edge_flux.empty() || !chunk.water_level_data.empty() ||
            !chunk.water_flow_data.empty() || !chunk.water_sim_terrain_height.empty() ||
            !chunk.water_rest_level.empty() || !chunk.water_src_mm.empty()) {
            Refuse();
        }
    } else if (!chunk.has_complete_water_state() ||
               (!chunk.water_src_mm.empty() &&
                chunk.water_src_mm.size() != chunk.water_depth_mm.size())) {
        Refuse();
    }
    if (!LegalResolution(chunk.current_water_resolution.load()) ||
        !std::isfinite(chunk.max_water_delta_last_tick) || chunk.max_water_delta_last_tick < 0.0f ||
        chunk.ticks_below_threshold < 0 || chunk.water_mesh_dirty_ticks < 0 ||
        chunk.water_mesh_dirty_ticks > 15) {
        Refuse();
    }
}

RegionKey StageOwner(const Chunk& chunk) {
    const auto& coords = chunk.get_coords();
    if (coords.x < Chunk::kPackedMinXz || coords.x > Chunk::kPackedMaxXz ||
        coords.z < Chunk::kPackedMinXz || coords.z > Chunk::kPackedMaxXz ||
        coords.y < Chunk::kPackedMinY || coords.y > Chunk::kPackedMaxY) {
        Refuse();
    }
    return ActiveRegionLedger::region_at({static_cast<float>(coords.x * CHUNK_SIZE_X),
                                          0.0f,
                                          static_cast<float>(coords.z * CHUNK_SIZE_Z)});
}

void CaptureWater(const Chunk& original, Chunk& copy) {
    copy.water_depth_mm = original.water_depth_mm;
    copy.water_bed_mm = original.water_bed_mm;
    copy.water_edge_flux = original.water_edge_flux;
    copy.water_level_data = original.water_level_data;
    copy.water_flow_data = original.water_flow_data;
    copy.water_sim_terrain_height = original.water_sim_terrain_height;
    copy.water_rest_level = original.water_rest_level;
    copy.water_src_mm = original.water_src_mm;
    copy.has_water_sim.store(original.has_water_sim.load());
    copy.current_water_resolution.store(original.current_water_resolution.load());
    copy.is_water_sleeping.store(original.is_water_sleeping.load());
    copy.water_mesh_generated.store(original.water_mesh_generated.load());
    copy.max_water_delta_last_tick = original.max_water_delta_last_tick;
    copy.ticks_below_threshold = original.ticks_below_threshold;
    copy.water_mesh_dirty_ticks = original.water_mesh_dirty_ticks;
    copy.water_mesh_invalidation_version = original.water_mesh_invalidation_version;
}

void PublishWater(Chunk& destination, Chunk& staged, bool changed, bool geometry_changed) noexcept {
    destination.water_depth_mm.swap(staged.water_depth_mm);
    destination.water_bed_mm.swap(staged.water_bed_mm);
    destination.water_edge_flux.swap(staged.water_edge_flux);
    destination.water_level_data.swap(staged.water_level_data);
    destination.water_flow_data.swap(staged.water_flow_data);
    destination.water_sim_terrain_height.swap(staged.water_sim_terrain_height);
    destination.water_rest_level.swap(staged.water_rest_level);
    destination.water_src_mm.swap(staged.water_src_mm);
    destination.has_water_sim.store(staged.has_water_sim.load());
    destination.current_water_resolution.store(staged.current_water_resolution.load());
    destination.is_water_sleeping.store(staged.is_water_sleeping.load());
    destination.water_mesh_generated.store(staged.water_mesh_generated.load());
    destination.max_water_delta_last_tick = staged.max_water_delta_last_tick;
    destination.ticks_below_threshold = staged.ticks_below_threshold;
    destination.water_mesh_dirty_ticks = staged.water_mesh_dirty_ticks;
    destination.water_mesh_invalidation_version = staged.water_mesh_invalidation_version;
    if (changed) {
        destination.publish_water_state();
    }
    if (geometry_changed) {
        destination.bump_water_geometry_revision();
    }
}

std::int64_t MaxDepthDelta(const std::vector<std::int32_t>& before,
                           const std::vector<std::int32_t>& after) {
    if (before.size() != after.size()) {
        throw std::invalid_argument("Regional water seam changed grid shape");
    }
    std::int64_t delta = 0;
    for (std::size_t i = 0; i < before.size(); ++i) {
        const auto change = static_cast<std::int64_t>(after[i]) - before[i];
        delta = std::max(delta, change < 0 ? -change : change);
    }
    return delta;
}

std::int64_t CellArea(const Chunk& grid) {
    const auto resolution = static_cast<std::int64_t>(grid.current_water_resolution.load());
    return 4 * static_cast<std::int64_t>(CHUNK_SIZE_X) * CHUNK_SIZE_Z / (resolution * resolution);
}

std::int64_t AddVolume(std::int64_t total, std::int64_t change) {
    if ((change > 0 && total > std::numeric_limits<std::int64_t>::max() - change) ||
        (change < 0 && total < std::numeric_limits<std::int64_t>::min() - change)) {
        throw std::invalid_argument("Regional water transaction volume overflow");
    }
    return total + change;
}

std::int64_t ScaleVolume(std::int64_t depth, std::int64_t area) {
    // Validated resolutions make area positive (1..64).
    if (depth > std::numeric_limits<std::int64_t>::max() / area ||
        depth < std::numeric_limits<std::int64_t>::min() / area) {
        throw std::invalid_argument("Regional water transaction volume overflow");
    }
    return depth * area;
}

std::int64_t Volume(const Chunk& grid) {
    std::int64_t depth = 0;
    for (const auto value : grid.water_depth_mm) {
        depth = AddVolume(depth, value);
    }
    // Empty uninitialized grids contribute zero. Check participant accumulation
    // as well as each chunk's scaled volume.
    return ScaleVolume(depth, CellArea(grid));
}
} // namespace

void Transaction::Begin(ActiveRegionLedger& ledger,
                        std::uint64_t tick,
                        std::span<const std::shared_ptr<Chunk>> participants,
                        std::span<const RegionPlan> regions) {
    if (pending() || (m_lastTick && tick <= *m_lastTick) || tick != ledger.tick() ||
        tick >= world::WorldClock::kTickLimit || participants.size() > kMaxResidents ||
        regions.size() > ActiveRegionLedger::kMaxRegions) {
        Refuse();
    }
    try {
        // Validate every shape and bound before any participant array is copied.
        for (const auto& chunk : participants) {
            ++m_visited;
            if (!chunk) {
                Refuse();
            }
            ValidateStageGrid(*chunk);
            const auto* record = FindRecord(ledger, StageOwner(*chunk));
            if (!record || record->state == RegionState::Frozen) {
                Refuse();
            }
        }
        m_entries.reserve(participants.size());
        for (const auto& chunk : participants) {
            m_entries.push_back({.live = chunk,
                                 .grid = {},
                                 .authority_revision = chunk->authority_hash_revision(),
                                 .water_revision = chunk->water_revision(),
                                 .changed = false,
                                 .mesh_invalidated = false,
                                 .interior_stepped = false,
                                 .face_cadence_advanced = false,
                                 .source_accepted = false});
        }
        std::sort(m_entries.begin(), m_entries.end(), [](const auto& a, const auto& b) {
            return a.live->get_id() < b.live->get_id();
        });
        for (std::size_t i = 1; i < m_entries.size(); ++i) {
            if (m_entries[i - 1].live->get_id() == m_entries[i].live->get_id()) {
                Refuse();
            }
        }
        m_patches.reserve(regions.size());
        for (const auto& region : regions) {
            const auto* record = FindRecord(ledger, region.owner);
            if (!record || record->cadence_shift != region.cadence_shift ||
                record->cadence_phase != region.cadence_phase) {
                Refuse();
            }
            m_patches.push_back({region.owner, region.debt, region.next_cursor});
        }
        if (!ledger.prepare_water_patch(m_patches, m_debts)) {
            Refuse();
        }
        for (auto& entry : m_entries) {
            entry.grid = std::make_shared<Chunk>(entry.live->get_coords());
            CaptureWater(*entry.live, *entry.grid);
            m_expectedVolume = AddVolume(m_expectedVolume, Volume(*entry.grid));
        }
        m_lastTick = tick;
        m_ledger = &ledger;
    } catch (...) {
        Rollback();
        throw;
    }
}

void Transaction::BeginSourceActivity(ActiveRegionLedger& ledger,
                                      std::uint64_t tick,
                                      std::span<const std::shared_ptr<Chunk>> participants,
                                      std::span<const RegionPlan> regions) {
    Begin(ledger, tick, participants, regions);
    try {
        if (m_activity.size() < m_entries.size()) {
            m_activity.resize(m_entries.size());
        }
        for (std::size_t index = 0; index < m_entries.size(); ++index) {
            m_activity[index].Reset();
        }
        m_source_activity = true;
    } catch (...) {
        Rollback();
        throw;
    }
}

WaterKernels::ActivityBaseline& Transaction::Activity(Entry& entry) {
    return m_activity[static_cast<std::size_t>(&entry - m_entries.data())];
}

const Chunk* Transaction::staged(ChunkID id) const noexcept {
    const auto found = std::lower_bound(
        m_entries.begin(), m_entries.end(), id, [](const auto& entry, ChunkID key) {
            return entry.live->get_id() < key;
        });
    return found == m_entries.end() || found->live->get_id() != id ? nullptr : found->grid.get();
}

Transaction::Entry& Transaction::FindEntry(ChunkID id) {
    const auto found = std::lower_bound(
        m_entries.begin(), m_entries.end(), id, [](const auto& entry, ChunkID key) {
            return entry.live->get_id() < key;
        });
    if (!pending() || found == m_entries.end() || found->live->get_id() != id) {
        Refuse();
    }
    return *found;
}

void Transaction::AdvanceFaceCadence(Entry& entry, const std::vector<std::int32_t>& before) {
    // Interior steps own the cadence of their chunk; border-only endpoints see seam
    // changes only, so one advance per transaction keeps their mesh from going stale.
    if (entry.interior_stepped || entry.face_cadence_advanced ||
        MaxDepthDelta(before, entry.grid->water_depth_mm) <= 1) {
        return;
    }
    entry.face_cadence_advanced = true;
    if (WaterKernels::AdvanceWaterMeshCadence(*entry.grid)) {
        entry.mesh_invalidated = true;
    }
}

Chunk& Transaction::Grid(ChunkID id) {
    return *FindEntry(id).grid;
}

void Transaction::Account(const WaterKernels::Result& result, const Chunk& grid) {
    if (!result.applied || AddVolume(result.depth_before, result.source_mm) !=
                               AddVolume(result.depth_after, result.sink_mm)) {
        Refuse();
    }
    // Kernel totals are nonnegative and bounded by two 32*32 int32 grids,
    // so their difference is representable before checked scaling/accumulation.
    m_expectedVolume = AddVolume(
        m_expectedVolume, ScaleVolume(result.depth_after - result.depth_before, CellArea(grid)));
}

WaterKernels::Result Transaction::StepInterior(ChunkID id,
                                               SHIELD_WorldSystem& shield,
                                               const WaterKernels::InteriorInputs& inputs) {
    try {
        if (inputs.rain_mm < 0 || inputs.evap_mm < 0 || inputs.weather_scale_mm < 0) {
            Refuse();
        }
        auto& entry = FindEntry(id);
        auto& grid = *entry.grid;
        // Source-free interiors keep their existing cadence and calm accounting,
        // even when a different chunk in the same transaction has a spring.
        const auto result = m_source_activity && Activity(entry).cells_captured() != 0
                                ? Activity(entry).StepInterior(grid, shield, inputs)
                                : WaterKernels::StepInterior(grid, shield, inputs);
        Account(result, grid);
        entry.mesh_invalidated = entry.mesh_invalidated || result.water_mesh_invalidated;
        entry.interior_stepped = true;
        return result;
    } catch (...) {
        Rollback();
        throw;
    }
}

namespace {
std::size_t InteriorWorkers(JobSystem* jobs,
                            std::size_t chunks,
                            std::size_t cells_per_chunk,
                            const WaterKernels::InteriorInputs& inputs) {
    // Count funded interior cells only. Allow one lane per two 16x16 grids (eight
    // 8x8 grids), including the simulation thread. Never split a single grid.
    constexpr std::size_t cells_per_lane = 512;
    const auto lanes = std::min(chunks, chunks * cells_per_chunk / cells_per_lane);
    if (!jobs || lanes < 2 || JobSystem::is_worker_thread() ||
        (inputs.weather_rain && inputs.weather_scale_mm > 0 &&
         !inputs.weather_rain->CanSamplePrecipitationInParallel())) {
        return 0;
    }
    const auto stats = jobs->get_runtime_stats();
    // A busy pool can leave helpers queued after the owner finishes a tick.
    // Bound the backlog even when all workers are occupied for many ticks.
    if (!stats.accepting_jobs || stats.high_priority_queue_depth >= stats.worker_count) {
        return 0;
    }
    return std::min(lanes - 1, stats.worker_count - stats.high_priority_queue_depth);
}

struct InteriorSlot {
    Chunk* grid = nullptr;
    WaterKernels::Result result;
    std::exception_ptr error;
    bool on_worker = false;
};

// The owner holds live save ownership, so waiting for queued jobs could deadlock.
// Only a successful claim permits access to the borrowed slots, grids and samplers.
// Late helpers only touch the batch itself once every slot is complete.
struct InteriorBatch {
    InteriorBatch(std::span<InteriorSlot> work,
                  SHIELD_WorldSystem& world,
                  const WaterKernels::InteriorInputs& parameters)
        : slots(work)
        , shield(&world)
        , inputs(parameters)
        , remaining(work.size()) {}

    const std::span<InteriorSlot> slots;
    SHIELD_WorldSystem* const shield;
    const WaterKernels::InteriorInputs inputs;
    std::fenv_t owner_environment{};
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> remaining;

    void Drain(bool worker) noexcept {
        std::size_t finished = 0;
        for (;;) {
            const auto index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= slots.size()) {
                break;
            }
            auto& slot = slots[index];
            try {
                auto& grid = *slot.grid;
                if (worker && !inputs.finite_hydrology &&
                    grid.water_src_mm.size() != grid.water_depth_mm.size()) {
                    // Only a missing river mask samples world generation.
                    const auto scope = shield->acquire_worldgen_sample_scope();
                    slot.result = WaterKernels::StepStagedInterior(grid, *shield, inputs);
                } else {
                    slot.result = WaterKernels::StepStagedInterior(grid, *shield, inputs);
                }
                slot.on_worker = worker;
            } catch (...) {
                slot.error = std::current_exception();
            }
            ++finished;
        }
        if (finished != 0 && remaining.fetch_sub(finished, std::memory_order_acq_rel) == finished) {
            remaining.notify_one();
        }
    }

    void DrainWorker() noexcept {
        // A different rounding mode can change even a persisted 1 mm delta.
        // Claim nothing unless we can save and switch environments.
        if (next.load(std::memory_order_relaxed) >= slots.size()) {
            return;
        }
        std::fenv_t previous{};
        if (std::fegetenv(&previous) != 0) {
            return;
        }
        if (std::fesetenv(&owner_environment) == 0) {
            Drain(true);
        }
        std::fesetenv(&previous);
    }

    void Complete() noexcept {
        Drain(false);
        auto pending = remaining.load(std::memory_order_acquire);
        while (pending != 0) {
            remaining.wait(pending, std::memory_order_acquire);
            pending = remaining.load(std::memory_order_acquire);
        }
    }
};

void RunInteriors(JobSystem& jobs,
                  std::size_t workers,
                  std::span<InteriorSlot> slots,
                  SHIELD_WorldSystem& shield,
                  const WaterKernels::InteriorInputs& inputs) {
    const auto batch = std::make_shared<InteriorBatch>(slots, shield, inputs);
    if (std::fegetenv(&batch->owner_environment) != 0) {
        batch->Complete();
        return;
    }
    std::vector<Job> tasks(workers, [batch] { batch->DrainWorker(); });
    try {
        jobs.dispatch_many(std::move(tasks), JobPriority::High);
    } catch (...) {
        // Queue growth can fail after admitting a prefix. Fence those claims
        // before rollback releases the private grids.
        batch->Complete();
        throw;
    }
    batch->Complete();
}
} // namespace

Transaction::InteriorTotals Transaction::StepInteriors(std::span<const ChunkID> ids,
                                                       SHIELD_WorldSystem& shield,
                                                       const WaterKernels::InteriorInputs& inputs,
                                                       JobSystem* jobs) {
    try {
        if (!pending() || ids.size() > m_entries.size() || inputs.rain_mm < 0 ||
            inputs.evap_mm < 0 || inputs.weather_scale_mm < 0) {
            Refuse();
        }
        InteriorTotals totals;
        if (ids.empty()) {
            return totals;
        }
        const auto cells = Grid(ids.front()).water_depth_mm.size();
        const auto workers = InteriorWorkers(jobs, ids.size(), cells, inputs);
        std::vector<InteriorSlot> slots;
        if (workers != 0) {
            slots.resize(ids.size());
        }
        const auto accept = [&](ChunkID id, Entry& entry, const WaterKernels::Result& result) {
            Account(result, *entry.grid);
            // Spring targets use the pre-injection baseline after all seams. Other
            // interiors advance cadence now, before any face can wake an endpoint.
            const bool defer = m_source_activity && Activity(entry).cells_captured() != 0;
            if (result.mesh_cadence_due && !defer &&
                WaterKernels::AdvanceWaterMeshCadence(*entry.grid)) {
                entry.mesh_invalidated = true;
            }
            entry.interior_stepped = true;
            FinishInterior(id);
            totals.source_mm += result.source_mm;
            totals.sink_mm += result.sink_mm;
        };
        for (std::size_t i = 0; i < ids.size(); ++i) {
            auto& entry = FindEntry(ids[i]);
            if ((i != 0 && ids[i - 1] >= ids[i]) || entry.grid->water_depth_mm.size() != cells) {
                Refuse();
            }
            if (workers == 0) {
                const auto result = WaterKernels::StepStagedInterior(*entry.grid, shield, inputs);
                accept(ids[i], entry, result);
            } else {
                slots[i].grid = entry.grid.get();
            }
        }
        if (workers != 0) {
            RunInteriors(*jobs, workers, slots, shield, inputs);
            for (const auto& slot : slots) {
                if (slot.error) {
                    std::rethrow_exception(slot.error);
                }
                const auto id = slot.grid->get_id();
                accept(id, FindEntry(id), slot.result);
                if (slot.on_worker) {
                    totals.worker_cells += slot.result.cells_visited;
                }
            }
        }
        return totals;
    } catch (...) {
        Rollback();
        throw;
    }
}

WaterKernels::Result Transaction::StepFace(ChunkID positive, ChunkID other, bool is_x) {
    try {
        auto& a_entry = FindEntry(positive);
        auto& b_entry = FindEntry(other);
        auto& a = *a_entry.grid;
        auto& b = *b_entry.grid;
        if (m_source_activity) {
            // A completed interior already owns cadence for this tick. Only
            // border-only endpoints still need a baseline before this seam.
            if ((!a_entry.interior_stepped && !Activity(a_entry).Capture(a)) ||
                (!b_entry.interior_stepped && !Activity(b_entry).Capture(b))) {
                Refuse();
            }
            const auto result = WaterKernels::StepSharedFace(a, b, is_x);
            Account(result, a);
            return result;
        }
        const auto before_a = a.water_depth_mm, before_b = b.water_depth_mm;
        const auto result = WaterKernels::StepSharedFace(a, b, is_x);
        Account(result, a);
        AdvanceFaceCadence(a_entry, before_a);
        AdvanceFaceCadence(b_entry, before_b);
        return result;
    } catch (...) {
        Rollback();
        throw;
    }
}

namespace {
std::int32_t SampleInteger(
    const std::vector<std::int32_t>& values, int old_resolution, int resolution, int x, int z) {
    const int denominator = resolution - 1;
    const int nx = x * (old_resolution - 1), nz = z * (old_resolution - 1);
    const int x0 = nx / denominator, z0 = nz / denominator;
    const int x1 = std::min(x0 + 1, old_resolution - 1), z1 = std::min(z0 + 1, old_resolution - 1);
    const std::int64_t fx = (2 * (nx % denominator) * 256 + denominator) / (2 * denominator);
    const std::int64_t fz = (2 * (nz % denominator) * 256 + denominator) / (2 * denominator);
    const auto at = [&](int sx, int sz) {
        return static_cast<std::int64_t>(
            values[static_cast<std::size_t>(sz * old_resolution + sx)]);
    };
    const auto sum = (256 - fx) * (256 - fz) * at(x0, z0) + fx * (256 - fz) * at(x1, z0) +
                     (256 - fx) * fz * at(x0, z1) + fx * fz * at(x1, z1) + 32768;
    return static_cast<std::int32_t>(sum >= 0 ? sum / 65536 : -((-sum + 65535) / 65536));
}

std::int32_t RoundedWaterMm(double millimetres) {
    const auto rounded = std::round(millimetres);
    if (!std::isfinite(rounded) || rounded < std::numeric_limits<std::int32_t>::min() ||
        rounded > std::numeric_limits<std::int32_t>::max()) {
        Refuse();
    }
    return static_cast<std::int32_t>(rounded);
}
} // namespace

void Transaction::PrepareGrid(ChunkID id, SHIELD_WorldSystem& shield, int resolution) {
    try {
        if (!LegalResolution(resolution)) {
            Refuse();
        }
        auto& entry = FindEntry(id);
        auto& grid = *entry.grid;
        const bool initialized = grid.has_water_sim.load();
        const int old_resolution = grid.current_water_resolution.load();
        if (initialized && old_resolution == resolution) {
            return;
        }
        if (m_source_activity && Activity(entry).cells_captured() != 0) {
            Refuse();
        }
        const auto before = Volume(grid);
        auto old_depth = std::move(grid.water_depth_mm);
        auto old_bed = std::move(grid.water_bed_mm);
        // Legal resolution was checked before allocation: at most 1,024 cells.
        const auto cells = static_cast<std::size_t>(resolution * resolution);
        grid.water_depth_mm.resize(cells);
        grid.water_bed_mm.resize(cells);
        grid.water_edge_flux.assign(2 * cells, 0);
        grid.water_src_mm.clear();
        grid.water_level_data.resize(cells);
        grid.water_flow_data.assign(cells, Vec2(0.0f));
        grid.water_rest_level.resize(cells);
        grid.water_sim_terrain_height.resize(cells);
        if (initialized &&
            !ResampleWaterDepths(old_depth, old_resolution, grid.water_depth_mm, resolution)) {
            Refuse();
        }
        const auto coords = grid.get_coords();
        // The transaction copies water only. Terrain provenance and heightmap
        // belong to the live owner, never to the fresh staging chunk.
        const bool edited_bed = entry.live->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited;
        const bool have_edited_terrain =
            !initialized && shield.get_params().rivers_enabled && edited_bed &&
            SampleWaterSeedHeightmap(
                grid.water_sim_terrain_height, entry.live->heightmap_data, resolution);
        const bool conservative_seed =
            !initialized && shield.get_params().rivers_enabled && resolution != 16 && !edited_bed;
        if (conservative_seed &&
            !ComputeConservativeWaterSeedDepths(grid.water_depth_mm, coords, resolution, shield)) {
            Refuse();
        }
        for (int z = 0; z < resolution; ++z) {
            for (int x = 0; x < resolution; ++x) {
                const auto cell = static_cast<std::size_t>(z * resolution + x);
                const float wx = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                 (static_cast<float>(x) + 0.5f) * static_cast<float>(CHUNK_SIZE_X) /
                                     static_cast<float>(resolution);
                const float wz = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                 (static_cast<float>(z) + 0.5f) * static_cast<float>(CHUNK_SIZE_Z) /
                                     static_cast<float>(resolution);
                const float rest = shield.WaterLevelAt(wx, wz);
                if (!std::isfinite(rest)) {
                    Refuse();
                }
                if (initialized) {
                    grid.water_bed_mm[cell] =
                        SampleInteger(old_bed, old_resolution, resolution, x, z);
                } else {
                    const auto bed = have_edited_terrain ? grid.water_sim_terrain_height[cell]
                                                         : shield.GetTerrainHeightAt(wx, wz);
                    grid.water_bed_mm[cell] = RoundedWaterMm(bed * 1000.0f);
                    if (!conservative_seed) {
                        grid.water_depth_mm[cell] = std::max<std::int32_t>(
                            0, RoundedWaterMm(static_cast<double>(rest - bed) * 1000.0));
                    }
                }
                grid.water_rest_level[cell] = rest;
                grid.water_sim_terrain_height[cell] =
                    static_cast<float>(grid.water_bed_mm[cell]) / 1000.0f;
                grid.water_level_data[cell] =
                    static_cast<float>(static_cast<std::int64_t>(grid.water_bed_mm[cell]) +
                                       grid.water_depth_mm[cell]) /
                    1000.0f;
            }
        }
        grid.has_water_sim.store(true);
        grid.current_water_resolution.store(resolution);
        grid.water_mesh_generated.store(false);
        grid.water_mesh_dirty_ticks = 0;
        ++grid.water_mesh_invalidation_version;
        ValidateStageGrid(grid);
        m_expectedVolume += Volume(grid) - before;
        entry.mesh_invalidated = true;
    } catch (...) {
        Rollback();
        throw;
    }
}

void Transaction::Inject(const Source& source) {
    try {
        if (m_source_activity) {
            auto& entry = FindEntry(source.target);
            const auto result =
                Activity(entry).Inject(*entry.grid, source.cell, source.millimetres);
            Account(result, *entry.grid);
            entry.source_accepted = entry.source_accepted || result.source_mm != 0;
            return;
        }
        auto& grid = Grid(source.target);
        if (source.millimetres < 0 || source.cell >= grid.water_depth_mm.size()) {
            Refuse();
        }
        const auto depth =
            static_cast<std::int64_t>(grid.water_depth_mm[source.cell]) + source.millimetres;
        if (depth > std::numeric_limits<std::int32_t>::max()) {
            Refuse();
        }
        grid.water_depth_mm[source.cell] = static_cast<std::int32_t>(depth);
        m_expectedVolume += static_cast<std::int64_t>(source.millimetres) * CellArea(grid);
    } catch (...) {
        Rollback();
        throw;
    }
}

void Transaction::FinishInterior(ChunkID id) {
    try {
        auto& entry = FindEntry(id);
        if (m_source_activity && Activity(entry).cells_captured() != 0) {
            // Finalization is deferred until every seam and injection is staged.
            return;
        }
        auto& grid = *entry.grid;
        // Only interior visits advance calm time. Later seam flux can wake either endpoint.
        if (grid.max_water_delta_last_tick < 0.0001f) {
            grid.ticks_below_threshold = std::min(grid.ticks_below_threshold, 119) + 1;
            grid.is_water_sleeping.store(grid.ticks_below_threshold >= 120);
        } else {
            grid.ticks_below_threshold = 0;
            grid.is_water_sleeping.store(false);
        }
    } catch (...) {
        Rollback();
        throw;
    }
}

void Transaction::Publish(SHIELD_WorldSystem* shield,
                          std::unordered_set<ChunkID>* mesh_invalidations,
                          std::span<const world::RegionWork> pending_work) {
    // At most one addition per captured participant (<= kMaxResidents). Never copy
    // the pending work set: it can contain unrelated residents from earlier ticks.
    std::vector<ChunkID> added_invalidations;
    try {
        if (!pending() || !m_lastTick || m_ledger->tick() != *m_lastTick) {
            Refuse();
        }
        std::int64_t volume = 0;
        for (auto& entry : m_entries) {
            if (entry.live->authority_hash_revision() != entry.authority_revision ||
                entry.live->water_revision() != entry.water_revision) {
                Refuse();
            }
            if (m_source_activity && Activity(entry).cells_captured() != 0) {
                const auto result = Activity(entry).Finalize(
                    *entry.grid, entry.interior_stepped || entry.source_accepted);
                if (!result.applied) {
                    Refuse();
                }
                entry.mesh_invalidated = entry.mesh_invalidated || result.water_mesh_invalidated;
            }
            ValidateStageGrid(*entry.grid);
            volume = AddVolume(volume, Volume(*entry.grid));
            entry.changed = !entry.live->same_water_state(*entry.grid);
            entry.geometry_changed = !entry.live->same_water_geometry(*entry.grid);
        }
        if (volume != m_expectedVolume) {
            Refuse();
        }
        const Persistence::WorldSaveService::LiveSaveOwnership ownership;
        std::optional<SHIELD_WorldSystem::WaterAuthorityPublication> authority;
        if (shield) {
            std::vector<Chunk*> changed;
            changed.reserve(m_entries.size());
            for (const auto& entry : m_entries) {
                if (entry.changed) {
                    changed.push_back(entry.live.get());
                }
            }
            if (shield->durable_read_failed()) {
                Refuse();
            }
            authority.emplace(shield->prepare_water_authority_publication(changed));
        }
        // Recheck ledger admission before preparing mesh additions and committing water.
        if (!m_ledger->prepare_water_patch(m_patches, m_debts, pending_work)) {
            Refuse();
        }
        if (mesh_invalidations) {
            added_invalidations.reserve(m_entries.size());
            for (const auto& entry : m_entries) {
                if (entry.mesh_invalidated &&
                    mesh_invalidations->insert(entry.live->get_id()).second) {
                    added_invalidations.push_back(entry.live->get_id());
                }
            }
        }
        // Owner-thread access keeps the prepared additions private until this
        // nonthrowing tail publishes water. Allocation failure removes only new IDs.
        for (auto& entry : m_entries) {
            PublishWater(*entry.live, *entry.grid, entry.changed, entry.geometry_changed);
        }
        m_ledger->commit_water_patch(m_patches, m_debts);
        if (shield && authority) {
            shield->publish_water_authority(std::move(*authority));
        }
        Rollback();
    } catch (...) {
        if (mesh_invalidations) {
            for (const auto id : added_invalidations) {
                mesh_invalidations->erase(id);
            }
        }
        Rollback();
        throw;
    }
}

void Transaction::Rollback() noexcept {
    m_ledger = nullptr;
    m_source_activity = false;
    m_entries.clear();
    m_patches.clear();
    m_debts.clear();
    m_expectedVolume = 0;
    m_visited = 0;
}
} // namespace Luminumbra::Systems::RegionalWater

namespace Luminumbra::Systems {
void WaterSystem::UpdateRegionalFromSimulation(entt::registry& registry,
                                               std::span<const Vec3> anchors,
                                               world::ActiveRegionLedger& ledger,
                                               const world::RegionSchedule& schedule,
                                               std::vector<world::RegionWork>& completed,
                                               std::uint64_t cell_budget) {
    if (!m_regional_scheduling || m_boot_paused) {
        return;
    }
    if (!m_shield_system || !m_shield_system->durable_residency() ||
        m_shield_system->durable_read_failed() || schedule.tick != ledger.tick() ||
        schedule.due.size() > world::ActiveRegionLedger::kMaxRegions ||
        !RegionalWater::LegalResolution(m_sim_resolution) ||
        (m_last_regional_tick && schedule.tick <= *m_last_regional_tick) ||
        m_rain_mm_per_tick < 0 || m_evap_mm_per_tick < 0 || m_weather_rain_scale_mm < 0) {
        throw std::invalid_argument("Regional water simulation context refused");
    }
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    std::array<Vec3, RegionalWater::kMaxSimulationSources> sources{};
    std::size_t source_count = 0;
    std::vector<RegionalWater::SourceInput> source_inputs;
    source_inputs.reserve(RegionalWater::kMaxSimulationSources);
    const auto* source_storage =
        std::as_const(registry).storage<Components::FlowingWaterSourceComponent>();
    if (source_storage && source_storage->size() > RegionalWater::kMaxSimulationSources) {
        throw std::invalid_argument("Regional water simulation source cap exceeded");
    }
    // The smaller view pool has at most 256 entries, including filtered entities.
    const auto view = registry.view<const Components::TransformComponent,
                                    const Components::FlowingWaterSourceComponent>();
    for (const auto entity : view) {
        const auto position = view.get<const Components::TransformComponent>(entity).position;
        const RegionalWater::SourceInput input{
            .id = static_cast<std::uint64_t>(entt::to_integral(entity)),
            .position = position,
            .physical = view.get<const Components::FlowingWaterSourceComponent>(entity)};
        static_cast<void>(RegionalWater::SourceAmount(input, m_sim_resolution));
        sources[source_count++] = position;
        source_inputs.push_back(input);
    }
    const auto columns = RegionalWater::SelectColumns(anchors,
                                                      {sources.data(), source_count},
                                                      ledger,
                                                      m_shield_system->waterfall_crest_columns());
    const auto required_columns =
        RegionalWater::SelectColumns(anchors, {sources.data(), source_count}, ledger);
    const std::span required{required_columns.ids.data(), required_columns.size};
    auto crest_headroom = m_shield_system->water_column_reservation_headroom(required);
    const auto selected_schedule = RegionalWater::FilterSchedule(columns, schedule);
    if (completed.size() > world::ActiveRegionLedger::kMaxRegions - columns.size) {
        throw std::invalid_argument("Regional water completed work cap exceeded");
    }
    // Reserve the bounded append before stepping; never copy other consumers' work.
    completed.reserve(completed.size() + columns.size);
    // At most RegionalWater::kMaxSimulationColumns lookups and handles; no world scan
    // or growing admission container.
    std::array<std::shared_ptr<Chunk>, std::tuple_size_v<decltype(columns.ids)>> participants{};
    std::vector<RegionalWater::Resident> residents;
    residents.reserve(columns.size);
    for (std::size_t i = 0; i < columns.size; ++i) {
        bool available = true;
        if (!std::binary_search(required.begin(), required.end(), columns.ids[i]) &&
            !m_shield_system->has_water_column_reservation(columns.ids[i])) {
            // Account for ALL required columns before funding any new crest-only
            // reservation. Keep canonical order and all candidates when they fit.
            available = crest_headroom > 0;
            if (available) {
                --crest_headroom;
            }
        }
        // Fund against the worst-case preparation cost without reading terrain or
        // renderer caches. Only the funded set may load committed payloads below.
        residents.push_back({.id = columns.ids[i],
                             .initialized = false,
                             .resolution = 8,
                             .awake = true,
                             .preparation_ready = true,
                             .available = available});
    }
    const bool raining = m_rain_mm_per_tick > 0 || (m_weather_rain && m_weather_rain_scale_mm > 0);
    const auto resolution = static_cast<std::uint64_t>(m_sim_resolution);
    const auto capacity = m_shield_system->water_column_capacity();
    // Capacity <=4096 and resolution <=32 bound this product before allocation.
    const auto storage_budget = capacity * (2 * resolution * resolution + 4 * resolution);
    const auto budget = capacity == 0 ? cell_budget : std::min(cell_budget, storage_budget);
    auto plan = RegionalWater::BuildPlan(residents,
                                         source_inputs,
                                         ledger,
                                         selected_schedule,
                                         {m_sim_resolution, budget, raining},
                                         nullptr,
                                         true);
    const auto funded = plan.participants;
    if (!m_shield_system->reserve_water_columns(funded)) {
        return;
    }
    try {
        // Each participant is paid for before terrain resolution: at most
        // floor(cell_budget / (2*r*r + 4*r)) columns (seven at r=16, budget=4096).
        for (auto& resident : residents) {
            resident.available = false;
        }
        for (std::size_t i = 0; i < funded.size(); ++i) {
            participants[i] = m_shield_system->resolve_water_column(Chunk::decode_id(funded[i]));
            if (!participants[i]) {
                // Parking pressure defers the entire funded set without publishing
                // debt, cursors, water, telemetry or completion. Admission requests a save.
                m_shield_system->discard_unclaimed_water_columns(
                    {participants.data(), funded.size()}, funded);
                return;
            }
            const auto found = std::lower_bound(
                residents.begin(), residents.end(), funded[i], [](const auto& entry, ChunkID id) {
                    return entry.id < id;
                });
            if (found == residents.end() || found->id != funded[i]) {
                throw std::invalid_argument("Missing funded regional water candidate");
            }
            auto& resident = *found;
            resident.initialized = participants[i]->has_water_sim.load();
            resident.resolution = participants[i]->current_water_resolution.load();
            resident.awake = !participants[i]->is_water_sleeping.load();
            resident.available = true;
        }
        // Reconcile sleeping/resized saved grids and seam eligibility only inside
        // the funded set. This pass cannot admit another payload or exceed its grant.
        plan = RegionalWater::BuildPlan(residents,
                                        source_inputs,
                                        ledger,
                                        selected_schedule,
                                        {m_sim_resolution, budget, raining},
                                        &plan);
        std::array<std::shared_ptr<Chunk>, std::tuple_size_v<decltype(columns.ids)>> execution{};
        for (std::size_t i = 0; i < plan.participants.size(); ++i) {
            const auto found = std::lower_bound(funded.begin(), funded.end(), plan.participants[i]);
            if (found == funded.end() || *found != plan.participants[i]) {
                throw std::invalid_argument("Unfunded regional water participant");
            }
            execution[i] = participants[static_cast<std::size_t>(found - funded.begin())];
        }
        ExecuteRegionalPlan(plan,
                            {execution.data(), plan.participants.size()},
                            ledger,
                            schedule.tick,
                            completed,
                            source_count);
    } catch (...) {
        m_shield_system->discard_unclaimed_water_columns({participants.data(), funded.size()},
                                                         funded);
        throw;
    }
    m_shield_system->discard_unclaimed_water_columns({participants.data(), funded.size()}, funded);
}

void WaterSystem::UpdateRegional(entt::registry& registry,
                                 std::span<const std::shared_ptr<Chunk>> resident,
                                 world::ActiveRegionLedger& ledger,
                                 const world::RegionSchedule& schedule,
                                 std::vector<world::RegionWork>& completed,
                                 std::uint64_t cell_budget) {
    if (!m_regional_scheduling || m_boot_paused) {
        return;
    }
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    if (!m_shield_system || m_shield_system->durable_read_failed() ||
        resident.size() > RegionalWater::kMaxResidents ||
        completed.size() > world::ActiveRegionLedger::kMaxRegions ||
        schedule.tick != ledger.tick() || !RegionalWater::LegalResolution(m_sim_resolution) ||
        (m_last_regional_tick && schedule.tick <= *m_last_regional_tick) ||
        m_rain_mm_per_tick < 0 || m_evap_mm_per_tick < 0 || m_weather_rain_scale_mm < 0) {
        throw std::invalid_argument("Regional water execution input refused");
    }
    // The supplied participation snapshot bounds every scan; no store or ledger traversal.
    std::vector<RegionalWater::Resident> residents;
    std::vector<std::shared_ptr<Chunk>> sorted(resident.begin(), resident.end());
    residents.reserve(resident.size());
    for (const auto& chunk : resident) {
        if (!chunk) {
            throw std::invalid_argument("Missing regional water resident");
        }
        residents.push_back({.id = chunk->get_id(),
                             .initialized = chunk->has_water_sim.load(),
                             .resolution = chunk->current_water_resolution.load(),
                             .awake = !chunk->is_water_sleeping.load(),
                             .preparation_ready = true,
                             .available = chunk->get_state() != ChunkState::Loading});
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a->get_id() < b->get_id();
    });
    std::vector<RegionalWater::SourceInput> sources;
    const auto view = registry.view<const Components::TransformComponent,
                                    const Components::FlowingWaterSourceComponent>();
    // The entity domain bounds traversal, including entities rejected by the view filter.
    static_assert(entt::entt_traits<entt::entity>::entity_mask < RegionalWater::kMaxSources);
    for (const auto entity : view) {
        sources.push_back(
            {.id = static_cast<std::uint64_t>(entt::to_integral(entity)),
             .position = view.get<const Components::TransformComponent>(entity).position,
             .physical = view.get<const Components::FlowingWaterSourceComponent>(entity)});
    }
    const bool raining = m_rain_mm_per_tick > 0 || (m_weather_rain && m_weather_rain_scale_mm > 0);
    const auto plan = RegionalWater::Build(
        residents, sources, ledger, schedule, {m_sim_resolution, cell_budget, raining});
    if (plan.total_cells > cell_budget) {
        throw std::invalid_argument("Regional water budget exceeded");
    }
    std::vector<std::shared_ptr<Chunk>> participants;
    participants.reserve(plan.participants.size());
    for (const auto id : plan.participants) {
        const auto found =
            std::lower_bound(sorted.begin(), sorted.end(), id, [](const auto& chunk, ChunkID key) {
                return chunk->get_id() < key;
            });
        if (found == sorted.end() || (*found)->get_id() != id) {
            throw std::invalid_argument("Missing regional water participant");
        }
        participants.push_back(*found);
    }
    ExecuteRegionalPlan(plan, participants, ledger, schedule.tick, completed, sources.size());
}

void WaterSystem::ExecuteRegionalPlan(const RegionalWater::Plan& plan,
                                      std::span<const std::shared_ptr<Chunk>> participants,
                                      world::ActiveRegionLedger& ledger,
                                      std::uint64_t tick,
                                      std::vector<world::RegionWork>& completed,
                                      std::size_t source_count) {
    RegionalWater::Transaction stage;
    stage.BeginSourceActivity(ledger, tick, participants, plan.regions);
    RegionalWork result;
    result.global_windows = plan.global_windows;
    result.border_windows = plan.border_windows;
    result.allocated_windows = plan.allocated_windows;
    result.preparation_cells = plan.preparation_cells;
    result.total_cells = plan.total_cells;
    result.water_cells = plan.total_cells - plan.preparation_cells;
    result.residents_visited = plan.residents_visited;
    result.participants_visited = stage.participants_visited();
    result.visits = plan.interiors;
    result.volume_before_qmm = stage.expected_volume_qmm();
    const auto resolution = static_cast<std::uint64_t>(m_sim_resolution);
    const auto cells = resolution * resolution;
    std::map<world::RegionKey, world::RegionWork> contributions;
    const auto contribute = [&](ChunkID id, std::uint64_t count) {
        const auto owner = RegionalWater::StageOwner(*stage.staged(id));
        auto& work = contributions[owner];
        work.key = owner;
        work.region_ticks = 1;
        work.water_cells += count;
    };
    std::int64_t injected = 0;
    const auto area = static_cast<std::int64_t>(4 * CHUNK_SIZE_X * CHUNK_SIZE_Z) /
                      static_cast<std::int64_t>(cells);
    for (const auto id : plan.interiors) {
        const auto before = stage.expected_volume_qmm();
        stage.PrepareGrid(id, *m_shield_system, m_sim_resolution);
        result.preparation_volume_qmm += stage.expected_volume_qmm() - before;
        auto source = std::lower_bound(
            plan.sources.begin(), plan.sources.end(), id, [](const auto& input, ChunkID key) {
                return input.target < key;
            });
        for (; source != plan.sources.end() && source->target == id; ++source) {
            stage.Inject(*source);
            injected += source->millimetres;
        }
        contribute(id, cells);
    }
    const WaterKernels::InteriorInputs inputs{.finite_hydrology = m_finite_hydrology,
                                              .rain_mm = m_rain_mm_per_tick,
                                              .evap_mm = m_evap_mm_per_tick,
                                              .weather_rain = m_weather_rain,
                                              .weather_scale_mm = m_weather_rain_scale_mm};
    const auto interiors =
        stage.StepInteriors(plan.interiors, *m_shield_system, inputs, m_job_system);
    result.source_mm = interiors.source_mm + injected;
    result.sink_mm = interiors.sink_mm;
    // Shared faces consume post-interior depths. A corner can be updated by
    // multiple faces, so preserve the plan's order across and within regions.
    int wet_pairs = 0;
    for (const auto& face : plan.faces) {
        wet_pairs += stage.StepFace(face.positive, face.other, face.is_x).wet_pairs;
        contribute(face.positive, resolution);
        contribute(face.other, resolution);
    }
    result.volume_after_qmm = stage.expected_volume_qmm();
    result.source_volume_qmm = result.source_mm * area;
    result.sink_volume_qmm = result.sink_mm * area;
    if (result.volume_before_qmm + result.preparation_volume_qmm + result.source_volume_qmm !=
            result.volume_after_qmm + result.sink_volume_qmm ||
        injected > std::numeric_limits<std::int64_t>::max() - m_debug_source_injected_mm ||
        source_count > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() -
                                                  m_debug_sources_seen) ||
        contributions.size() > world::ActiveRegionLedger::kMaxRegions - completed.size()) {
        throw std::invalid_argument("Regional water publication accounting refused");
    }
    // Allocate only the append before publishing; never copy unrelated consumers' work.
    completed.reserve(completed.size() + contributions.size());
    static_assert(std::is_nothrow_copy_constructible_v<world::RegionWork>);
    static_assert(std::is_nothrow_swappable_v<RegionalWork>);
    const auto original_size = completed.size();
    for (const auto& [owner, work] : contributions) {
        static_cast<void>(owner);
        completed.push_back(work);
    }
    try {
        stage.Publish(m_shield_system, &m_mesh_invalidations, completed);
    } catch (...) {
        completed.resize(original_size);
        throw;
    }
    m_debug_source_injected_mm += injected;
    m_debug_sources_seen += static_cast<std::int64_t>(source_count);
    m_dbg_last_source_mm = result.source_mm;
    m_dbg_last_sink_mm = result.sink_mm;
    m_dbg_mass_ok = true;
    m_dbg_seam_wet_pairs = wet_pairs;
    m_dbg_awake_water_chunks = 0;
    for (const auto& region : plan.regions) {
        m_dbg_awake_water_chunks += static_cast<std::size_t>(region.candidates);
    }
    m_dbg_cells_simmed = static_cast<std::size_t>(result.water_cells);
    m_cells_stepped_last_update = static_cast<std::size_t>(result.water_cells);
    m_regional_worker_cells = interiors.worker_cells;
    std::swap(m_regional_work, result);
    m_last_regional_tick = tick;
}
} // namespace Luminumbra::Systems
