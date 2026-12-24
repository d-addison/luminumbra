#pragma once

// What a native recovery guest reports about itself, so that a binding and its receipts name
// the machine that really ran: toolchain, boot, executable and persistent volume.

#include "authoring/PrefabDigest.h"
#include "persistence/RecoveryDurability.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace Luminumbra::Test::NativeRecovery {

struct GuestIdentity {
    std::string toolchain; // posix, windows-msvc or windows-ucrt64
    std::string boot_id;
    std::string executable_sha256;
    std::string volume_id; // Windows: "ntfs:" and the volume GUID as 32 hex digits
};

inline std::string_view GuestToolchain() {
#if defined(_MSC_VER)
    return "windows-msvc";
#elif defined(_WIN32) && defined(_UCRT)
    return "windows-ucrt64";
#elif defined(_WIN32)
    return "windows-unsupported";
#else
    return "posix";
#endif
}

namespace detail {

inline std::string HexWord(std::uint64_t word) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out(16, '0');
    for (std::size_t i = 16; i-- > 0; word >>= 4)
        out[i] = digits[word & 0xF];
    return out;
}

#if defined(_WIN32)
// A volatile registry key lives in memory only, so the random marker inside it is lost with
// the boot that wrote it: equal markers mean one boot. Needs an elevated guest.
inline std::string BootMarker() {
    constexpr const wchar_t* path = L"SOFTWARE\\LuminumbraRecoveryLabBoot";
    HKEY key = nullptr;
    if (::RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                          path,
                          0,
                          nullptr,
                          REG_OPTION_VOLATILE,
                          KEY_READ | KEY_WRITE,
                          nullptr,
                          &key,
                          nullptr) != ERROR_SUCCESS)
        return {};
    std::array<std::uint64_t, 2> marker{};
    DWORD size = sizeof(marker);
    DWORD type = 0;
    auto status = ::RegQueryValueExW(
        key, L"Marker", nullptr, &type, reinterpret_cast<BYTE*>(marker.data()), &size);
    if (status == ERROR_FILE_NOT_FOUND) {
        std::random_device device;
        for (auto& word : marker)
            word = (static_cast<std::uint64_t>(device()) << 32) | device();
        type = REG_BINARY;
        size = sizeof(marker);
        status = ::RegSetValueExW(
            key, L"Marker", 0, type, reinterpret_cast<const BYTE*>(marker.data()), size);
    }
    ::RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_BINARY || size != sizeof(marker))
        return {};
    return HexWord(marker[0]) + HexWord(marker[1]);
}

inline std::string VolumeName(const std::filesystem::path& directory) {
    const HANDLE handle = ::CreateFileW(directory.c_str(),
                                        0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    const auto volume = Persistence::detail::VolumeIdentityFromHandle(handle);
    std::array<wchar_t, 32> name{};
    const bool named = ::GetVolumeInformationByHandleW(handle,
                                                       nullptr,
                                                       0,
                                                       nullptr,
                                                       nullptr,
                                                       nullptr,
                                                       name.data(),
                                                       static_cast<DWORD>(name.size())) != 0;
    ::CloseHandle(handle);
    if (!named || !volume.known() || std::wstring_view(name.data()) != L"NTFS")
        return {};
    return "ntfs:" + HexWord(volume.words[0]) + HexWord(volume.words[1]);
}

inline std::filesystem::path ExecutablePath() {
    std::array<wchar_t, 32768> name{};
    const auto length = ::GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (length == 0 || length >= name.size())
        return {};
    return std::filesystem::path(name.data());
}
#else
inline std::string BootMarker() {
    std::ifstream in("/proc/sys/kernel/random/boot_id");
    std::string boot;
    std::getline(in, boot);
    return boot;
}

inline std::string VolumeName(const std::filesystem::path& directory) {
    struct stat status {};
    if (::stat(directory.c_str(), &status) != 0)
        return {};
    return "posix:" + HexWord(static_cast<std::uint64_t>(status.st_dev));
}

inline std::filesystem::path ExecutablePath() {
    return "/proc/self/exe";
}
#endif

} // namespace detail

// Reads the running guest. The volume directory must exist; on Windows it must be on NTFS.
inline std::optional<GuestIdentity> ReadGuestIdentity(const std::filesystem::path& volume,
                                                      std::string& error) {
    GuestIdentity identity;
    identity.toolchain = GuestToolchain();
    identity.boot_id = detail::BootMarker();
    identity.volume_id = detail::VolumeName(volume);
    std::ifstream executable(detail::ExecutablePath(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(executable)),
                            std::istreambuf_iterator<char>());
    if (identity.boot_id.empty())
        error = "cannot read the boot identity (a Windows guest must be elevated)";
    else if (identity.volume_id.empty())
        error = "cannot identify the volume (a Windows volume must be NTFS)";
    else if (bytes.empty())
        error = "cannot read the guest executable";
    else {
        identity.executable_sha256 = Authoring::Detail::Sha256(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
        return identity;
    }
    return std::nullopt;
}

} // namespace Luminumbra::Test::NativeRecovery
