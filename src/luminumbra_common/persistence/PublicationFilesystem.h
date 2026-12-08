#pragma once

#include "../core/FilesystemPath.h"

#include <cstdint>
#include <filesystem>
#include <system_error>

namespace Luminumbra::Persistence::PublicationFilesystem {

// All persistence path I/O goes through NativeFilePath: Windows needs extended
// absolute paths independently of process manifests, OS opt-in and STL vendor.
// POSIX receives the original path. Keep conversion errors in error_code APIs;
// never call a filesystem operation on the empty result of a failed conversion.

inline bool create_directories(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::create_directories(native, error);
}

inline bool create_directories(const std::filesystem::path& path) {
    return std::filesystem::create_directories(Filesystem::NativeFilePath(path));
}

inline bool create_directory(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::create_directory(native, error);
}

inline bool create_directory(const std::filesystem::path& path) {
    return std::filesystem::create_directory(Filesystem::NativeFilePath(path));
}

inline bool remove(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::remove(native, error);
}

inline bool remove(const std::filesystem::path& path) {
    return std::filesystem::remove(Filesystem::NativeFilePath(path));
}

inline std::uintmax_t remove_all(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return static_cast<std::uintmax_t>(-1);
    return std::filesystem::remove_all(native, error);
}

inline std::uintmax_t remove_all(const std::filesystem::path& path) {
    return std::filesystem::remove_all(Filesystem::NativeFilePath(path));
}

inline bool exists(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::exists(native, error);
}

inline bool exists(const std::filesystem::path& path) {
    return std::filesystem::exists(Filesystem::NativeFilePath(path));
}

inline bool exists(std::filesystem::file_status status) {
    return std::filesystem::exists(status);
}

inline bool is_directory(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::is_directory(native, error);
}

inline bool is_directory(const std::filesystem::path& path) {
    return std::filesystem::is_directory(Filesystem::NativeFilePath(path));
}

inline bool is_empty(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::is_empty(native, error);
}

inline bool is_empty(const std::filesystem::path& path) {
    return std::filesystem::is_empty(Filesystem::NativeFilePath(path));
}

inline bool is_symlink(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return false;
    return std::filesystem::is_symlink(native, error);
}

inline bool is_symlink(const std::filesystem::path& path) {
    return std::filesystem::is_symlink(Filesystem::NativeFilePath(path));
}

inline std::filesystem::file_status symlink_status(const std::filesystem::path& path,
                                                   std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return std::filesystem::file_status{};
    return std::filesystem::symlink_status(native, error);
}

inline std::filesystem::file_status symlink_status(const std::filesystem::path& path) {
    return std::filesystem::symlink_status(Filesystem::NativeFilePath(path));
}

inline std::uintmax_t hard_link_count(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return static_cast<std::uintmax_t>(-1);
    return std::filesystem::hard_link_count(native, error);
}

inline std::uintmax_t hard_link_count(const std::filesystem::path& path) {
    return std::filesystem::hard_link_count(Filesystem::NativeFilePath(path));
}

inline bool equivalent(const std::filesystem::path& source,
                       const std::filesystem::path& destination,
                       std::error_code& error) {
    const auto native_source = Filesystem::NativeFilePath(source, error);
    if (error)
        return false;
    const auto native_destination = Filesystem::NativeFilePath(destination, error);
    if (error)
        return false;
    return std::filesystem::equivalent(native_source, native_destination, error);
}

inline void create_hard_link(const std::filesystem::path& source,
                             const std::filesystem::path& destination,
                             std::error_code& error) {
    const auto native_source = Filesystem::NativeFilePath(source, error);
    if (error)
        return;
    const auto native_destination = Filesystem::NativeFilePath(destination, error);
    if (error)
        return;
    return std::filesystem::create_hard_link(native_source, native_destination, error);
}

inline bool is_directory(std::filesystem::file_status status) {
    return std::filesystem::is_directory(status);
}

inline bool is_symlink(std::filesystem::file_status status) {
    return std::filesystem::is_symlink(status);
}

inline bool is_regular_file(std::filesystem::file_status status) {
    return std::filesystem::is_regular_file(status);
}

inline std::filesystem::directory_iterator DirectoryEntries(const std::filesystem::path& path,
                                                            std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return {};
    return std::filesystem::directory_iterator(native, error);
}

inline std::filesystem::directory_iterator DirectoryEntries(const std::filesystem::path& path) {
    return std::filesystem::directory_iterator(Filesystem::NativeFilePath(path));
}

// Iterators carry the native prefix on Windows. Reconstruct entries with the
// caller's directory spelling before path comparisons, lock keys or inventories.
// Only the leaf is taken from the iterator; no canonicalization or extra I/O.
inline std::filesystem::path EntryPath(const std::filesystem::path& directory,
                                       const std::filesystem::directory_entry& entry) {
    return directory / entry.path().filename();
}

} // namespace Luminumbra::Persistence::PublicationFilesystem
