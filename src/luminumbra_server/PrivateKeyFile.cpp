#include "PrivateKeyFile.h"

#include "luminumbra_common/core/NativeFileOwner.h"
#include "luminumbra_common/net/SessionProof.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <cstdio>
#endif
#endif

namespace Luminumbra::Server {
namespace {
namespace fs = std::filesystem;
using Filesystem::NativeFileOwner;

// Drafts of two runs, or of one that crashed, never meet.
std::optional<fs::path> DraftOf(const fs::path& file) {
    const auto random = Net::TryMakeSessionSecret();
    if (!random)
        return std::nullopt;
    std::string suffix = ".";
    for (std::size_t i = 0; i < 8; ++i) {
        suffix += "0123456789abcdef"[(*random)[i] >> 4];
        suffix += "0123456789abcdef"[(*random)[i] & 15];
    }
    auto draft = file;
    draft += suffix + ".new";
    return draft;
}

#if defined(_WIN32)
// Full access for this user and nobody else, without the entries of the folder.
class OwnerOnly {
public:
    OwnerOnly() {
        HANDLE token = nullptr;
        if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
            return;
        const NativeFileOwner owner(token);
        DWORD size = 0;
        (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<std::max_align_t> user(size / sizeof(std::max_align_t) + 1);
        LPWSTR name = nullptr;
        if (size == 0 || !::GetTokenInformation(token, TokenUser, user.data(), size, &size) ||
            !::ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid,
                                      &name))
            return;
        const std::wstring text = L"D:P(A;;FA;;;" + std::wstring(name) + L")";
        ::LocalFree(name);
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                text.c_str(), SDDL_REVISION_1, &m_descriptor, nullptr))
            m_descriptor = nullptr;
    }
    ~OwnerOnly() {
        if (m_descriptor)
            ::LocalFree(m_descriptor);
    }
    OwnerOnly(const OwnerOnly&) = delete;
    OwnerOnly& operator=(const OwnerOnly&) = delete;

    [[nodiscard]] PSECURITY_DESCRIPTOR get() const {
        return m_descriptor;
    }
    void Apply(HANDLE file) const {
        BOOL present = FALSE;
        BOOL defaulted = FALSE;
        PACL list = nullptr;
        if (m_descriptor &&
            ::GetSecurityDescriptorDacl(m_descriptor, &present, &list, &defaulted) && present)
            (void)::SetSecurityInfo(file,
                                    SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                    nullptr,
                                    nullptr,
                                    list,
                                    nullptr);
    }

private:
    PSECURITY_DESCRIPTOR m_descriptor = nullptr;
};

HANDLE OpenToRead(const fs::path& file, DWORD access) {
    // The flag opens a link itself instead of what it names.
    return ::CreateFileW(file.c_str(),
                         access,
                         FILE_SHARE_READ,
                         nullptr,
                         OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
}

bool WriteDraft(const fs::path& draft, std::span<const std::uint8_t> bytes) {
    const OwnerOnly owner;
    if (!owner.get())
        return false;
    SECURITY_ATTRIBUTES security{sizeof(security), owner.get(), FALSE};
    const NativeFileOwner out(::CreateFileW(draft.c_str(),
                                            GENERIC_WRITE,
                                            0,
                                            &security,
                                            CREATE_NEW,
                                            FILE_ATTRIBUTE_NORMAL,
                                            nullptr));
    DWORD written = 0;
    return out.get() != INVALID_HANDLE_VALUE &&
           ::WriteFile(
               out.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
           written == bytes.size() && ::FlushFileBuffers(out.get());
}

PrivateFileCreate Publish(const fs::path& draft, const fs::path& file) {
    // Without MOVEFILE_REPLACE_EXISTING an existing file stays.
    if (::MoveFileExW(draft.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH))
        return PrivateFileCreate::Ok;
    const auto error = ::GetLastError();
    return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ? PrivateFileCreate::Exists
                                                                       : PrivateFileCreate::Failed;
}
#else
bool WriteDraft(const fs::path& draft, std::span<const std::uint8_t> bytes) {
    const NativeFileOwner out(
        ::open(draft.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (out.get() < 0)
        return false;
    while (!bytes.empty()) {
        const auto count = ::write(out.get(), bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    return ::fsync(out.get()) == 0;
}

PrivateFileCreate Publish(const fs::path& draft, const fs::path& file) {
    // Unlike a rename, a second name never replaces the file of another run.
    bool done = ::link(draft.c_str(), file.c_str()) == 0;
#if defined(__linux__)
    // Some file systems have no second names.
    if (!done && errno != EEXIST)
        done = ::renameat2(
                   AT_FDCWD, draft.c_str(), AT_FDCWD, file.c_str(), RENAME_NOREPLACE) == 0;
#endif
    if (!done)
        return errno == EEXIST ? PrivateFileCreate::Exists : PrivateFileCreate::Failed;
    // The name has to survive a power cut too. Not every file system can promise it.
    const auto parent = file.parent_path();
    const NativeFileOwner folder(
        ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (folder.get() >= 0)
        (void)::fsync(folder.get());
    return PrivateFileCreate::Ok;
}
#endif
} // namespace

PrivateFileRead ReadPrivateFile(const fs::path& file, std::span<std::uint8_t> bytes) {
    // One byte more shows a file that is too long.
    std::vector<std::uint8_t> read(bytes.size() + 1);
    std::size_t size = 0;
#if defined(_WIN32)
    HANDLE handle = OpenToRead(file, GENERIC_READ | WRITE_DAC);
    const bool ours = handle != INVALID_HANDLE_VALUE;
    if (!ours && ::GetLastError() == ERROR_ACCESS_DENIED)
        handle = OpenToRead(file, GENERIC_READ);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto error = ::GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                   ? PrivateFileRead::Missing
                   : PrivateFileRead::Unusable;
    }
    const NativeFileOwner in(handle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileType(handle) != FILE_TYPE_DISK || !::GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
        return PrivateFileRead::Unusable;
    if (ours)
        OwnerOnly().Apply(handle);
    DWORD count = 0;
    if (::ReadFile(handle, read.data(), static_cast<DWORD>(read.size()), &count, nullptr))
        size = count;
#else
    // O_NONBLOCK, or a pipe in this place would stop the game.
    const NativeFileOwner in(
        ::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (in.get() < 0)
        return errno == ENOENT ? PrivateFileRead::Missing : PrivateFileRead::Unusable;
    struct stat info{};
    if (::fstat(in.get(), &info) != 0 || !S_ISREG(info.st_mode))
        return PrivateFileRead::Unusable;
    if ((info.st_mode & 077) != 0)
        (void)::fchmod(in.get(), 0600);
    while (size < read.size()) {
        const auto count = ::read(in.get(), read.data() + size, read.size() - size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        size += static_cast<std::size_t>(count);
    }
#endif
    const bool whole = size == bytes.size();
    if (whole)
        std::copy_n(read.begin(), size, bytes.begin());
    Net::WipeSecret(read);
    return whole ? PrivateFileRead::Ok : PrivateFileRead::Unusable;
}

PrivateFileCreate CreatePrivateFile(const fs::path& file, std::span<const std::uint8_t> bytes) {
    std::error_code ignored;
    fs::create_directories(file.parent_path(), ignored);
    const auto draft = DraftOf(file);
    if (!draft)
        return PrivateFileCreate::Failed;
    const auto result =
        WriteDraft(*draft, bytes) ? Publish(*draft, file) : PrivateFileCreate::Failed;
    fs::remove(*draft, ignored);
    return result;
}

} // namespace Luminumbra::Server
