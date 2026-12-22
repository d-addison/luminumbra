#include "TraceFieldPersistence.h"

#include "PublicationFilesystem.h"
#include "SavedInputFile.h"
#include "WorldSaveService.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <utility>
#include <vector>

namespace Luminumbra::Persistence {
namespace {

constexpr std::array<char, 4> kMagic = {'T', 'R', 'C', '1'};
constexpr std::size_t kHeaderBytes = 4 + 2 + 4;
constexpr std::size_t kRecordBytes = 4 + 4 + 4 + 1 + 1 + 2 + 2 + 8 + 8;
constexpr std::size_t kTrailerBytes = 8;

constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t ComputeFnv1a64(std::string_view data) noexcept {
    std::uint64_t hash = kFnvOffset;
    for (const char ch : data) {
        hash ^= static_cast<std::uint8_t>(ch);
        hash *= kFnvPrime;
    }
    return hash;
}

void PutU(std::string& out, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        out.push_back(static_cast<char>((value >> (8u * i)) & 0xffu));
    }
}

class ByteReader {
public:
    explicit ByteReader(std::string_view bytes) noexcept
        : m_bytes(bytes) {}

    bool ReadU(std::uint64_t& value, unsigned width) noexcept {
        if (m_bytes.size() - m_pos < width) {
            return false;
        }
        value = 0;
        for (unsigned i = 0; i < width; ++i) {
            value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(m_bytes[m_pos + i]))
                     << (8u * i);
        }
        m_pos += width;
        return true;
    }

    bool ReadI32(std::int32_t& out) noexcept {
        std::uint64_t raw = 0;
        if (!ReadU(raw, 4)) {
            return false;
        }
        out = static_cast<std::int32_t>(static_cast<std::uint32_t>(raw));
        return true;
    }

    bool ReadI16(std::int16_t& out) noexcept {
        std::uint64_t raw = 0;
        if (!ReadU(raw, 2)) {
            return false;
        }
        out = static_cast<std::int16_t>(static_cast<std::uint16_t>(raw));
        return true;
    }

    bool MatchMagic() noexcept {
        if (m_bytes.size() - m_pos < kMagic.size()) {
            return false;
        }
        for (std::size_t i = 0; i < kMagic.size(); ++i) {
            if (m_bytes[m_pos + i] != kMagic[i]) {
                return false;
            }
        }
        m_pos += kMagic.size();
        return true;
    }

    [[nodiscard]] bool done() const noexcept {
        return m_pos == m_bytes.size();
    }

private:
    std::string_view m_bytes;
    std::size_t m_pos = 0;
};

} // namespace

std::string SerializeTraceField(const world::SimulatedTraceField& field) {
    if (field.empty()) {
        return {};
    }
    const auto& cells = field.cells();
    const std::size_t payload_bytes = kHeaderBytes + cells.size() * kRecordBytes;
    if (cells.size() > world::SimulatedTraceField::kMaxCells ||
        payload_bytes + kTrailerBytes > kMaxTraceFieldBytes) {
        return {};
    }
    std::string out;
    out.reserve(payload_bytes + kTrailerBytes);
    out.append(kMagic.data(), kMagic.size());
    PutU(out, kTraceFieldFormatVersion, 2);
    PutU(out, cells.size(), 4);
    for (const auto& [key, cell] : cells) {
        PutU(out, static_cast<std::uint32_t>(key.x), 4);
        PutU(out, static_cast<std::uint32_t>(key.z), 4);
        PutU(out, static_cast<std::uint32_t>(cell.height_mm), 4);
        PutU(out, cell.flags, 1);
        PutU(out, static_cast<std::uint8_t>(cell.actor), 1);
        PutU(out, static_cast<std::uint16_t>(cell.dir_x_milli), 2);
        PutU(out, static_cast<std::uint16_t>(cell.dir_z_milli), 2);
        PutU(out, cell.last_stamp_tick, 8);
        PutU(out, cell.burn_expiry_tick, 8);
    }
    const std::uint64_t checksum = ComputeFnv1a64(out);
    PutU(out, checksum, 8);
    return out;
}

