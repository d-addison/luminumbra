#include "ExploredAreaPersistence.h"

#include "SavedInputFile.h"

#include <utility>

namespace Luminumbra::Persistence {
namespace {

constexpr std::string_view kMagic = "EXA1";
constexpr std::size_t kTrailerBytes = 8;
constexpr std::uint8_t kIncompleteFlag = 1;

std::uint64_t Checksum(std::string_view bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char value : bytes) {
        hash ^= static_cast<std::uint8_t>(value);
        hash *= 1099511628211ull;
    }
    return hash;
}

void Put(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (8u * i)) & 0xffu));
}

// The caller has checked the length.
std::uint64_t Take(std::string_view& bytes, unsigned width) noexcept {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(bytes[i])) << (8u * i);
    bytes.remove_prefix(width);
    return value;
}

std::int32_t TakeI32(std::string_view& bytes) noexcept {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(Take(bytes, 4)));
}

} // namespace

std::string SerializeExploredAreas(const world::ExploredAreaRecord& record) {
    std::string out;
    if (record.empty())
        return out;
    const auto& areas = record.areas();
    out.reserve(kExploredAreaHeaderBytes + areas.size() * kExploredAreaRecordBytes + kTrailerBytes);
    out.append(kMagic);
    Put(out, kExploredAreaFormatVersion, 2);
    Put(out, record.incomplete() ? kIncompleteFlag : 0u, 1);
    Put(out, areas.size(), 4);
    for (const auto& [key, columns] : areas) {
        Put(out, static_cast<std::uint32_t>(key.region_x), 4);
        Put(out, static_cast<std::uint32_t>(key.region_z), 4);
        Put(out, key.revision, 4);
        for (std::size_t first = 0; first < columns.size(); first += 8) {
            unsigned value = 0;
            for (unsigned bit = 0; bit < 8; ++bit)
                value |= static_cast<unsigned>(columns.test(first + bit)) << bit;
            Put(out, value, 1);
        }
    }
    Put(out, Checksum(out), 8);
    return out;
}

bool DecodeExploredAreas(std::string_view bytes,
                         std::uint32_t newest_revision,
                         world::ExploredAreaRecord& out,
                         std::string& error) {
    const auto refuse = [&](const char* reason) {
        error = reason;
        return false;
    };
    if (bytes.size() < kExploredAreaHeaderBytes + kTrailerBytes)
        return refuse("truncated header");
    if (bytes.size() > kMaxExploredAreaBytes)
        return refuse("exceeds byte cap");
    if (!bytes.starts_with(kMagic))
        return refuse("invalid magic");
    std::string_view trailer = bytes.substr(bytes.size() - kTrailerBytes);
    std::string_view input = bytes.substr(0, bytes.size() - kTrailerBytes);
    const std::uint64_t computed = Checksum(input);
    input.remove_prefix(kMagic.size());
    if (Take(input, 2) != kExploredAreaFormatVersion)
        return refuse("unsupported format version");
    const auto flags = Take(input, 1);
    const auto count = Take(input, 4);
    if (flags > kIncompleteFlag || count > world::ExploredAreaRecord::kMaxAreas ||
        (count == 0 && flags == 0))
        return refuse("invalid header");
    if (input.size() != count * kExploredAreaRecordBytes)
        return refuse("length mismatch");
    if (Take(trailer, 8) != computed)
        return refuse("checksum mismatch");

    world::ExploredAreaRecord parsed;
    for (std::uint64_t i = 0; i < count; ++i) {
        world::ExploredAreaRecord::AreaKey key;
        key.region_x = TakeI32(input);
        key.region_z = TakeI32(input);
        key.revision = static_cast<std::uint32_t>(Take(input, 4));
        world::ExploredAreaRecord::Columns columns;
        for (std::size_t first = 0; first < columns.size(); first += 8) {
            const auto value = Take(input, 1);
            for (unsigned bit = 0; bit < 8; ++bit)
                columns.set(first + bit, ((value >> bit) & 1u) != 0);
        }
        if (key.revision > newest_revision)
            return refuse("land was made by a newer terrain generator");
        if (!parsed.restore_area(key, columns))
            return refuse("invalid, unsorted or overlapping area");
    }
    parsed.restore_incomplete(flags != 0);
    out = std::move(parsed);
    error.clear();
    return true;
}

bool ReadExploredAreaMember(const std::filesystem::path& save_dir,
                            const std::stop_token& stop,
                            std::uint32_t newest_revision,
                            world::ExploredAreaRecord& out,
                            std::string& error) {
    const SavedInputFile input(save_dir / kExploredAreaPath);
    if (input.missing()) {
        out.clear();
        return true;
    }
    std::string bytes;
    if (!input.read(bytes, kMaxExploredAreaBytes, stop)) {
        error = stop.stop_requested() ? "Saved-world validation cancelled."
                                      : "Corrupt explored areas: unreadable or oversized member.";
        return false;
    }
    std::string detail;
    if (!DecodeExploredAreas(bytes, newest_revision, out, detail)) {
        error = "Corrupt explored areas: " + detail;
        return false;
    }
    return true;
}

} // namespace Luminumbra::Persistence
