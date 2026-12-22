#pragma once

// Simulated trace field persistence codec, standalone member IO and world-hash contributor.
//
// Canonical bytes (little-endian, no padding, no raw floats; exact save member bytes):
//   "TRC1" | u16 version (1) | u32 cell_count | records ascending by (z, x) | u64 FNV-1a
//   record (34 bytes):
//     i32 cell_x | i32 cell_z | i32 height_mm | u8 flags | u8 actor |
//     i16 dir_x_milli | i16 dir_z_milli | u64 last_stamp_tick | u64 burn_expiry_tick
// With zero active trace cells the encoding is EMPTY (zero bytes): no save member is written
// and the authority contributor adds nothing to any composite world hash, keeping existing
// saves and hashes byte-identical where simulated traces are unused.

#include "../fields/SimulatedTraceField.h"
#include "AuthorityContributor.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Luminumbra::Persistence {

// Save member path; allow-listed in SaveTransaction's member_path_allowed.
inline constexpr const char* kTraceFieldStatePath = "chunks/region/trace-field.trc";
inline constexpr std::uint16_t kTraceFieldFormatVersion = 1;
inline constexpr std::size_t kMaxTraceFieldBytes = 8u * 1024u * 1024u;

// Empty string for an empty field; otherwise the canonical TRC1 binary payload.
[[nodiscard]] std::string SerializeTraceField(const world::SimulatedTraceField& field);

// Strict, bounded, transactional decode; `out` changes only on success.
// Empty bytes decode cleanly to an empty field.
[[nodiscard]] bool
DecodeTraceField(std::string_view bytes, world::SimulatedTraceField& out, std::string& error);

// Strict check of a present save member: refuses empty bytes because an empty field
// writes no member file. Optionally returns the decoded field on success.
[[nodiscard]] bool ValidateTraceFieldMemberFraming(std::string_view bytes,
                                                   std::string& error,
                                                   world::SimulatedTraceField* decoded = nullptr);

// Stand-alone member IO routed through PublicationFilesystem, SavedInputFile and durable
// publication. Empty bytes remove a stale member; a missing member reads as empty bytes.
[[nodiscard]] bool WriteTraceFieldMember(const std::filesystem::path& save_dir,
                                         const std::string& bytes,
                                         std::string& error);
[[nodiscard]] bool
ReadTraceFieldMember(const std::filesystem::path& save_dir, std::string& bytes, std::string& error);

// Composite world-hash contributor for simulated trace fields.
// Contributes nothing while empty so legacy hashes stay byte-identical.
class TraceFieldAuthorityContributor final : public IAuthorityStateContributor {
public:
    static constexpr std::string_view kId = "trace_fields";

    [[nodiscard]] std::string_view contributor_id() const noexcept override {
        return kId;
    }
    [[nodiscard]] std::string_view canonical_state() const noexcept override {
        return m_state;
    }
    void Refresh(const world::SimulatedTraceField& field) {
        m_state = SerializeTraceField(field);
    }

private:
    std::string m_state;
};

} // namespace Luminumbra::Persistence