bool DecodeTraceField(std::string_view bytes, world::SimulatedTraceField& out, std::string& error) {
    if (bytes.empty()) {
        out.clear();
        error.clear();
        return true;
    }
    if (bytes.size() > kMaxTraceFieldBytes) {
        error = "trace field: exceeds byte cap";
        return false;
    }
    if (bytes.size() < kHeaderBytes + kTrailerBytes) {
        error = "trace field: truncated header";
        return false;
    }

    ByteReader reader(bytes);
    if (!reader.MatchMagic()) {
        error = "trace field: invalid magic";
        return false;
    }
    std::uint64_t version = 0;
    std::uint64_t count = 0;
    if (!reader.ReadU(version, 2) || !reader.ReadU(count, 4)) {
        error = "trace field: truncated header";
        return false;
    }
    if (version != kTraceFieldFormatVersion) {
        error = "trace field: unsupported format version";
        return false;
    }
    if (count == 0 || count > world::SimulatedTraceField::kMaxCells) {
        error = "trace field: cell count out of bounds";
        return false;
    }
    const std::size_t expected_size =
        kHeaderBytes + static_cast<std::size_t>(count) * kRecordBytes + kTrailerBytes;
    if (bytes.size() != expected_size) {
        error = "trace field: length mismatch";
        return false;
    }

    const std::uint64_t computed_checksum =
        ComputeFnv1a64(bytes.substr(0, bytes.size() - kTrailerBytes));

    world::SimulatedTraceField parsed;
    world::TraceCellKey previous_key{};
    for (std::uint64_t i = 0; i < count; ++i) {
        world::TraceCellKey key{};
        world::SimulatedTraceCell cell{};
        std::uint64_t flags = 0;
        std::uint64_t actor = 0;
        if (!reader.ReadI32(key.x) || !reader.ReadI32(key.z) || !reader.ReadI32(cell.height_mm) ||
            !reader.ReadU(flags, 1) || !reader.ReadU(actor, 1) ||
            !reader.ReadI16(cell.dir_x_milli) || !reader.ReadI16(cell.dir_z_milli) ||
            !reader.ReadU(cell.last_stamp_tick, 8) || !reader.ReadU(cell.burn_expiry_tick, 8)) {
            error = "trace field: truncated cell record";
            return false;
        }
        cell.flags = static_cast<std::uint8_t>(flags);
        cell.actor = static_cast<world::TraceActorKind>(actor);
        cell.revision = 1u;
        if (i != 0 && !(previous_key < key)) {
            error = "trace field: unsorted or duplicate cell key";
            return false;
        }
        if (!world::SimulatedTraceField::valid_key(key) ||
            !world::SimulatedTraceField::valid_cell_state(cell) || !parsed.upsert_cell(key, cell)) {
            error = "trace field: invalid cell state";
            return false;
        }
        previous_key = key;
    }

    std::uint64_t stored_checksum = 0;
    if (!reader.ReadU(stored_checksum, 8) || !reader.done()) {
        error = "trace field: trailing or truncated checksum";
        return false;
    }
    if (stored_checksum != computed_checksum) {
        error = "trace field: checksum mismatch";
        return false;
    }

    out = std::move(parsed);
    error.clear();
    return true;
}

bool ValidateTraceFieldMemberFraming(std::string_view bytes,
                                     std::string& error,
                                     world::SimulatedTraceField* decoded) {
    if (bytes.empty()) {
        error = "trace field: empty member";
        return false;
    }
    world::SimulatedTraceField candidate;
    if (!DecodeTraceField(bytes, candidate, error)) {
        return false;
    }
    if (decoded) {
        *decoded = std::move(candidate);
    }
    return true;
}

bool WriteTraceFieldMember(const std::filesystem::path& save_dir,
                           const std::string& bytes,
                           std::string& error) {
    if (const char* volume_error = PublicationFilesystem::SaveVolumeError(save_dir)) {
        error = volume_error;
        return false;
    }
    if (bytes.size() > kMaxTraceFieldBytes) {
        error = "trace field exceeds the member byte limit";
        return false;
    }
    const std::filesystem::path destination = save_dir / kTraceFieldStatePath;
    std::vector<std::string> errors;
    if (bytes.empty()) {
        if (!WorldSaveService::remove_file_and_staging(destination, &errors)) {
            error = errors.empty() ? "cannot remove stale trace field member" : errors.front();
            return false;
        }
        error.clear();
        return true;
    }
    std::string framing_error;
    if (!ValidateTraceFieldMemberFraming(bytes, framing_error)) {
        error = framing_error;
        return false;
    }
    std::error_code ec;
    PublicationFilesystem::create_directories(destination.parent_path(), ec);
    if (ec) {
        error = "cannot create trace field directory: " + ec.message();
        return false;
    }
    if (!WorldSaveService::write_file_durably(destination, bytes, &errors)) {
        error = errors.empty() ? "cannot publish trace field member" : errors.front();
        return false;
    }
    error.clear();
    return true;
}

bool ReadTraceFieldMember(const std::filesystem::path& save_dir,
                          std::string& bytes,
                          std::string& error) {
    const std::filesystem::path source = save_dir / kTraceFieldStatePath;
    const SavedInputFile input(source);
    if (input.missing()) {
        bytes.clear();
        error.clear();
        return true;
    }
    std::string loaded;
    if (!input.read(loaded, kMaxTraceFieldBytes)) {
        error = "trace field member is not a bounded regular file";
        return false;
    }
    bytes = std::move(loaded);
    error.clear();
    return true;
}

} // namespace Luminumbra::Persistence
