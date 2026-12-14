#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace Luminumbra::Persistence::PublicationFilesystem {
enum class SaveVolume;
void set_save_volume_probe_for_testing(SaveVolume (*probe)(const std::filesystem::path&));
} // namespace Luminumbra::Persistence::PublicationFilesystem

// Injection for deterministic sharing-violation regressions. Install before
// starting threads and disarm after joining them. Read notifications bracket an
// actually open native stream. Publication is called under the exclusive lock,
// immediately before replace/delete; false emulates a failed filesystem call.
// Only tests declare this seam; it is absent from production headers.
namespace Luminumbra::Persistence::detail {
void set_file_read_observer_for_testing(void (*observer)(const std::filesystem::path&, bool));
void set_file_publication_hook_for_testing(bool (*hook)(const std::filesystem::path&, bool));
// Counts only publishers whose nonblocking lock acquisition already failed.
std::size_t waiting_file_publishers_for_testing(const std::filesystem::path& path);
// Shifts the digest clock by this many nanoseconds. Zero (the default) is the real clock;
// a large positive offset maintained from construction makes fresh files count as settled.
void set_written_digest_clock_offset_for_testing(std::int64_t nanoseconds);
} // namespace Luminumbra::Persistence::detail
