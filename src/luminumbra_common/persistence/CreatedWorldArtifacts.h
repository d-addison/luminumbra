#pragma once

#include "../core/FilesystemPath.h"
#include "DurabilityDiagnostics.h"
#include "ExclusiveRename.h"
#include "PublicationFilesystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <winternl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace Luminumbra::Persistence {

// A transaction records this vacant slot and the expected payload identity before
// a move. The containing directory is already owned and durably journaled.
struct BoundPublicationStage {
    std::filesystem::path directory;
    std::filesystem::path name;
    std::array<std::uint64_t, 3> directory_identity{};
    void (*report)(const char*, const std::filesystem::path&) = nullptr;
};

#if defined(_WIN32)
namespace Detail {
// Flush the supplied bound file and record the attempt in durability diagnostics.
inline bool FlushSavedFile(HANDLE file) {
    ++detail::DurabilityCounters().file_flushes;
    if (detail::SkipDurabilityBarrierForTesting())
        return true;
    return ::FlushFileBuffers(file) != 0;
}

inline DWORD SavedMoveFlags(DWORD flags) {
    if ((flags & MOVEFILE_WRITE_THROUGH) != 0 && detail::SkipDurabilityBarrierForTesting())
        return flags & ~MOVEFILE_WRITE_THROUGH;
    return flags;
}

inline std::error_code WindowsStatusError(NTSTATUS status) {
    using TranslateFunction = ULONG(WINAPI*)(NTSTATUS);
    const auto library = ::GetModuleHandleW(L"ntdll.dll");
    const auto entry = library ? ::GetProcAddress(library, "RtlNtStatusToDosError") : nullptr;
    const auto translate = std::bit_cast<TranslateFunction>(entry);
    return {static_cast<int>(translate ? translate(status) : ERROR_GEN_FAILURE),
            std::system_category()};
}

class WindowsPublicationHandle {
public:
    explicit WindowsPublicationHandle(HANDLE file)
        : m_file(file) {}
    ~WindowsPublicationHandle() {
        if (m_file != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_file);
    }
    WindowsPublicationHandle(const WindowsPublicationHandle&) = delete;
    WindowsPublicationHandle& operator=(const WindowsPublicationHandle&) = delete;
    HANDLE get() const {
        return m_file;
    }
    HANDLE release() {
        return std::exchange(m_file, INVALID_HANDLE_VALUE);
    }
    void reset(HANDLE file = INVALID_HANDLE_VALUE) {
        if (m_file != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_file);
        m_file = file;
    }

private:
    HANDLE m_file;
};

inline std::filesystem::path WindowsPublicationPath(HANDLE file) {
    // The Win32 extended path limit includes the terminating UTF-16 null.
    std::array<wchar_t, 32768> name{};
    const auto length = ::GetFinalPathNameByHandleW(
        file, name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED);
    if (length == 0 || length >= name.size())
        throw std::system_error(
            static_cast<int>(length == 0 ? ::GetLastError() : ERROR_FILENAME_EXCED_RANGE),
            std::system_category(),
            "Could not resolve bound world artifact name");
    return std::filesystem::path(std::wstring(name.data(), length));
}

inline DWORD WindowsVacantPublicationNameError(const std::filesystem::path& destination) {
    const auto occupant = ::CreateFileW(Filesystem::NativeFilePath(destination).c_str(),
                                        FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr);
    if (occupant != INVALID_HANDLE_VALUE) {
        ::CloseHandle(occupant);
        return ERROR_ALREADY_EXISTS;
    }
    const auto error = ::GetLastError();
    return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
}

inline DWORD WindowsPublicationLinkCount(HANDLE file) {
    FILE_STANDARD_INFO info{};
    if (!::GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)))
        throw std::system_error(static_cast<int>(::GetLastError()),
                                std::system_category(),
                                "Could not inspect publication link count");
    if (info.NumberOfLinks == 0)
        throw std::system_error(
            ERROR_INVALID_DATA, std::system_category(), "Unknown publication link count");
    return info.NumberOfLinks;
}

// A legacy disposition keeps a last link delete-pending, and therefore occupied, until every
// handle closes, including retained open-by-ID identity handles. POSIX semantics remove the
// name at once while those handles still pin the object. Volumes without POSIX deletion
// reject the extended class, so they keep the legacy disposition.
inline bool WindowsDisposeLink(HANDLE file) {
    struct DispositionInformationEx {
        DWORD flags;
    };
    // FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS.
    DispositionInformationEx posix{0x1 | 0x2};
    // FILE_INFO_BY_HANDLE_CLASS FileDispositionInfoEx (21).
    if (::SetFileInformationByHandle(
            file, static_cast<FILE_INFO_BY_HANDLE_CLASS>(21), &posix, sizeof(posix)))
        return true;
    const auto error = ::GetLastError();
    if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED &&
        error != ERROR_INVALID_FUNCTION) {
        ::SetLastError(error);
        return false;
    }
    FILE_DISPOSITION_INFO legacy{.DeleteFile = TRUE};
    return ::SetFileInformationByHandle(file, FileDispositionInfo, &legacy, sizeof(legacy)) != 0;
}

// Recovery adds the retired source link through the bound object. Renaming back
// would consume the other owner's destination link. FileLinkInformation requires
// DELETE access, already held by the publication handle; ReplaceIfExists is false.
inline void WindowsRestorePublicationSource(HANDLE file, const std::filesystem::path& source) {
    const auto vacancy = WindowsVacantPublicationNameError(source);
    if (vacancy != ERROR_SUCCESS)
        throw std::system_error(static_cast<int>(vacancy),
                                std::system_category(),
                                "Could not inspect publication recovery name");
    struct LinkInformation {
        BOOLEAN ReplaceIfExists;
        HANDLE RootDirectory;
        ULONG FileNameLength;
        WCHAR FileName[1];
    };
    const auto& win32_name = source.native();
    // Recovery receives the source handle's normalized extended name. Check
    // before copying; replacing the four-unit prefix does not grow the string.
    if (win32_name.size() > 32767 || !win32_name.starts_with(L"\\\\?\\"))
        throw std::system_error(
            ERROR_INVALID_NAME, std::system_category(), "Invalid bound publication recovery name");
    auto name = win32_name;
    // NtSetInformationFile consumes an NT object-manager path, rather than
    // the Win32 spelling accepted by SetFileInformationByHandle.
    name.replace(0, 4, L"\\??\\");
    const auto name_bytes = name.size() * sizeof(wchar_t);
    const auto record_bytes =
        (std::max)(sizeof(LinkInformation), offsetof(LinkInformation, FileName) + name_bytes);
    std::vector<std::byte> storage(record_bytes);
    auto* link = reinterpret_cast<LinkInformation*>(storage.data());
    link->ReplaceIfExists = FALSE;
    link->RootDirectory = nullptr;
    link->FileNameLength = static_cast<ULONG>(name_bytes);
    std::memcpy(link->FileName, name.data(), name_bytes);
    using LinkFunction =
        NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    const auto library = ::GetModuleHandleW(L"ntdll.dll");
    const FARPROC entry = library ? ::GetProcAddress(library, "NtSetInformationFile") : nullptr;
    const auto set_information = std::bit_cast<LinkFunction>(entry);
    if (!set_information)
        throw std::system_error(ERROR_NOT_SUPPORTED,
                                std::system_category(),
                                "Publication source recovery is unavailable");
    IO_STATUS_BLOCK status{};
    // Native FILE_INFORMATION_CLASS FileLinkInformation (11).
    const auto result = set_information(file,
                                        &status,
                                        link,
                                        static_cast<ULONG>(record_bytes),
                                        static_cast<FILE_INFORMATION_CLASS>(11));
    if (result < 0)
        throw std::filesystem::filesystem_error(
            "Could not restore publication source link; destination retained",
            source,
            WindowsStatusError(result));
}

