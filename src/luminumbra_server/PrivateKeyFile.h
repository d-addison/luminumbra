#pragma once

// Small files that hold a secret. Only the user that made one can read it, from its first moment.

#include <cstdint>
#include <filesystem>
#include <span>

namespace Luminumbra::Server {

enum class PrivateFileRead {
    Ok,
    Missing,
    // Damaged, not a regular file, a link, or closed to this user. Nothing was changed.
    Unusable,
};
// Reads a file of exactly this size. A file that others can read, such as a copy, is closed to
// them when the file system can do that.
[[nodiscard]] PrivateFileRead ReadPrivateFile(const std::filesystem::path& file,
                                              std::span<std::uint8_t> bytes);

enum class PrivateFileCreate {
    Ok,
    // Another run was faster. Its file is whole.
    Exists,
    Failed,
};
// Never replaces a file. A crash leaves the whole file or none.
[[nodiscard]] PrivateFileCreate CreatePrivateFile(const std::filesystem::path& file,
                                                  std::span<const std::uint8_t> bytes);

} // namespace Luminumbra::Server
