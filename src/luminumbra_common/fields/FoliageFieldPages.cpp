#include "FoliageFieldPages.h"

#include "FieldPageState.h"

#include <bit>
#include <limits>
#include <optional>
#include <utility>

namespace Luminumbra::world {
namespace {
std::int32_t FloorDiv16(std::int32_t value) {
    return value >= 0 ? value / 16 : (value - 15) / 16;
}
std::pair<FieldPageKey, unsigned> Slot(const ScentCellKey& cell) {
    const FieldPageKey key{FloorDiv16(cell.x), FloorDiv16(cell.z)};
    return {key, static_cast<unsigned>((cell.z - key.z * 16) * 16 + cell.x - key.x * 16)};
}
void Append(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 255));
}
std::uint64_t Read(const std::string_view& bytes, std::size_t& at, unsigned width) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[at++])) << (8 * i);
    return value;
}
} // namespace

bool FoliageFieldPages::valid_cell(const ScentCellKey& cell) {
    return cell.x >= -16777216 && cell.x < 16777216 && cell.z >= -16777216 && cell.z < 16777216;
}
std::int32_t FoliageFieldPages::sample(const ScentCellKey& cell, std::int32_t baseline) const {
    if (!valid_cell(cell))
        return baseline;
    const auto [key, index] = Slot(cell);
    const auto found = m_pages.find(key);
    return found != m_pages.end() && ((found->second.mask[index / 64] >> (index % 64)) & 1)
               ? found->second.cells[index]
               : baseline;
}
bool FoliageFieldPages::initialized(const ScentCellKey& cell) const {
    if (!valid_cell(cell))
        return false;
    const auto [key, index] = Slot(cell);
    const auto found = m_pages.find(key);
    return found != m_pages.end() && ((found->second.mask[index / 64] >> (index % 64)) & 1);
}
bool FoliageFieldPages::set(const ScentCellKey& cell, std::int32_t value, std::int32_t limit) {
    if (!valid_cell(cell) || value < 0 || value > limit)
        return false;
    const auto [key, index] = Slot(cell);
    if (m_pages.size() >= kMaxPages && !m_pages.contains(key)) {
        return false;
    }
    auto& page = m_pages[key];
    const auto bit = std::uint64_t{1} << (index % 64);
    const bool missing = (page.mask[index / 64] & bit) == 0;
    if (!missing && page.cells[index] == value) {
        return true;
    }
    // Edge discovery reads only presence and wetness. Flux still reads the exact values.
    const auto boundary = [](std::int32_t axis) {
        const auto offset = static_cast<std::uint32_t>(axis) & 511u;
        return offset == 0 || offset == 511;
    };
    if ((missing || (page.cells[index] == 0) != (value == 0)) &&
        (boundary(cell.x) || boundary(cell.z))) {
        ++m_edgeRevision;
    }
    ++m_revision;
    page.dirty = true;
    page.mask[index / 64] |= bit;
    page.cells[index] = value;
    return true;
}
bool FoliageFieldPages::owns_region(const RegionKey& owner) const {
    // A 512 m region covers exactly 512 one-metre cells per axis, which is 32 whole pages per
    // axis, so ownership needs only the pages in that square rather than a scan of every page.
    constexpr std::int64_t kPagesPerRegionAxis = 32;
    const std::int64_t first_x = static_cast<std::int64_t>(owner.x) * kPagesPerRegionAxis;
    const std::int64_t first_z = static_cast<std::int64_t>(owner.z) * kPagesPerRegionAxis;
    if (first_x < std::numeric_limits<std::int32_t>::min() ||
        first_x + kPagesPerRegionAxis - 1 > std::numeric_limits<std::int32_t>::max() ||
        first_z < std::numeric_limits<std::int32_t>::min() ||
        first_z + kPagesPerRegionAxis - 1 > std::numeric_limits<std::int32_t>::max())
        return false;
    for (auto page = m_pages.lower_bound(
             {static_cast<std::int32_t>(first_x), std::numeric_limits<std::int32_t>::min()});
         page != m_pages.end() && page->first.x < first_x + kPagesPerRegionAxis;
         ++page) {
        if (page->first.z < first_z || page->first.z >= first_z + kPagesPerRegionAxis)
            continue;
        for (const auto word : page->second.mask)
            if (word != 0)
                return true;
    }
    return false;
}
std::string FoliageFieldPages::records() const {
    std::string out;
    for (const auto& [key, page] : m_pages) {
        Append(out, static_cast<std::uint32_t>(key.x), 4);
        Append(out, static_cast<std::uint32_t>(key.z), 4);
        for (const auto word : page.mask)
            Append(out, word, 8);
        for (const auto value : page.cells)
            Append(out, static_cast<std::uint32_t>(value), 4);
    }
    return out;
}
std::string FoliageFieldPages::region_bytes(const RegionKey& owner) const {
    std::string out;
    for (const auto& [key, page] : m_pages)
        for (unsigned i = 0; i < 256; ++i) {
            const ScentCellKey cell{key.x * 16 + static_cast<int>(i % 16),
                                    key.z * 16 + static_cast<int>(i / 16)};
            if (((page.mask[i / 64] >> (i % 64)) & 1) &&
                FieldPageState::region_of_scent_cell(cell) == owner) {
                Append(out, static_cast<std::uint32_t>(cell.x), 4);
                Append(out, static_cast<std::uint32_t>(cell.z), 4);
                Append(out, static_cast<std::uint32_t>(page.cells[i]), 4);
            }
        }
    return out;
}
bool FoliageFieldPages::parse_records(const std::string_view& bytes,
                                      std::size_t count,
                                      std::int32_t limit,
                                      FoliageFieldPages& out) {
    if (count == 0 || count > kMaxPages || bytes.size() != count * kRecordBytes || limit < 0)
        return false;
    FoliageFieldPages next;
    std::optional<FieldPageKey> prior;
    std::size_t at = 0;
    for (std::size_t record = 0; record < count; ++record) {
        const auto x = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Read(bytes, at, 4)));
        const auto z = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Read(bytes, at, 4)));
        const FieldPageKey key{x, z};
        if ((prior && key <= *prior) || x < -1048576 || x >= 1048576 || z < -1048576 ||
            z >= 1048576)
            return false;
        Page page;
        bool any = false;
        for (auto& word : page.mask) {
            word = Read(bytes, at, 8);
            any |= word != 0;
        }
        if (!any)
            return false;
        for (unsigned i = 0; i < 256; ++i) {
            const auto value =
                std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Read(bytes, at, 4)));
            const bool is_initialized = ((page.mask[i / 64] >> (i % 64)) & 1) != 0;
            if (value < 0 || value > limit || (!is_initialized && value != 0))
                return false;
            page.cells[i] = value;
        }
        next.m_pages.emplace(key, page);
        prior = key;
    }
    out = std::move(next);
    return true;
}
} // namespace Luminumbra::world
