#pragma once

#include "luminumbra_common/core/NativeFileOwner.h"

#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#endif

namespace Luminumbra::TestSupport {

// Compare objects, including directories and hard links, while both identities
// remain pinned. Inspection failures throw so negative assertions cannot pass
// on an unreadable or missing fixture. No file contents or path spellings decide
// identity; Windows CRT stat fields do not identify native extended paths.
// Open spellings as supplied so a normalization assertion has an independent
// oracle. Windows callers supply extended names for paths beyond MAX_PATH.
inline bool SameFileIdentity(const std::filesystem::path& left,
                             const std::filesystem::path& right) {
    const auto inspect = [](const std::filesystem::path& path) {
        // Native APIs consume null-terminated names; never silently compare a prefix.
        if (path.native().find(std::filesystem::path::value_type{}) !=
            std::filesystem::path::string_type::npos)
            throw std::system_error(std::make_error_code(std::errc::invalid_argument));
#if defined(_WIN32)
        Filesystem::NativeFileOwner file(
            ::CreateFileW(path.c_str(),
                          FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS,
                          nullptr));
        if (file.get() == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()), std::system_category());
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(file.get(), &info))
            throw std::system_error(static_cast<int>(::GetLastError()), std::system_category());
        if (info.nFileIndexHigh == 0 && info.nFileIndexLow == 0)
            throw std::runtime_error("Unknown native test file identity");
#else
        Filesystem::NativeFileOwner file(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (file.get() < 0)
            throw std::system_error(errno, std::generic_category());
        struct stat info {};
        if (::fstat(file.get(), &info) != 0)
            throw std::system_error(errno, std::generic_category());
#endif
        return std::pair(std::move(file), info);
    };
    const auto first = inspect(left);
    const auto second = inspect(right);
#if defined(_WIN32)
    return first.second.dwVolumeSerialNumber == second.second.dwVolumeSerialNumber &&
           first.second.nFileIndexHigh == second.second.nFileIndexHigh &&
           first.second.nFileIndexLow == second.second.nFileIndexLow;
#else
    return first.second.st_dev == second.second.st_dev &&
           first.second.st_ino == second.second.st_ino;
#endif
}

} // namespace Luminumbra::TestSupport