// A failed recovery may leave a link created by this operation. Only a verified
// two-link state can enter the journal for a later identity-checked rollback.
class WindowsPublicationRecoveryError : public std::system_error {
public:
    WindowsPublicationRecoveryError(const std::string& message, bool verified_link)
        : std::system_error(ERROR_CANNOT_MAKE, std::system_category(), message)
        , m_verified_link(verified_link) {}
    bool verified_link() const {
        return m_verified_link;
    }

private:
    bool m_verified_link;
};

// Takes ownership of the source handle, opened with DELETE access and without
// FILE_SHARE_DELETE. Parents and the source name remain bound while the hard
// link is created. CreateHardLinkW atomically refuses ANY occupied destination,
// including another link to this file; a vacancy probe is only an early refusal.
// Unsupported filesystems (including FAT/exFAT and some network shares) fail
// closed with the native error. There is deliberately no rename fallback.
inline HANDLE WindowsPublishWithoutReplacement(HANDLE file,
                                               const std::filesystem::path& source,
                                               const std::filesystem::path& destination,
                                               DWORD access,
                                               const BoundPublicationStage* stage = nullptr) {
    WindowsPublicationHandle original(file);
    // Data access registers denied delete sharing for both directory names.
    // Write sharing permits link creation, source retirement and recovery below.
    const WindowsPublicationHandle parent(
        ::CreateFileW(destination.parent_path().empty()
                          ? L"."
                          : Filesystem::NativeFilePath(destination.parent_path()).c_str(),
                      FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                      nullptr,
                      OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                      nullptr));
    if (parent.get() == INVALID_HANDLE_VALUE)
        throw std::system_error(static_cast<int>(::GetLastError()),
                                std::system_category(),
                                "Could not bind publication destination parent");
    const WindowsPublicationHandle source_parent(::CreateFileW(
        source.parent_path().empty() ? L"."
                                     : Filesystem::NativeFilePath(source.parent_path()).c_str(),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (source_parent.get() == INVALID_HANDLE_VALUE)
        throw std::system_error(static_cast<int>(::GetLastError()),
                                std::system_category(),
                                "Could not bind publication parents");
    auto bound_destination = WindowsPublicationPath(parent.get()) / destination.filename();
    bound_destination.make_preferred();
    const auto original_name = WindowsPublicationPath(original.get());
    // Both Win32 names are bounded before passing them to the link operation.
    if (bound_destination.native().size() > 32767)
        throw std::system_error(ERROR_FILENAME_EXCED_RANGE,
                                std::system_category(),
                                "World artifact destination is too long");
    const auto vacancy = WindowsVacantPublicationNameError(bound_destination);
    if (vacancy != ERROR_SUCCESS)
        throw std::system_error(static_cast<int>(vacancy),
                                std::system_category(),
                                "Refusing an occupied or unreadable publication name");
    if (WindowsPublicationLinkCount(original.get()) != 1)
        throw std::system_error(
            ERROR_ALREADY_EXISTS, std::system_category(), "Refusing an aliased publication source");
    if (!::CreateHardLinkW(Filesystem::NativeFilePath(bound_destination).c_str(),
                           Filesystem::NativeFilePath(original_name).c_str(),
                           nullptr))
        throw std::system_error(
            static_cast<int>(::GetLastError()),
            std::system_category(),
            "Exclusive world publication requires supported same-volume hard links");

    if (stage && stage->report)
        stage->report("crash-publication-linked", destination);
    // The source's denied delete sharing protects the newly created link until
    // it is opened. This handle names that link, rather than the source link.
    // It cannot request DELETE while the original denies delete sharing.
    WindowsPublicationHandle linked(
        ::CreateFileW(Filesystem::NativeFilePath(bound_destination).c_str(),
                      access & ~static_cast<DWORD>(DELETE),
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr,
                      OPEN_EXISTING,
                      FILE_FLAG_OPEN_REPARSE_POINT,
                      nullptr));
    const auto binding_error =
        linked.get() == INVALID_HANDLE_VALUE ? ::GetLastError() : ERROR_SUCCESS;
    bool source_retired = false;
    bool linked_deletable = false;
    bool verified_link = false;
    try {
        if (WindowsPublicationLinkCount(original.get()) != 2)
            throw std::system_error(ERROR_INVALID_DATA,
                                    std::system_category(),
                                    "Could not verify created publication link count");
        verified_link = true;
        if (linked.get() == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(binding_error),
                                    std::system_category(),
                                    "Could not bind created publication link");
        BY_HANDLE_FILE_INFORMATION retained_info{};
        BY_HANDLE_FILE_INFORMATION published_info{};
        if (!::GetFileInformationByHandle(original.get(), &retained_info) ||
            !::GetFileInformationByHandle(linked.get(), &published_info))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not inspect published world artifact identity");
        if ((retained_info.nFileIndexHigh == 0 && retained_info.nFileIndexLow == 0) ||
            ((retained_info.dwFileAttributes | published_info.dwFileAttributes) &
             FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            retained_info.dwVolumeSerialNumber != published_info.dwVolumeSerialNumber ||
            retained_info.nFileIndexHigh != published_info.nFileIndexHigh ||
            retained_info.nFileIndexLow != published_info.nFileIndexLow)
            throw std::system_error(ERROR_INVALID_DATA,
                                    std::system_category(),
                                    "Published world artifact changed identity");
        FILE_DISPOSITION_INFO disposition{.DeleteFile = TRUE};
        if (!::SetFileInformationByHandle(
                original.get(), FileDispositionInfo, &disposition, sizeof(disposition)))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not retire publication source link");
        // Disposition takes effect on close. Open-by-ID journal handles retain
        // identity without keeping this named source link alive.
        original.reset();
        source_retired = true;
        if (stage && stage->report)
            stage->report("crash-publication-source-retired", destination);
        const auto deleting = ::ReOpenFile(
            linked.get(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_FLAG_OPEN_REPARSE_POINT);
        if (deleting == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not retain created publication link for cleanup");
        linked.reset(deleting);
        linked_deletable = true;
        if (WindowsPublicationLinkCount(linked.get()) != 1)
            throw std::system_error(ERROR_INVALID_DATA,
                                    std::system_category(),
                                    "Could not verify retired publication source link count");
        if (WindowsPublicationPath(linked.get()) != bound_destination)
            throw std::system_error(ERROR_INVALID_DATA,
                                    std::system_category(),
                                    "Could not confirm world artifact publication name");
        const auto retirement_error = WindowsVacantPublicationNameError(original_name);
        if (retirement_error != ERROR_SUCCESS)
            throw std::system_error(static_cast<int>(retirement_error),
                                    std::system_category(),
                                    "Could not confirm world artifact source retirement");
        return linked.release();
    } catch (const std::exception& error) {
        // Roll back only the alias created by the successful link call. Keep a
        // bound destination handle across source close; reopening that handle
        // never looks up a replacement destination. If retirement completed,
        // first restore the source without replacing any new source occupant.
        try {
            if (linked.get() == INVALID_HANDLE_VALUE) {
                // Retry binding only for rollback while the original still
                // denies deletion of every alias. Never remove by pathname.
                linked.reset(::CreateFileW(Filesystem::NativeFilePath(bound_destination).c_str(),
                                           FILE_READ_ATTRIBUTES,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr,
                                           OPEN_EXISTING,
                                           FILE_FLAG_OPEN_REPARSE_POINT,
                                           nullptr));
                if (linked.get() == INVALID_HANDLE_VALUE)
                    throw std::runtime_error("Created publication link could not be bound");
            }
            original.reset();
            if (!linked_deletable) {
                const auto deleting = ::ReOpenFile(linked.get(),
                                                   DELETE | FILE_READ_ATTRIBUTES,
                                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                   FILE_FLAG_OPEN_REPARSE_POINT);
                if (deleting == INVALID_HANDLE_VALUE)
                    throw std::system_error(
                        static_cast<int>(::GetLastError()),
                        std::system_category(),
                        "Could not reopen created publication link for rollback");
                linked.reset(deleting);
            }
            if (source_retired) {
                WindowsRestorePublicationSource(linked.get(), original_name);
                if (WindowsPublicationLinkCount(linked.get()) != 2)
                    throw std::runtime_error("Publication source recovery is unverified");
            }
            FILE_DISPOSITION_INFO disposition{.DeleteFile = TRUE};
            if (!::SetFileInformationByHandle(
                    linked.get(), FileDispositionInfo, &disposition, sizeof(disposition)))
                throw std::system_error(static_cast<int>(::GetLastError()),
                                        std::system_category(),
                                        "Could not retire created publication link");
        } catch (const std::exception& recovery_error) {
            throw WindowsPublicationRecoveryError(
                std::string(error.what()) + "; created destination retained for recovery: " +
                    Filesystem::GenericUtf8PathString(bound_destination) + "; " +
                    recovery_error.what(),
                verified_link);
        }
        throw;
    }
}

} // namespace Detail
#endif

// A journal for one exclusively created save. Writers reserve vacant names
// before publishing, including temporary files; absent names need no cleanup.
// Loading never populates this in-memory journal; process crashes retain files
// for inspection, not automatic ownership recovery. Call rollback after
// draining all readers/writers, or release after entry succeeds. Destruction never deletes.
class CreatedWorldArtifacts {
public:
    CreatedWorldArtifacts() = default;
    CreatedWorldArtifacts(const CreatedWorldArtifacts&) = delete;
    CreatedWorldArtifacts& operator=(const CreatedWorldArtifacts&) = delete;

    void create_root(const std::filesystem::path& path) {
        if (m_count != 0)
            throw std::runtime_error("A new world still has uncommitted artifacts.");
        auto root = artifact_path(path);
        Artifact artifact{
            .path = std::move(root), .directory = true, .identity = {}, .retained = {}};
        if (PublicationFilesystem::exists(PublicationFilesystem::symlink_status(artifact.path)))
            throw std::runtime_error("Refusing to reuse an existing world save directory.");
        create_owned_directory(std::move(artifact));
    }

    // Bind a pre-existing save directory while owning only subsequently created
    // files. Rollback verifies this directory's identity but never removes it
    // or requires unrelated contents to belong to this journal.
    void bind_existing_root(const std::filesystem::path& path) {
        if (m_count != 0)
            throw std::runtime_error("A world artifact journal is already active.");
        const auto root = Filesystem::CanonicalPath(path);
#if defined(_WIN32)
        ScopedFile file(::CreateFileW(Filesystem::NativeFilePath(root).c_str(),
                                      FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                      nullptr));
        BY_HANDLE_FILE_INFORMATION information{};
        if (file.get() == INVALID_HANDLE_VALUE ||
            !::GetFileInformationByHandle(file.get(), &information) ||
            (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            throw std::runtime_error("Could not bind save directory.");
#else
        ScopedFile file(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (file.get() < 0)
            throw std::runtime_error("Could not bind save directory.");
#endif
        const auto identity = identity_from(file.get());
        m_artifacts[0] = {
            .path = root, .directory = true, .identity = identity, .retained = std::move(file)};
        m_count = 1;
        m_borrowed_root = true;
    }

    // As above, but refuse unless the directory opened here is the object the caller
    // already holds, so a directory swapped in at the same pathname is never bound.
    // The layout is {device, inode, 0} on POSIX and {volume, index high, index low} on
    // Windows, as in SavedInputFile::identity. The journal is left empty on mismatch.
    void bind_existing_root(const std::filesystem::path& path,
                            const std::array<std::uint64_t, 3>& expected_identity) {
        bind_existing_root(path);
        const auto& identity = m_artifacts[0].identity;
        if (!identity) {
            release();
            throw std::runtime_error("Could not identify the bound save directory.");
        }
        const auto& bound = *identity;
#if defined(_WIN32)
        const std::array<std::uint64_t, 3> actual{bound.volume, bound.file_high, bound.file_low};
#else
        const std::array<std::uint64_t, 3> actual{
            static_cast<std::uint64_t>(bound.device), static_cast<std::uint64_t>(bound.inode), 0};
#endif
        if (actual != expected_identity) {
            release();
            throw std::runtime_error("Save directory is not the retained directory.");
        }
    }

    void create_directory(const std::filesystem::path& path) {
        create_owned_directory(vacant_artifact(path, true));
    }

    void reserve_file(const std::filesystem::path& path) {
        auto artifact = vacant_artifact(path, false);
        m_artifacts[m_count++] = std::move(artifact);
    }

#if defined(_WIN32)
    using NativeFile = HANDLE;
#else
    using NativeFile = int;
#endif

    // The caller closes this retained handle. On Windows it is opened by
    // file ID so retaining the object does not delay retirement of a named link.
    static NativeFile retain_file_identity(NativeFile file) {
        return duplicate_file(file).release();
    }

    // Delete only the object already bound by the caller. POSIX quarantines and checks the
    // moved object before unlink; Windows disposition acts on the verified native handle.
    static void remove_bound_entry(const std::filesystem::path& path,
                                   NativeFile file,
                                   bool directory,
                                   const BoundPublicationStage* stage = nullptr) {
        CreatedWorldArtifacts bound;
        Artifact artifact{.path = artifact_path(path),
                          .directory = directory,
                          .identity = identity_from(file),
                          .retained = duplicate_file(file)};
        bound.bind_existing_root(artifact.path.parent_path());
        bound.remove_owned(artifact, stage);
    }

    // Publish the caller's bound source only into a vacant destination. Parents and source
    // identity are checked by the same platform implementation as initial creation.
    static void publish_bound_file(const std::filesystem::path& source,
                                   const std::filesystem::path& destination,
                                   NativeFile file,
                                   const BoundPublicationStage* stage = nullptr) {
        CreatedWorldArtifacts bound;
        Artifact from{.path = artifact_path(source),
                      .directory = false,
                      .identity = identity_from(file),
                      .retained = duplicate_file(file)};
        Artifact to{
            .path = artifact_path(destination), .directory = false, .identity = {}, .retained = {}};
        bound.bind_existing_root(from.path.parent_path());
        if (to.path.parent_path() != from.path.parent_path()) {
            CreatedWorldArtifacts parent;
            parent.bind_existing_root(to.path.parent_path());
            bound.m_artifacts[bound.m_count++] = std::move(parent.m_artifacts[0]);
            parent.m_count = 0;
        }
        if (!validate(from) ||
            PublicationFilesystem::exists(PublicationFilesystem::symlink_status(to.path)))
            throw std::runtime_error("Publication source or vacant destination changed.");
#if defined(_WIN32)
        bound.publish_windows(from, to, stage);
#else
        bound.publish_posix(from, to, stage);
#endif
    }

    // Called immediately after exclusive creation, while the writer still owns
    // the native handle. Retain the object until release or completed removal
    // so an unlinked object's identity cannot be recycled. Windows writers
    // must allow read/write/delete sharing for publication and rollback.
    void file_created(const std::filesystem::path& path, NativeFile file) {
        auto& artifact = find_artifact(path);
        if (artifact.directory || artifact.identity)
            throw std::runtime_error("Invalid world file creation record.");
        artifact.retained = duplicate_file(file);
        artifact.identity = identity_from(artifact.retained.get());
    }

    // Register an already-created file still owned by a scoped staging writer.
    // Retain its creating identity and verify the name before recording it;
    // failure leaves cleanup with that writer, never adopts a replacement.
    void record_staged_file(const std::filesystem::path& path, NativeFile file) {
        auto artifact = untracked_artifact(path, false);
        artifact.retained = duplicate_file(file);
        artifact.identity = identity_from(artifact.retained.get());
        if (!validate(artifact))
            throw std::runtime_error("Staged world artifact disappeared before registration.");
        m_artifacts[m_count++] = std::move(artifact);
    }

    // The scoped writer has removed this name through a verified native handle
    // and still retains the object. Release this name's journal reference before
    // its last handle closes, so Windows completes deletion before rollback.
    // Published aliases keep their separate journal records.
    void forget_removed_staged_file(const std::filesystem::path& path, NativeFile file) {
        auto& artifact = find_artifact(path);
        if (artifact.directory || !artifact.identity || identity_from(file) != *artifact.identity)
            throw std::runtime_error("Invalid removed staging artifact identity.");
        artifact.retained = ScopedFile{};
        artifact.identity.reset();
    }

    // Retain the source before exclusive publication. Claim the destination
    // only after exclusive publication succeeds, before any caller's directory
    // flush. Even a racing hard link to the source remains unowned on refusal.
    void publish_file(const std::filesystem::path& temp, const std::filesystem::path& destination) {
        const auto& source = find_artifact(temp);
        auto& target = find_artifact(destination);
        validate_parents(source);
        validate_parents(target);
        if (!validate(source) || !source.identity || target.directory || target.identity ||
            PublicationFilesystem::exists(PublicationFilesystem::symlink_status(target.path)))
            throw std::runtime_error("Refusing to replace a world artifact destination.");
        target.retained = duplicate_file(source.retained.get());
#if defined(_WIN32)
        publish_windows(source, target);
#else
        publish_posix(source, target);
#endif
        target.identity = source.identity;
    }

    // Exclusively create a file and record its identity before the first byte.
    // Callers requiring durable publication use WorldSaveService.
    void write_file(const std::filesystem::path& path, const std::string& bytes) {
        reserve_file(path);
#if defined(_WIN32)
        ScopedFile native(::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                        GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr));
        if (native.get() == INVALID_HANDLE_VALUE) {
            abandon_file_reservation();
            throw std::runtime_error("Could not exclusively create world artifact: " +
                                     Filesystem::GenericUtf8PathString(path));
        }
        file_created(path, native.get());
        const auto descriptor =
            ::_open_osfhandle(reinterpret_cast<intptr_t>(native.get()), _O_BINARY | _O_WRONLY);
        if (descriptor < 0)
            throw std::runtime_error("Could not open world artifact stream.");
        native.release(); // The CRT descriptor now owns the creating handle.
        auto* file = ::_fdopen(descriptor, "wb");
        if (!file) {
            ::_close(descriptor);
            throw std::runtime_error("Could not open world artifact stream.");
        }
#else
        auto* file = std::fopen(path.c_str(), "wbx");
#endif
        if (!file) {
            abandon_file_reservation();
            throw std::runtime_error("Could not exclusively create world artifact: " +
                                     Filesystem::GenericUtf8PathString(path));
        }
        bool written = false;
        try {
#if !defined(_WIN32)
            file_created(path, ::fileno(file));
#endif
            written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
        } catch (...) {
            std::fclose(file);
            throw;
        }
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed)
            throw std::runtime_error("Could not write world artifact: " +
                                     Filesystem::GenericUtf8PathString(path));
    }

    // Only for a failed exclusive file-create operation, which created nothing.
    void abandon_file_reservation() {
        if (m_count > 1 && !m_artifacts[m_count - 1].directory) {
            m_artifacts[--m_count] = Artifact{};
        }
    }

    void release() {
        for (std::size_t index = 0; index < m_count; ++index)
            m_artifacts[index] = Artifact{};
        m_count = 0;
        m_borrowed_root = false;
    }

    struct OwnedFile {
        std::filesystem::path path;
        std::array<std::uint64_t, 3> identity{};
    };

    // Complete the admitted snapshot subset as one batch while its v5 journal
    // still exists. Non-admitted entries stay owned by this registry's
    // separate creation policy, including their retained identity handles.
    // Child admission and owned-file selection are separate: selecting a snapshot
    // name must never admit an untracked child with that name.
    template<typename Admit, typename Select, typename Complete>
    void complete_files(const std::filesystem::path& control_directory,
                        Admit&& admitted,
                        Select&& selected,
                        Complete&& complete) {
        // The caller has validated the control directory's closed inventory.
        // Keep the registry's refusal of every other untracked child before
        // changing any namespace, including siblings of an admitted member.
        for (std::size_t index = 0; index < m_count; ++index) {
            const auto& artifact = m_artifacts[index];
            if (!validate(artifact))
                continue;
            validate_parents(artifact);
            if (artifact.directory && !(m_borrowed_root && index == 0)) {
                for (const auto& child : PublicationFilesystem::DirectoryEntries(artifact.path)) {
                    const auto child_path = PublicationFilesystem::EntryPath(artifact.path, child);
                    if (!tracked(child_path) && child_path != control_directory &&
                        !admitted(child_path))
                        throw std::runtime_error("Untracked world artifact: " +
                                                 Filesystem::GenericUtf8PathString(child_path));
                }
            }
        }
        std::vector<OwnedFile> files;
        files.reserve(m_count); // Bounded by kCreationArtifactCapacity.
        for (std::size_t index = 0; index < m_count; ++index) {
            const auto& artifact = m_artifacts[index];
            if (artifact.directory || !artifact.identity || !selected(artifact.path))
                continue;
            validate_parents(artifact);
            validate(artifact); // Missing is retryable; a foreign occupant refuses.
#if defined(_WIN32)
            const auto identity = std::array<std::uint64_t, 3>{artifact.identity->volume,
                                                               artifact.identity->file_high,
                                                               artifact.identity->file_low};
#else
            const auto identity =
                std::array<std::uint64_t, 3>{static_cast<std::uint64_t>(artifact.identity->device),
                                             static_cast<std::uint64_t>(artifact.identity->inode),
                                             0};
#endif
            files.push_back({.path = artifact.path, .identity = identity});
        }
#if defined(_WIN32)
        // A retained Windows handle can defer a delete disposition. Release only
        // admitted handles before completion; POSIX keeps every object pinned.
        for (const auto& file : files)
            find_artifact(file.path).retained = ScopedFile{};
#endif
        if (!complete(files))
            throw std::runtime_error("Could not complete created snapshot file removal.");
        for (const auto& file : files) {
            auto& artifact = find_artifact(file.path);
            artifact.retained = ScopedFile{};
            artifact.identity.reset();
        }
    }

    // Preflight the entire journal and every owned directory before deleting
    // anything. Never follow symlinks, adopt unknown entries, or remove trees.
    // Keep the journal on failure so its diagnostics and retry remain possible.
    // The never-committed world's empty save root, chunks and chunks/region
    // directories hold no committed state and are outside the receipt inventory.
    // Snapshot files complete through complete_files before the journal retires;
    // the registry keeps the remaining identities until this cleanup succeeds.
    std::string rollback() {
        if (m_count == 0)
            return {};
        try {
            const auto& root = m_artifacts[0].path;
            if (Filesystem::CanonicalPath(root.parent_path()) != root.parent_path())
                throw std::runtime_error("The save parent changed during world entry.");
            for (std::size_t index = 0; index < m_count; ++index) {
                const auto& artifact = m_artifacts[index];
                if (!validate(artifact))
                    continue;
                validate_parents(artifact);
                if (artifact.directory && !(m_borrowed_root && index == 0)) {
                    for (const auto& child :
                         PublicationFilesystem::DirectoryEntries(artifact.path)) {
                        const auto child_path =
                            PublicationFilesystem::EntryPath(artifact.path, child);
                        if (!tracked(child_path))
                            throw std::runtime_error("Untracked world artifact: " +
                                                     Filesystem::GenericUtf8PathString(child_path));
                    }
                }
            }
            for (std::size_t index = m_count; index != 0; --index) {
                auto& artifact = m_artifacts[index - 1];
                // Recheck the root and every owning directory as well as the
                // object immediately before removal, not only at preflight.
                validate_parents(artifact);
                if (validate(artifact) && !(m_borrowed_root && index == 1))
                    remove_owned(artifact);
                // Windows completes deletion when the last handle closes,
                // before removing the owning directory. Forget the removed
                // identity too: a retry must refuse any later occupant.
                artifact.retained = ScopedFile{};
                artifact.identity.reset();
            }
            release();
            return {};
        } catch (const std::exception& error) {
            return "Could not roll back the new world: " + std::string(error.what());
        }
    }

private:
    struct Identity {
#if defined(_WIN32)
        DWORD volume = 0;
        DWORD file_high = 0;
        DWORD file_low = 0;
#else
        dev_t device = 0;
        ino_t inode = 0;
#endif
        bool operator==(const Identity&) const = default;
    };

    static Identity identity_from(NativeFile file) {
#if defined(_WIN32)
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(file, &info))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not identify world artifact");
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            throw std::runtime_error("Refusing a reparse point world artifact.");
        if (info.nFileIndexHigh == 0 && info.nFileIndexLow == 0)
            throw std::runtime_error("Unknown world artifact identity.");
        return {.volume = info.dwVolumeSerialNumber,
                .file_high = info.nFileIndexHigh,
                .file_low = info.nFileIndexLow};
#else
        struct stat info {};
        if (::fstat(file, &info) != 0)
            throw std::system_error(
                errno, std::generic_category(), "Could not identify world artifact");
        if (info.st_ino == 0)
            throw std::runtime_error("Unknown world artifact identity.");
        return {.device = info.st_dev, .inode = info.st_ino};
#endif
    }

    static Identity identity_at(const std::filesystem::path& path) {
#if defined(_WIN32)
        const auto file = ::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                        FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not inspect world artifact");
        try {
            const auto identity = identity_from(file);
            ::CloseHandle(file);
            return identity;
        } catch (...) {
            ::CloseHandle(file);
            throw;
        }
#else
        struct stat info {};
        if (::lstat(path.c_str(), &info) != 0)
            throw std::system_error(
                errno, std::generic_category(), "Could not inspect world artifact");
        return {.device = info.st_dev, .inode = info.st_ino};
#endif
    }

    class ScopedFile {
    public:
        ScopedFile() = default;
        explicit ScopedFile(NativeFile native_file)
            : m_file(native_file) {}
        ~ScopedFile() {
#if defined(_WIN32)
            if (m_file != INVALID_HANDLE_VALUE)
                ::CloseHandle(m_file);
#else
            if (m_file >= 0)
                ::close(m_file);
#endif
        }
        ScopedFile(const ScopedFile&) = delete;
        ScopedFile& operator=(const ScopedFile&) = delete;
        ScopedFile(ScopedFile&& other) noexcept
            : m_file(other.release()) {}
        ScopedFile& operator=(ScopedFile&& other) noexcept {
            if (this != &other) {
                ScopedFile previous(other.release());
                std::swap(m_file, previous.m_file);
            }
            return *this;
        }
        NativeFile get() const {
            return m_file;
        }
        NativeFile release() {
            return std::exchange(m_file, kInvalidFile);
        }

    private:
#if defined(_WIN32)
        static inline const NativeFile kInvalidFile = INVALID_HANDLE_VALUE;
#else
        static constexpr NativeFile kInvalidFile = -1;
#endif
        NativeFile m_file = kInvalidFile;
    };

    struct Artifact {
        std::filesystem::path path;
        bool directory = false;
        std::optional<Identity> identity{};
        ScopedFile retained{};
    };

    static ScopedFile duplicate_file(NativeFile file) {
#if defined(_WIN32)
        // Open by ID to retain the object independently of its directory entry.
        // In particular, never keep the named directory-creation handle alive:
        // delete sharing alone does not permit moving its open descendants.
        FILE_ID_INFO identity{};
        if (!::GetFileInformationByHandleEx(file, FileIdInfo, &identity, sizeof(identity)))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not inspect world artifact for retention");
        if (std::all_of(std::begin(identity.FileId.Identifier),
                        std::end(identity.FileId.Identifier),
                        [](BYTE value) { return value == 0; }))
            throw std::runtime_error("Unknown world artifact retention identity.");
        // GetFinalPathNameByHandle with VOLUME_NAME_GUID supplies the volume
        // device name, independent of drive letters, mount points and 8.3 names.
        // Open that device explicitly: OpenFileById receives a volume handle.
        // The fixed buffer includes the Win32 path limit's terminating null.
        std::array<wchar_t, 32768> volume_name{};
        const auto length = ::GetFinalPathNameByHandleW(file,
                                                        volume_name.data(),
                                                        static_cast<DWORD>(volume_name.size()),
                                                        VOLUME_NAME_GUID | FILE_NAME_NORMALIZED);
        if (length == 0 || length >= volume_name.size())
            throw std::system_error(
                static_cast<int>(length == 0 ? ::GetLastError() : ERROR_FILENAME_EXCED_RANGE),
                std::system_category(),
                "Could not resolve world artifact volume");
        std::wstring volume_path(volume_name.data(), length);
        const auto separator = volume_path.find(L'\\', 4);
        if (!volume_path.starts_with(L"\\\\?\\Volume{") || separator == std::wstring::npos)
            throw std::runtime_error("Unknown world artifact volume name.");
        volume_path.resize(separator); // CreateFile opens a volume without a trailing slash.
        const ScopedFile volume(
            ::CreateFileW(Filesystem::NativeFilePath(volume_path).c_str(),
                          0,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          0,
                          nullptr));
        if (volume.get() == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not open world artifact volume");
        FILE_ID_DESCRIPTOR descriptor{};
        descriptor.dwSize = sizeof(descriptor);
        descriptor.Type = ExtendedFileIdType;
        descriptor.ExtendedFileId = identity.FileId;
        const auto retained = ::OpenFileById(volume.get(),
                                             &descriptor,
                                             FILE_READ_ATTRIBUTES,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             nullptr,
                                             FILE_FLAG_BACKUP_SEMANTICS);
        if (retained == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not retain world artifact");
#else
        const auto retained = ::fcntl(file, F_DUPFD_CLOEXEC, 0);
        if (retained < 0)
            throw std::system_error(
                errno, std::generic_category(), "Could not retain world artifact");
#endif
        return ScopedFile(retained);
    }

#if defined(_WIN32)
    static std::filesystem::path handle_path(NativeFile file) {
        return Detail::WindowsPublicationPath(file);
    }

    ScopedFile bind_publication_parent(const std::filesystem::path& path) {
        // Pin this name with data access, while allowing publication's child writes.
        ScopedFile parent(::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr));
        if (parent.get() == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not bind publication directory");
        if (identity_from(parent.get()) != find_artifact(path).identity)
            throw std::runtime_error("World artifact publication directory changed identity.");
        return parent;
    }

    void publish_windows(const Artifact& source,
                         Artifact& target,
                         const BoundPublicationStage* stage = nullptr) {
        const auto parent = bind_publication_parent(target.path.parent_path());
        // Keep both named parents fixed until publication and name inspection
        // complete, including when the reserved source is in another directory.
        const auto source_parent = bind_publication_parent(source.path.parent_path());
        // Use the handle's normalized, extended Win32 name. The caller may
        // supply forward slashes or an 8.3 ancestor. Resolve the bound names and
        // preserve UTF-16 throughout.
        auto destination = handle_path(parent.get()) / target.path.filename();
        destination.make_preferred();
        ScopedFile bound(::CreateFileW(Filesystem::NativeFilePath(source.path).c_str(),
                                       GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr,
                                       OPEN_EXISTING,
                                       FILE_FLAG_OPEN_REPARSE_POINT,
                                       nullptr));
        if (bound.get() == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not bind world artifact for publication");
        if (identity_from(bound.get()) != source.identity)
            throw std::runtime_error("World artifact changed identity: " +
                                     Filesystem::GenericUtf8PathString(source.path));
        try {
            const ScopedFile published(Detail::WindowsPublishWithoutReplacement(
                bound.release(),
                source.path,
                destination,
                GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE,
                stage));
            target.identity = source.identity;
            if (!Detail::FlushSavedFile(published.get()))
                throw std::system_error(static_cast<int>(::GetLastError()),
                                        std::system_category(),
                                        "Could not flush published world artifact");
        } catch (const Detail::WindowsPublicationRecoveryError& error) {
            // A verified alias created by this call is safe to retain for
            // rollback even when source retirement or recovery failed. This
            // records cleanup ownership, never a successful publication.
            if (error.verified_link())
                target.identity = source.identity;
            throw;
        }
    }
#endif

#if !defined(_WIN32)
    void publish_posix(const Artifact& source,
                       const Artifact& target,
                       const BoundPublicationStage* stage = nullptr) {
        const ScopedFile source_parent(::open(source.path.parent_path().c_str(),
                                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        const ScopedFile target_parent(::open(target.path.parent_path().c_str(),
                                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (source_parent.get() < 0 || target_parent.get() < 0)
            throw std::system_error(errno, std::generic_category(), "Could not bind save parent");
        if (identity_from(source_parent.get()) !=
                find_artifact(source.path.parent_path()).identity ||
            identity_from(target_parent.get()) != find_artifact(target.path.parent_path()).identity)
            throw std::runtime_error("World artifact publication directory changed identity.");
        // Bind the entry in a private, single-entry directory before checking
        // its ID. Publication then uses that same entry and bound directories,
        // rather than looking up the public source pathname a second time.
        const Quarantine quarantine(source_parent.get(), stage);
        const auto source_name = source.path.filename();
        const auto target_name = target.path.filename();
        const bool already_staged =
            stage && source_name == stage->name &&
            identity_from(source_parent.get()) == identity_from(quarantine.directory());
        if (!already_staged && Detail::RenameWithoutReplacement(source_parent.get(),
                                                                source_name.c_str(),
                                                                quarantine.directory(),
                                                                quarantine.entry()) != 0)
            throw std::system_error(
                errno, std::generic_category(), "Could not bind world artifact for publication");
        try {
            if (stage && stage->report)
                stage->report("publication-quarantined", target.path);
            struct stat info {};
            if (::fstatat(quarantine.directory(), quarantine.entry(), &info, AT_SYMLINK_NOFOLLOW) !=
                0)
                throw std::system_error(
                    errno, std::generic_category(), "Could not identify publication stage");
            const Identity moved{.device = info.st_dev, .inode = info.st_ino};
            if (!S_ISREG(info.st_mode) || moved != source.identity)
                throw std::runtime_error("World artifact changed identity: " +
                                         Filesystem::GenericUtf8PathString(source.path));
            if (Detail::RenameWithoutReplacement(quarantine.directory(),
                                                 quarantine.entry(),
                                                 target_parent.get(),
                                                 target_name.c_str()) != 0)
                throw std::system_error(
                    errno, std::generic_category(), "Could not exclusively publish world artifact");
        } catch (const std::exception& error) {
            if (!already_staged && Detail::RenameWithoutReplacement(quarantine.directory(),
                                                                    quarantine.entry(),
                                                                    source_parent.get(),
                                                                    source_name.c_str()) != 0)
                throw std::runtime_error(std::string(error.what()) + "; retained in quarantine: " +
                                         Filesystem::GenericUtf8PathString(
                                             stage
                                                 ? stage->directory / stage->name
                                                 : source.path.parent_path() / quarantine.name()));
            throw;
        }
    }
#endif

    void create_owned_directory(Artifact artifact) {
#if defined(_WIN32)
        // Win32 CreateDirectory followed by CreateFile cannot identify the
        // directory we created. NtCreateFile exclusively creates AND returns
        // the directory handle, relative to a bound parent directory.
        const ScopedFile parent(
            ::CreateFileW(Filesystem::NativeFilePath(artifact.path.parent_path()).c_str(),
                          FILE_ADD_SUBDIRECTORY | FILE_TRAVERSE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                          nullptr));
        if (parent.get() == INVALID_HANDLE_VALUE)
            throw std::filesystem::filesystem_error(
                "Could not open save parent",
                artifact.path.parent_path(),
                std::error_code(static_cast<int>(::GetLastError()), std::system_category()));
        auto name = artifact.path.filename().native();
        // UNICODE_STRING lengths are bytes in a USHORT, without a terminator.
        if (name.size() > 32767)
            throw std::filesystem::filesystem_error(
                "World directory name is too long",
                artifact.path,
                std::make_error_code(std::errc::filename_too_long));
        const auto bytes = static_cast<USHORT>(name.size() * sizeof(wchar_t));
        UNICODE_STRING native_name{.Length = bytes, .MaximumLength = bytes, .Buffer = name.data()};
        OBJECT_ATTRIBUTES attributes{};
        attributes.Length = static_cast<ULONG>(sizeof(attributes));
        attributes.RootDirectory = parent.get();
        attributes.ObjectName = &native_name;
        attributes.Attributes = 0x40; // OBJ_CASE_INSENSITIVE.
        using CreateDirectoryFunction = NTSTATUS(NTAPI*)(PHANDLE,
                                                         ACCESS_MASK,
                                                         POBJECT_ATTRIBUTES,
                                                         PIO_STATUS_BLOCK,
                                                         PLARGE_INTEGER,
                                                         ULONG,
                                                         ULONG,
                                                         ULONG,
                                                         ULONG,
                                                         PVOID,
                                                         ULONG);
        const auto library = ::GetModuleHandleW(L"ntdll.dll");
        const FARPROC entry = library ? ::GetProcAddress(library, "NtCreateFile") : nullptr;
        const auto create = std::bit_cast<CreateDirectoryFunction>(entry);
        if (!create)
            throw std::filesystem::filesystem_error(
                "Exclusive directory creation is unavailable",
                artifact.path,
                std::make_error_code(std::errc::operation_not_supported));
        HANDLE handle = INVALID_HANDLE_VALUE;
        IO_STATUS_BLOCK status{};
        // Native create disposition FILE_CREATE (2) refuses an existing name.
        // FILE_DIRECTORY_FILE (1) requires a directory rather than a file;
        // FILE_SYNCHRONOUS_IO_NONALERT (0x20) completes creation before return.
        const auto result = create(&handle,
                                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   &attributes,
                                   &status,
                                   nullptr,
                                   FILE_ATTRIBUTE_NORMAL,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   2,
                                   1 | 0x20,
                                   nullptr,
                                   0);
        if (result < 0)
            throw std::filesystem::filesystem_error("Could not exclusively create world directory",
                                                    artifact.path,
                                                    Detail::WindowsStatusError(result));
        m_artifacts[m_count++] = std::move(artifact);
        auto& recorded = m_artifacts[m_count - 1];
        recorded.retained = ScopedFile(handle);
        recorded.retained = duplicate_file(recorded.retained.get());
        recorded.identity = identity_from(recorded.retained.get());
#else
        // POSIX mkdir has no creating descriptor. Prepare an unpredictable,
        // private (0700) staging directory, bind its descriptor and identity,
        // then publish with an exclusive rename. Never infer ownership from
        // the public name after mkdir: it may already name a replacement.
        auto staging = (artifact.path.parent_path() / ".world-create-XXXXXX").native();
        if (!::mkdtemp(staging.data()))
            throw std::filesystem::filesystem_error(
                "Could not stage world directory",
                artifact.path,
                std::error_code(errno, std::generic_category()));
        auto destination = std::move(artifact.path);
        artifact.path = staging;
        m_artifacts[m_count++] = std::move(artifact);
        auto& recorded = m_artifacts[m_count - 1];
        recorded.retained = ScopedFile(
            ::open(recorded.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (recorded.retained.get() < 0)
            throw std::filesystem::filesystem_error(
                "Could not bind staged world directory",
                recorded.path,
                std::error_code(errno, std::generic_category()));
        recorded.identity = identity_from(recorded.retained.get());
        validate(recorded);
        const auto result = Detail::RenameWithoutReplacement(
            AT_FDCWD, recorded.path.c_str(), AT_FDCWD, destination.c_str());
        if (result != 0)
            throw std::filesystem::filesystem_error(
                "Could not publish world directory",
                recorded.path,
                destination,
                std::error_code(errno, std::generic_category()));
        recorded.path = std::move(destination);
#endif
        validate_parents(recorded);
        if (!validate(recorded))
            throw std::runtime_error(
                "Created world directory disappeared before publication completed.");
    }

#if !defined(_WIN32)
    class Quarantine {
    public:
        explicit Quarantine(int parent, const BoundPublicationStage* stage = nullptr)
            : m_parent(parent) {
            if (stage) {
                m_container = ScopedFile(::open(stage->directory.c_str(),
                                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                if (m_container.get() < 0)
                    throw std::runtime_error("Cannot bind journal publication stage.");
                const auto identity = identity_from(m_container.get());
                if (stage->directory_identity !=
                        std::array<std::uint64_t, 3>{static_cast<std::uint64_t>(identity.device),
                                                     static_cast<std::uint64_t>(identity.inode),
                                                     0} ||
                    stage->name.empty() || stage->name == "." || stage->name == ".." ||
                    stage->name != stage->name.filename())
                    throw std::runtime_error("Journal publication stage identity changed.");
                m_entry = stage->name.native();
                return;
            }
            static std::atomic<std::uint64_t> sequence{0};
            // Bound collision retries; each private container holds just one entry.
            for (unsigned attempt = 0; attempt < 128; ++attempt) {
                auto candidate = ".world-rollback-" + std::to_string(::getpid()) + "-" +
                                 std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
                if (::mkdirat(m_parent, candidate.c_str(), S_IRWXU) == 0) {
                    m_name = std::move(candidate);
                    m_container = ScopedFile(::openat(
                        m_parent, m_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                    if (m_container.get() < 0)
                        throw std::runtime_error("Cannot bind artifact quarantine.");
                    return;
                }
                if (errno != EEXIST)
                    throw std::system_error(
                        errno, std::generic_category(), "Could not quarantine world artifact");
            }
            throw std::runtime_error("Could not reserve world artifact quarantine.");
        }
        ~Quarantine() {
            // Only an empty container is removed. A failed restore retains
            // its entry for recovery, never recursively deletes it.
            if (!m_name.empty())
                ::unlinkat(m_parent, m_name.c_str(), AT_REMOVEDIR);
        }
        Quarantine(const Quarantine&) = delete;
        Quarantine& operator=(const Quarantine&) = delete;
        const std::string& name() const {
            return m_name;
        }
        int directory() const {
            return m_container.get();
        }
        const char* entry() const {
            return m_entry.c_str();
        }

    private:
        int m_parent;
        std::string m_name{};
        std::string m_entry{"artifact"};
        ScopedFile m_container;
    };
#endif

    void remove_owned(const Artifact& artifact,
                      const BoundPublicationStage* stage = nullptr) const {
        if (!artifact.identity)
            throw std::runtime_error("Unowned world artifact: " +
                                     Filesystem::GenericUtf8PathString(artifact.path));
#if defined(_WIN32)
        (void)stage;
        // Do not request DELETE_ON_CLOSE before checking the opened object's ID.
        const ScopedFile owned(
            ::CreateFileW(Filesystem::NativeFilePath(artifact.path).c_str(),
                          FILE_READ_ATTRIBUTES | DELETE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                          nullptr));
        if (owned.get() == INVALID_HANDLE_VALUE) {
            const auto error = ::GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                return;
            throw std::system_error(static_cast<int>(error),
                                    std::system_category(),
                                    "Could not open world artifact for removal");
        }
        if (identity_from(owned.get()) != *artifact.identity)
            throw std::runtime_error("World artifact changed identity: " +
                                     Filesystem::GenericUtf8PathString(artifact.path));
        if (stage && stage->report)
            stage->report("crash-retirement-bound", artifact.path);
        if (!Detail::WindowsDisposeLink(owned.get()))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Could not remove world artifact");
#else
        const ScopedFile parent(::open(artifact.path.parent_path().c_str(),
                                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0)
            throw std::system_error(errno, std::generic_category(), "Could not open save parent");
        for (std::size_t index = 0; index < m_count; ++index) {
            const auto& candidate = m_artifacts[index];
            if (candidate.directory && candidate.path == artifact.path.parent_path() &&
                (!candidate.identity || identity_from(parent.get()) != *candidate.identity))
                throw std::runtime_error("World artifact parent changed identity: " +
                                         Filesystem::GenericUtf8PathString(candidate.path));
        }

        const Quarantine quarantine(parent.get(), stage);
        const auto name = artifact.path.filename();
        const bool already_staged =
            stage && name == stage->name &&
            identity_from(parent.get()) == identity_from(quarantine.directory());
        if (!already_staged &&
            Detail::RenameWithoutReplacement(
                parent.get(), name.c_str(), quarantine.directory(), quarantine.entry()) != 0) {
            if (errno == ENOENT)
                return;
            throw std::system_error(
                errno, std::generic_category(), "Could not quarantine world artifact");
        }
        try {
            if (stage && stage->report)
                stage->report("retirement-quarantined", artifact.path);
            struct stat info {};
            if (::fstatat(quarantine.directory(), quarantine.entry(), &info, AT_SYMLINK_NOFOLLOW) !=
                0)
                throw std::system_error(
                    errno, std::generic_category(), "Could not inspect quarantined artifact");
            const Identity moved{.device = info.st_dev, .inode = info.st_ino};
            if (moved != *artifact.identity)
                throw std::runtime_error("World artifact changed identity: " +
                                         Filesystem::GenericUtf8PathString(artifact.path));
            if (::unlinkat(quarantine.directory(),
                           quarantine.entry(),
                           artifact.directory ? AT_REMOVEDIR : 0) != 0)
                throw std::system_error(
                    errno, std::generic_category(), "Could not remove quarantined artifact");
        } catch (const std::exception& error) {
            if (!already_staged &&
                Detail::RenameWithoutReplacement(
                    quarantine.directory(), quarantine.entry(), parent.get(), name.c_str()) != 0)
                throw std::runtime_error(std::string(error.what()) + "; retained in quarantine: " +
                                         Filesystem::GenericUtf8PathString(
                                             artifact.path.parent_path() / quarantine.name()));
            throw;
        }
#endif
    }

    static std::filesystem::path artifact_path(const std::filesystem::path& path) {
        if (path.empty())
            return Filesystem::CanonicalPath(path);
        // Only parents must exist: the leaf can be a reservation or a substituted
        // symlink that native publication/removal must inspect without following.
        // A single-component relative entry has CWD as its parent, not an empty path.
        return Filesystem::CanonicalPath(path.has_parent_path() ? path.parent_path()
                                                                : std::filesystem::path(".")) /
               path.filename();
    }

    Artifact& find_artifact(const std::filesystem::path& path) {
        const auto normalized = artifact_path(path);
        for (std::size_t index = 0; index < m_count; ++index)
            if (m_artifacts[index].path == normalized)
                return m_artifacts[index];
        throw std::runtime_error("Unreserved world artifact: " +
                                 Filesystem::GenericUtf8PathString(path));
    }

    static bool validate(const Artifact& artifact) {
        const auto status = PublicationFilesystem::symlink_status(artifact.path);
        if (!PublicationFilesystem::exists(status))
            return false;
        if (artifact.directory ? !PublicationFilesystem::is_directory(status)
                               : !PublicationFilesystem::is_regular_file(status))
            throw std::runtime_error("World artifact changed type: " +
                                     Filesystem::GenericUtf8PathString(artifact.path));
        if (!artifact.identity || identity_at(artifact.path) != *artifact.identity)
            throw std::runtime_error("World artifact changed identity: " +
                                     Filesystem::GenericUtf8PathString(artifact.path));
        return true;
    }

    void validate_parents(const Artifact& artifact) const {
        const auto& root = m_artifacts[0].path;
        if (Filesystem::CanonicalPath(root.parent_path()) != root.parent_path())
            throw std::runtime_error("The save parent changed during world entry.");
        auto path = artifact.path.parent_path();
        while (path != root.parent_path()) {
            bool owned = false;
            for (std::size_t index = 0; index < m_count; ++index) {
                const auto& parent = m_artifacts[index];
                if (parent.directory && parent.path == path) {
                    validate(parent);
                    owned = true;
                    break;
                }
            }
            if (!owned)
                throw std::runtime_error("Unowned world artifact parent: " +
                                         Filesystem::GenericUtf8PathString(path));
            path = path.parent_path();
        }
    }

    Artifact untracked_artifact(const std::filesystem::path& path, bool directory) const {
        // Reserve a destination and a staging name for each additional indexed
        // member without letting either consume the original creation budget.
        enum class Allowance {
            General,
            Manifest,
            Plants,
            Components
        };
        const auto category = [](const std::filesystem::path& candidate) {
            const auto name = Filesystem::GenericUtf8PathString(candidate.filename());
            if (name == "world-manifest.json" || name.starts_with("world-manifest.json.tmp."))
                return Allowance::Manifest;
            if (name == "plant-entities.json" || name.starts_with("plant-entities.json.tmp."))
                return Allowance::Plants;
            if (name == "components.cmp" || name.starts_with("components.cmp.tmp."))
                return Allowance::Components;
            return Allowance::General;
        };
        const auto requested = category(path);
        std::size_t used = 0;
        for (std::size_t index = 0; index < m_count; ++index)
            if (category(m_artifacts[index].path) == requested)
                ++used;
        if (m_count == 0 || m_count == m_artifacts.size() ||
            used >= (requested == Allowance::General ? kLegacyCreationArtifactCapacity
                                                     : kEntriesPerDurableFile))
            throw std::runtime_error("Invalid world artifact journal capacity.");
        const auto normalized = artifact_path(path);
        bool owned_parent = false;
        for (std::size_t index = 0; index < m_count; ++index) {
            const auto& artifact = m_artifacts[index];
            if (artifact.directory && artifact.path == normalized.parent_path() &&
                validate(artifact))
                owned_parent = true;
        }
        if (!owned_parent || tracked(normalized))
            throw std::runtime_error("Refusing to claim a world artifact: " +
                                     Filesystem::GenericUtf8PathString(normalized));
        return {.path = normalized, .directory = directory, .identity = {}, .retained = {}};
    }

    Artifact vacant_artifact(const std::filesystem::path& path, bool directory) const {
        auto artifact = untracked_artifact(path, directory);
        if (PublicationFilesystem::exists(PublicationFilesystem::symlink_status(artifact.path)))
            throw std::runtime_error("Refusing to claim a world artifact: " +
                                     Filesystem::GenericUtf8PathString(artifact.path));
        return artifact;
    }

    bool tracked(const std::filesystem::path& path) const {
        for (std::size_t index = 0; index < m_count; ++index)
            if (m_artifacts[index].path == path)
                return true;
        return false;
    }

    // Bound initial creation by its full artifact set. Renamed temporary files
    // retain their journal entries until release or rollback. At most one
    // retained native handle per entry, including both publication names.
    static constexpr std::size_t kCreationDirectories = 3;   // Save root, chunks, region.
    static constexpr std::size_t kEntriesPerDurableFile = 2; // Destination and temporary.
    static constexpr std::size_t kLegacyCreationArtifactCapacity =
        kCreationDirectories + 4 * kEntriesPerDurableFile; // Preset, metadata, ledger, index.
    // Manifest, plants and non-default world rules in the component member.
    static constexpr std::size_t kCreationArtifactCapacity =
        kLegacyCreationArtifactCapacity + 3 * kEntriesPerDurableFile;
    static_assert(kCreationArtifactCapacity == 17);
    std::array<Artifact, kCreationArtifactCapacity> m_artifacts{};
    bool m_borrowed_root = false;
    std::size_t m_count = 0;
};

} // namespace Luminumbra::Persistence
