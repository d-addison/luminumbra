#pragma once

#include "FieldCellTypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra::world {
struct RegionKey;

// Exact existing one-metre soil/irrigation integer units, independent of the
// 24-metre ambient grid. Initialized cells are grouped into 16x16 world pages.
// Soil baseline is 1,000,000; irrigation baseline zero. Sparse initialized masks
// preserve cells whose values have returned to baseline across save/reopen.
class FoliageFieldPages {
public:
    struct Page {
        std::array<std::uint64_t, 4> mask{};
        std::array<std::int32_t, 256> cells{};
        // Scratch for sparse publication only. Records and equality cover authority alone.
        bool dirty = false;
        bool operator==(const Page& other) const {
            return mask == other.mask && cells == other.cells;
        }
    };
    static constexpr std::size_t kMaxPages = 4096;
    static constexpr std::size_t kRecordBytes = 1064;
    [[nodiscard]] const std::map<FieldPageKey, Page>& pages() const {
        return m_pages;
    }
    [[nodiscard]] bool empty() const {
        return m_pages.empty();
    }
    [[nodiscard]] static bool valid_cell(const ScentCellKey& cell);
    [[nodiscard]] std::int32_t sample(const ScentCellKey& cell, std::int32_t baseline) const;
    [[nodiscard]] bool initialized(const ScentCellKey& cell) const;
    bool set(const ScentCellKey& cell, std::int32_t value, std::int32_t limit);
    [[nodiscard]] std::uint64_t revision() const {
        return m_revision;
    }
    [[nodiscard]] std::uint64_t edge_revision() const {
        return m_edgeRevision;
    }
    [[nodiscard]] bool owns_region(const RegionKey& owner) const;
    // Sparse candidates contain at most kMaxPages pages. Preflight both channels
    // before adopting either; node transfer then publishes without allocation.
    [[nodiscard]] bool can_adopt(const FoliageFieldPages& candidate) const {
        auto count = m_pages.size();
        for (const auto& [key, page] : candidate.m_pages) {
            if (!m_pages.contains(key) && ++count > kMaxPages) {
                return false;
            }
        }
        return true;
    }
    void adopt(FoliageFieldPages&& candidate) noexcept {
        if (candidate.empty()) {
            return;
        }
        ++m_revision;
        ++m_edgeRevision;
        m_pages.merge(candidate.m_pages);
        for (const auto& [key, page] : candidate.m_pages) {
            auto& target = m_pages.find(key)->second;
            if (target.mask == page.mask) {
                target.cells = page.cells;
                target.dirty = true;
                continue;
            }
            target.dirty = true;
            for (unsigned index = 0; index < 256; ++index) {
                if ((page.mask[index / 64] >> (index % 64)) & 1) {
                    target.cells[index] = page.cells[index];
                }
            }
            for (unsigned word = 0; word < 4; ++word) {
                target.mask[word] |= page.mask[word];
            }
        }
    }
    [[nodiscard]] std::string records() const;
    [[nodiscard]] std::string region_bytes(const RegionKey& owner) const;
    // Strict sorted unique pages, nonempty masks, zero uninitialized slots,
    // valid centres, exact i32 units and bounded allocation; transactional.
    static bool parse_records(const std::string_view& bytes,
                              std::size_t count,
                              std::int32_t limit,
                              FoliageFieldPages& out);

private:
    friend class FieldPageState;
    void replace(FoliageFieldPages&& other) noexcept {
        m_pages = std::move(other.m_pages);
        ++m_revision;
        ++m_edgeRevision;
    }
    // Runtime-only. A step can discard its private mirror on an unexpected live write.
    std::uint64_t m_revision = 0, m_edgeRevision = 0;
    std::map<FieldPageKey, Page> m_pages;
};
} // namespace Luminumbra::world
