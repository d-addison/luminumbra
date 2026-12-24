#include "ExploredAreaRecord.h"

#include "../core/IntegerPrimitives.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::world {
namespace {

constexpr std::int32_t kSide = ExploredAreaRecord::kRegionColumns;

struct Address {
    std::int32_t region_x;
    std::int32_t region_z;
    std::size_t bit;
};

Address AddressOf(ChunkColumn column) noexcept {
    const std::int32_t x = Core::FloorDiv(column.x, kSide);
    const std::int32_t z = Core::FloorDiv(column.z, kSide);
    return {x, z, static_cast<std::size_t>((column.z - z * kSide) * kSide + column.x - x * kSide)};
}

} // namespace

std::optional<ChunkColumn> ExploredAreaRecord::column_at(const Vec3& position) noexcept {
    // Keeps the visit disc and its neighbours inside the 32-bit column range.
    constexpr double kLimitMetres = 1.0e9;
    const double x = position.x;
    const double z = position.z;
    if (!(std::abs(x) <= kLimitMetres) || !(std::abs(z) <= kLimitMetres))
        return std::nullopt;
    return ChunkColumn{static_cast<std::int32_t>(std::floor(x / CHUNK_SIZE_X)),
                       static_cast<std::int32_t>(std::floor(z / CHUNK_SIZE_Z))};
}

void ExploredAreaRecord::visit(const Vec3& position, std::uint32_t revision) {
    const auto center = column_at(position);
    if (!center || revision == 0)
        return;
    const auto slot = (static_cast<std::uint32_t>(center->x) * 73856093u ^
                       static_cast<std::uint32_t>(center->z) * 19349663u) %
                      m_recent.size();
    RecentVisit& recent = m_recent[slot];
    if (recent.revision == revision && recent.center == *center)
        return;
    constexpr std::int32_t r = kVisitRadiusColumns;
    for (std::int32_t dz = -r; dz <= r; ++dz) {
        for (std::int32_t dx = -r; dx <= r; ++dx) {
            if (dx * dx + dz * dz <= r * r)
                mark({center->x + dx, center->z + dz}, revision);
        }
    }
    recent = {*center, revision};
}

bool ExploredAreaRecord::mark(ChunkColumn column, std::uint32_t revision) {
    if (revision == 0 || revision_at(column))
        return false;
    const Address at = AddressOf(column);
    const AreaKey key{at.region_x, at.region_z, revision};
    auto area = m_areas.find(key);
    if (area == m_areas.end()) {
        if (m_areas.size() >= kMaxAreas) {
            m_incomplete = true;
            return false;
        }
        area = m_areas.emplace(key, Columns{}).first;
    }
    area->second.set(at.bit);
    return true;
}

std::optional<std::uint32_t> ExploredAreaRecord::revision_at(ChunkColumn column) const {
    const Address at = AddressOf(column);
    for (auto area = m_areas.lower_bound({at.region_x, at.region_z, 0});
         area != m_areas.end() && area->first.region_x == at.region_x &&
         area->first.region_z == at.region_z;
         ++area) {
        if (area->second.test(at.bit))
            return area->first.revision;
    }
    return std::nullopt;
}

std::vector<ExploredAreaRecord::Seam> ExploredAreaRecord::seams(std::uint32_t current) const {
    std::vector<Seam> result;
    constexpr std::array<ChunkColumn, 4> kSteps{{{-1, 0}, {0, -1}, {0, 1}, {1, 0}}};
    for (const auto& [key, columns] : m_areas) {
        for (std::size_t bit = 0; bit < columns.size(); ++bit) {
            if (!columns.test(bit))
                continue;
            const auto local = static_cast<std::int32_t>(bit);
            const ChunkColumn at{key.region_x * kSide + local % kSide,
                                 key.region_z * kSide + local / kSide};
            for (const ChunkColumn step : kSteps) {
                const ChunkColumn next{at.x + step.x, at.z + step.z};
                const auto recorded = revision_at(next);
                const std::uint32_t revision = recorded.value_or(current);
                // Two visited columns share one edge; report it from the lower column.
                if (revision != key.revision && (!recorded || at < next))
                    result.push_back({at, next, key.revision, revision});
            }
        }
    }
    std::ranges::sort(result);
    return result;
}

bool ExploredAreaRecord::restore_area(const AreaKey& key, const Columns& columns) {
    constexpr std::int32_t kLimit = std::numeric_limits<std::int32_t>::max() / kSide - 1;
    if (key.revision == 0 || columns.none() || m_areas.size() >= kMaxAreas ||
        key.region_x < -kLimit || key.region_x > kLimit || key.region_z < -kLimit ||
        key.region_z > kLimit)
        return false;
    if (!m_areas.empty() && !(m_areas.rbegin()->first < key))
        return false;
    for (auto area = m_areas.lower_bound({key.region_x, key.region_z, 0}); area != m_areas.end();
         ++area) {
        if ((area->second & columns).any())
            return false;
    }
    m_areas.emplace_hint(m_areas.end(), key, columns);
    return true;
}

} // namespace Luminumbra::world
