#pragma once

#include "../core/FilesystemPath.h"
#include "PublicationDirectoryScan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(_WIN32) && !defined(__CYGWIN__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Luminumbra::Persistence::PublicationFilesystem {

enum class SaveVolume {
    Supported,
    ReFS,
    Unsupported,
    Unknown
};

// Returns a diagnostic when the destination cannot support snapshot publication and recovery.
const char* SaveVolumeError(const std::filesystem::path& path);

// All persistence path I/O goes through NativeFilePath: Windows needs extended
// absolute paths independently of process manifests, OS opt-in and STL vendor.
// POSIX receives the original path. Keep conversion errors in error_code APIs;
// never call a filesystem operation on the empty result of a failed conversion.

// Bound actual enumeration calls, including ignored dot entries. An exhausted
// scan is an error, never an apparently empty or successfully completed scan.
inline constexpr std::size_t kDirectoryScanLimit = 1'048'576;

#if defined(_WIN32) && !defined(__CYGWIN__)
// Bypass the MinGW CRT directory stream: passing an extended path to
// std::filesystem does not make that stream's path buffers long-path safe.
// Keep the native spelling on entries, and strip it only through EntryPath.
class DirectoryEntry {
public:
    explicit DirectoryEntry(const std::filesystem::path& directory, const WIN32_FIND_DATAW& data)
        : m_path(directory / data.cFileName)
        , m_attributes(data.dwFileAttributes) {}
    const std::filesystem::path& path() const {
        return m_path;
    }
    bool is_directory() const {
        return (m_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    bool is_symlink() const {
        return (m_attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }
    bool is_regular_file(std::error_code& error) const {
        return std::filesystem::is_regular_file(m_path, error);
    }
    std::uintmax_t file_size(std::error_code& error) const {
        return std::filesystem::file_size(m_path, error);
    }

private:
    std::filesystem::path m_path;
    DWORD m_attributes;
};
#else
using DirectoryEntry = std::filesystem::directory_entry;
#endif

class DirectoryIterator {
public:
    DirectoryIterator() = default;
    DirectoryIterator(const std::filesystem::path& native, std::error_code& error) {
        m_state = std::make_shared<State>(native, error);
        if (error || !m_state->next(error))
            m_state.reset();
    }
    const DirectoryEntry& operator*() const {
        return m_state->current();
    }
    const DirectoryEntry* operator->() const {
        return &m_state->current();
    }
    DirectoryIterator& increment(std::error_code& error) {
        error.clear();
        if (m_state && !m_state->next(error))
            m_state.reset();
        return *this;
    }
    DirectoryIterator& operator++() {
        std::error_code error;
        increment(error);
        if (error)
            throw std::filesystem::filesystem_error("advance publication directory", error);
        return *this;
    }
    bool operator==(const DirectoryIterator& other) const {
        return m_state == other.m_state;
    }
    DirectoryIterator begin() const {
        return *this;
    }
    DirectoryIterator end() const {
        return {};
    }

private:
    struct State {
#if defined(_WIN32) && !defined(__CYGWIN__)
        std::filesystem::path directory;
        WIN32_FIND_DATAW data{};
        HANDLE search = INVALID_HANDLE_VALUE;
        DirectoryEntry entry;
        bool first = true;
        std::size_t remaining = kDirectoryScanLimit;

        State(const std::filesystem::path& native, std::error_code& error)
            : directory(native)
            , entry(native, data) {
            error.clear();
            // Appending the wildcard can itself exceed the extended path bound.
            const auto pattern = Filesystem::NativeFilePath(native / L"*", error);
            if (error)
                return;
            search = ::FindFirstFileW(pattern.c_str(), &data);
            if (search == INVALID_HANDLE_VALUE) {
                const DWORD failure = ::GetLastError();
                // A valid, empty directory may have no matching entries. Verify
                // its type so a missing directory or a regular file still fails.
                if (failure != ERROR_FILE_NOT_FOUND) {
                    error = {static_cast<int>(failure), std::system_category()};
                } else {
                    const DWORD attributes = ::GetFileAttributesW(native.c_str());
                    if (attributes == INVALID_FILE_ATTRIBUTES)
                        error = {static_cast<int>(::GetLastError()), std::system_category()};
                    else if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                        error = {ERROR_DIRECTORY, std::system_category()};
                }
            }
        }
        ~State() {
            if (search != INVALID_HANDLE_VALUE)
                ::FindClose(search);
        }
        State(const State&) = delete;
        State& operator=(const State&) = delete;

        bool next(std::error_code& error) {
            if (search == INVALID_HANDLE_VALUE)
                return false;
            const auto step = Detail::ScanDirectory(remaining, [&] {
                if (!first && !::FindNextFileW(search, &data)) {
                    const DWORD failure = ::GetLastError();
                    if (failure != ERROR_NO_MORE_FILES)
                        error = {static_cast<int>(failure), std::system_category()};
                    return error ? Detail::DirectoryStep::Failed : Detail::DirectoryStep::End;
                }
                first = false;
                const std::wstring_view name(data.cFileName);
                if (name == L"." || name == L"..")
                    return Detail::DirectoryStep::Ignored;
                entry = DirectoryEntry(directory, data);
                return Detail::DirectoryStep::Entry;
            });
            if (step == Detail::DirectoryStep::Exhausted)
                error = std::make_error_code(std::errc::value_too_large);
            return step == Detail::DirectoryStep::Entry;
        }
        const DirectoryEntry& current() const {
            return entry;
        }
#else
        std::filesystem::directory_iterator iterator;
        bool first = true;
        std::size_t remaining = kDirectoryScanLimit;

        State(const std::filesystem::path& native, std::error_code& error)
            : iterator(native, error) {}
        bool next(std::error_code& error) {
            const auto step = Detail::ScanDirectory(remaining, [&] {
                if (!first)
                    iterator.increment(error);
                first = false;
                if (error)
                    return Detail::DirectoryStep::Failed;
                if (iterator == std::filesystem::directory_iterator{})
                    return Detail::DirectoryStep::End;
                return Detail::DirectoryStep::Entry;
            });
            if (step == Detail::DirectoryStep::Exhausted)
                error = std::make_error_code(std::errc::value_too_large);
            return step == Detail::DirectoryStep::Entry;
        }
        const DirectoryEntry& current() const {
            return *iterator;
        }
#endif
    };
    std::shared_ptr<State> m_state;
};

inline DirectoryIterator DirectoryEntries(const std::filesystem::path& path,
                                          std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return {};
    return DirectoryIterator(native, error);
}

inline DirectoryIterator DirectoryEntries(const std::filesystem::path& path) {
    std::error_code error;
    auto entries = DirectoryEntries(path, error);
    if (error)
        throw std::filesystem::filesystem_error("list publication directory", path, error);
    return entries;
}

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

#if defined(_WIN32) && !defined(__CYGWIN__)
namespace Detail {
struct RemovalHandle {
    HANDLE file;
    ~RemovalHandle() {
        if (file != INVALID_HANDLE_VALUE)
            ::CloseHandle(file);
    }
    RemovalHandle(const RemovalHandle&) = delete;
    RemovalHandle& operator=(const RemovalHandle&) = delete;
    explicit RemovalHandle(HANDLE opened)
        : file(opened) {}
};

inline std::filesystem::path BoundDirectoryPath(HANDLE file, std::error_code& error) {
    // Fixed Win32 bound, including the terminator. Heap storage keeps recursive
    // cleanup from retaining a 64 KiB name buffer at each stack level.
    std::wstring name(32768, L'\0');
    const DWORD length = ::GetFinalPathNameByHandleW(
        file, name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED);
    if (length == 0 || length >= name.size()) {
        error = length == 0
                    ? std::error_code(static_cast<int>(::GetLastError()), std::system_category())
                    : std::make_error_code(std::errc::filename_too_long);
        return {};
    }
    name.resize(length);
    return std::filesystem::path(std::move(name));
}

// Cleanup has at most 128 directory levels and kDirectoryScanLimit total nodes.
// No retry on failure: retain the native error and stop. A bound parent denies
// rename/deletion until its children are removed; reparse points are leaves.
inline std::uintmax_t RemoveTree(const std::filesystem::path& native,
                                 std::size_t depth,
                                 std::size_t& remaining,
                                 std::error_code& error) {
    if (depth == 128 || remaining == 0) {
        error = std::make_error_code(std::errc::value_too_large);
        return 0;
    }
    --remaining;
    const RemovalHandle bound(
        ::CreateFileW(native.c_str(),
                      DELETE | FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ,
                      nullptr,
                      OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                      nullptr));
    if (bound.file == INVALID_HANDLE_VALUE) {
        const DWORD failure = ::GetLastError();
        if (failure != ERROR_FILE_NOT_FOUND && failure != ERROR_PATH_NOT_FOUND)
            error = {static_cast<int>(failure), std::system_category()};
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (!::GetFileInformationByHandle(bound.file, &information)) {
        error = {static_cast<int>(::GetLastError()), std::system_category()};
        return 0;
    }
    if (information.nFileIndexHigh == 0 && information.nFileIndexLow == 0) {
        error = std::make_error_code(std::errc::io_error);
        return 0;
    }
    std::uintmax_t removed = 0;
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        // Resolve ancestors through the open handle so a junction alias cannot
        // redirect child lookups. Denying write sharing also prevents installing
        // a reparse point on this directory during traversal.
        const auto directory = BoundDirectoryPath(bound.file, error);
        if (error)
            return removed;
        // Explicitly share DELETE with the bound handle; a FindFirstFile stream
        // need not do so. Only directories require listing access, never payload
        // read access on files. Keep the deletion handle bound while opening and
        // validating the listing handle, and close the listing before deletion.
        const RemovalHandle listing(
            ::CreateFileW(directory.c_str(),
                          FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                          nullptr));
        if (listing.file == INVALID_HANDLE_VALUE) {
            error = {static_cast<int>(::GetLastError()), std::system_category()};
            return removed;
        }
        BY_HANDLE_FILE_INFORMATION listed{};
        if (!::GetFileInformationByHandle(listing.file, &listed)) {
            error = {static_cast<int>(::GetLastError()), std::system_category()};
            return removed;
        }
        if (listed.dwVolumeSerialNumber != information.dwVolumeSerialNumber ||
            listed.nFileIndexHigh != information.nFileIndexHigh ||
            listed.nFileIndexLow != information.nFileIndexLow) {
            error = std::make_error_code(std::errc::state_not_recoverable);
            return removed;
        }
        // Each fixed 1024-byte buffer fits a native 255-unit component plus its
        // record header. Oversized or partial records fail before any name is used.
        alignas(FILE_FULL_DIR_INFO) std::array<std::byte, 1024> buffer{};
        std::size_t offset = buffer.size();
        const auto result = ScanDirectory(remaining, [&] {
            if (offset == buffer.size()) {
                buffer.fill(std::byte{});
                if (!::GetFileInformationByHandleEx(listing.file,
                                                    FileFullDirectoryInfo,
                                                    buffer.data(),
                                                    static_cast<DWORD>(buffer.size()))) {
                    const DWORD failure = ::GetLastError();
                    if (failure == ERROR_NO_MORE_FILES)
                        return DirectoryStep::End;
                    error = {static_cast<int>(failure), std::system_category()};
                    return DirectoryStep::Failed;
                }
                offset = 0;
            }
            constexpr auto header = offsetof(FILE_FULL_DIR_INFO, FileName);
            const auto available = buffer.size() - offset;
            if (available < header) {
                error = std::make_error_code(std::errc::io_error);
                return DirectoryStep::Failed;
            }
            const auto* record =
                reinterpret_cast<const FILE_FULL_DIR_INFO*>(buffer.data() + offset);
            if (!WindowsDirectoryRecordFits(available,
                                            header,
                                            record->FileNameLength,
                                            record->NextEntryOffset,
                                            alignof(FILE_FULL_DIR_INFO))) {
                error = std::make_error_code(std::errc::io_error);
                return DirectoryStep::Failed;
            }
            const std::wstring_view name(record->FileName,
                                         record->FileNameLength / sizeof(wchar_t));
            offset =
                record->NextEntryOffset == 0 ? buffer.size() : offset + record->NextEntryOffset;
            if (name == L"." || name == L"..")
                return DirectoryStep::Ignored;
            if (name.find_first_of(L"\\/:") != std::wstring_view::npos ||
                name.find(L'\0') != std::wstring_view::npos) {
                error = std::make_error_code(std::errc::io_error);
                return DirectoryStep::Failed;
            }
            // The record bound keeps name.size() below 512, so subtraction is
            // safe. Check the complete native path before allocating its copy.
            const std::size_t separator = directory.native().back() == L'\\' ? 0u : 1u;
            if (directory.native().size() > 32767 - separator - name.size()) {
                error = std::make_error_code(std::errc::filename_too_long);
                return DirectoryStep::Failed;
            }
            removed += RemoveTree(directory / name, depth + 1, remaining, error);
            return error ? DirectoryStep::Failed : DirectoryStep::Ignored;
        });
        if (result == DirectoryStep::Exhausted)
            error = std::make_error_code(std::errc::value_too_large);
        if (error)
            return removed;
    }
    FILE_DISPOSITION_INFO disposition{.DeleteFile = TRUE};
    if (!::SetFileInformationByHandle(
            bound.file, FileDispositionInfo, &disposition, sizeof(disposition))) {
        error = {static_cast<int>(::GetLastError()), std::system_category()};
        return removed;
    }
    return removed + 1;
}
} // namespace Detail
#endif

inline std::uintmax_t remove_all(const std::filesystem::path& path, std::error_code& error) {
    const auto native = Filesystem::NativeFilePath(path, error);
    if (error)
        return static_cast<std::uintmax_t>(-1);
#if defined(_WIN32) && !defined(__CYGWIN__)
    std::size_t remaining = kDirectoryScanLimit;
    const auto removed = Detail::RemoveTree(native, 0, remaining, error);
    return error ? static_cast<std::uintmax_t>(-1) : removed;
#else
    return std::filesystem::remove_all(native, error);
#endif
}

inline std::uintmax_t remove_all(const std::filesystem::path& path) {
    std::error_code error;
    const auto removed = PublicationFilesystem::remove_all(path, error);
    if (error)
        throw std::filesystem::filesystem_error("remove publication tree", path, error);
    return removed;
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
    // Preserve file semantics; directories use the same stream as publication scans.
    if (!std::filesystem::is_directory(native, error))
        return error ? false : std::filesystem::is_empty(native, error);
    const auto entries = DirectoryEntries(native, error);
    return !error && entries == DirectoryIterator{};
}

inline bool is_empty(const std::filesystem::path& path) {
    std::error_code error;
    const bool empty = PublicationFilesystem::is_empty(path, error);
    if (error)
        throw std::filesystem::filesystem_error("inspect publication directory", path, error);
    return empty;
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

// Iterators carry the native prefix on Windows. Reconstruct entries with the
// caller's directory spelling before path comparisons, lock keys or inventories.
// Only the leaf is taken from the iterator; no canonicalization or extra I/O.
inline std::filesystem::path EntryPath(const std::filesystem::path& directory,
                                       const DirectoryEntry& entry) {
    return directory / entry.path().filename();
}

} // namespace Luminumbra::Persistence::PublicationFilesystem
