#pragma once

// Which chunk columns players have visited, and which terrain generator revision made each one.
//
// Unedited land is regenerated from the seed, so a later release that changes the generator can
// only keep visited land by knowing which revision made it. The first visit stamps a column and
// nothing restamps it. The record is observational: it is saved with the world, but adds nothing
// to world hashes and no simulation system reads it.

#include "luminumbra/core/Types.h"

#include <array>
#include <bitset>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace Luminumbra::world {

// Horizontal chunk coordinates; one column is every chunk above and below that square.
struct ChunkColumn {
    std::int32_t x = 0;
    std::int32_t z = 0;
    auto operator<=>(const ChunkColumn&) const = default;
};

class ExploredAreaRecord {
public:
    static constexpr std::int32_t kRegionColumns = 32;
    // How far around a player land counts as visited, 192 m. The only place this is set: a new
    // value applies to later visits and leaves columns already recorded alone.
    static constexpr std::int32_t kVisitRadiusColumns = 12;
    static constexpr std::size_t kMaxAreas = 65'536;

    struct AreaKey {
        std::int32_t region_x = 0;
        std::int32_t region_z = 0;
        std::uint32_t revision = 0;
        auto operator<=>(const AreaKey&) const = default;
    };
    // Bit z * kRegionColumns + x, with x and z relative to the region's lowest column.
    using Columns = std::bitset<kRegionColumns * kRegionColumns>;
    using Areas = std::map<AreaKey, Columns>;

    // Two side-by-side columns made by different generator revisions.
    struct Seam {
        ChunkColumn explored;
        ChunkColumn neighbour;
        std::uint32_t explored_revision = 0;
        std::uint32_t neighbour_revision = 0;
        auto operator<=>(const Seam&) const = default;
    };

    [[nodiscard]] static std::optional<ChunkColumn> column_at(const Vec3& position) noexcept;

    // Marks every column within kVisitRadiusColumns of the position. Ignores invalid positions.
    void visit(const Vec3& position, std::uint32_t revision);
    // False when the column was already visited, the revision is zero or the record is full.
    bool mark(ChunkColumn column, std::uint32_t revision);

    // The revision that made a visited column; empty for land nobody has visited.
    [[nodiscard]] std::optional<std::uint32_t> revision_at(ChunkColumn column) const;
    // The revision that must generate a column: its own when visited, otherwise the current one.
    [[nodiscard]] std::uint32_t generator_for(ChunkColumn column, std::uint32_t current) const {
        return revision_at(column).value_or(current);
    }
    // Every edge of visited land where the generator changes, in ascending order.
    [[nodiscard]] std::vector<Seam> seams(std::uint32_t current) const;

    [[nodiscard]] bool empty() const noexcept {
        return m_areas.empty() && !m_incomplete;
    }
    // True once a visit was dropped because the record was full.
    [[nodiscard]] bool incomplete() const noexcept {
        return m_incomplete;
    }
    [[nodiscard]] const Areas& areas() const noexcept {
        return m_areas;
    }
    void clear() {
        *this = {};
    }

    // Decoder entry points. Areas must arrive in ascending order without shared columns.
    [[nodiscard]] bool restore_area(const AreaKey& key, const Columns& columns);
    void restore_incomplete(bool incomplete) noexcept {
        m_incomplete = incomplete;
    }

private:
    struct RecentVisit {
        ChunkColumn center;
        std::uint32_t revision = 0;
    };

    Areas m_areas;
    // Skips the disc walk while a player stays in one column. Never affects the result.
    std::array<RecentVisit, 64> m_recent{};
    bool m_incomplete = false;
};

} // namespace Luminumbra::world
