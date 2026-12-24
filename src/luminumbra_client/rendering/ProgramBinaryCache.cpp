#include "ProgramBinaryCache.h"

#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/FilesystemPath.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <random>
#include <system_error>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Luminumbra::Rendering::ProgramBinaryCache {
#if defined(_WIN32)
namespace Detail {
using RenameOperation = BOOL(WINAPI*)(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
// Narrow filesystem compatibility probe, deliberately absent from public headers.
RenameOperation& CacheRenameOperation() {
    static RenameOperation operation = &SetFileInformationByHandle;
    return operation;
}
} // namespace Detail
#endif

namespace {

class Sha256State {
public:
    void Update(std::span<const std::uint8_t> bytes) {
        m_bytes += bytes.size();
        for (const auto value : bytes) {
            m_block[m_used++] = value;
            if (m_used == m_block.size()) {
                Transform();
                m_used = 0;
            }
        }
    }

    Key Finish() {
        const auto bits = m_bytes * 8;
        m_block[m_used++] = 0x80;
        if (m_used > 56) {
            std::fill(m_block.begin() + static_cast<std::ptrdiff_t>(m_used), m_block.end(), 0);
            Transform();
            m_used = 0;
        }
        std::fill(m_block.begin() + static_cast<std::ptrdiff_t>(m_used), m_block.begin() + 56, 0);
        for (unsigned index = 0; index < 8; ++index) {
            m_block[63 - index] = static_cast<std::uint8_t>(bits >> (index * 8));
        }
        Transform();
        Key result{};
        for (std::size_t index = 0; index < m_state.size(); ++index) {
            for (unsigned octet = 0; octet < 4; ++octet) {
                result[index * 4 + octet] =
                    static_cast<std::uint8_t>(m_state[index] >> (24 - octet * 8));
            }
        }
        return result;
    }

private:
    void Transform() {
        static constexpr std::array<std::uint32_t, 64> constants{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
            0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
            0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
            0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
            0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
            0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
            0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
            0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
            0xc67178f2};
        std::array<std::uint32_t, 64> words{};
        for (std::size_t index = 0; index < 16; ++index) {
            for (std::size_t octet = 0; octet < 4; ++octet) {
                words[index] = (words[index] << 8) | m_block[index * 4 + octet];
            }
        }
        for (std::size_t index = 16; index < words.size(); ++index) {
            const auto left = words[index - 15];
            const auto right = words[index - 2];
            const auto sigma0 = std::rotr(left, 7) ^ std::rotr(left, 18) ^ (left >> 3);
            const auto sigma1 = std::rotr(right, 17) ^ std::rotr(right, 19) ^ (right >> 10);
            words[index] = words[index - 16] + sigma0 + words[index - 7] + sigma1;
        }
        auto state = m_state;
        for (std::size_t index = 0; index < words.size(); ++index) {
            const auto sigma1 =
                std::rotr(state[4], 6) ^ std::rotr(state[4], 11) ^ std::rotr(state[4], 25);
            const auto choice = (state[4] & state[5]) ^ (~state[4] & state[6]);
            const auto temp1 = state[7] + sigma1 + choice + constants[index] + words[index];
            const auto sigma0 =
                std::rotr(state[0], 2) ^ std::rotr(state[0], 13) ^ std::rotr(state[0], 22);
            const auto majority =
                (state[0] & state[1]) ^ (state[0] & state[2]) ^ (state[1] & state[2]);
            const auto temp2 = sigma0 + majority;
            for (std::size_t slot = 7; slot > 0; --slot) {
                state[slot] = state[slot - 1];
            }
            state[4] += temp1;
            state[0] = temp1 + temp2;
        }
        for (std::size_t index = 0; index < state.size(); ++index) {
            m_state[index] += state[index];
        }
    }

    std::array<std::uint32_t, 8> m_state{0x6a09e667,
                                         0xbb67ae85,
                                         0x3c6ef372,
                                         0xa54ff53a,
                                         0x510e527f,
                                         0x9b05688c,
                                         0x1f83d9ab,
                                         0x5be0cd19};
    std::array<std::uint8_t, 64> m_block{};
    std::size_t m_used = 0;
    std::uint64_t m_bytes = 0;
};

std::span<const std::uint8_t> Bytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

void HashInteger(Sha256State& state, std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes{};
    for (unsigned index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<std::uint8_t>(value >> (index * 8));
    }
    state.Update(bytes);
}

void HashField(Sha256State& state, std::span<const std::uint8_t> bytes) {
    HashInteger(state, bytes.size());
    state.Update(bytes);
}

void AppendInteger(std::vector<std::uint8_t>& bytes, std::uint64_t value, unsigned width) {
    for (unsigned index = 0; index < width; ++index) {
        bytes.push_back(static_cast<std::uint8_t>(value >> (index * 8)));
    }
}

// Callers validate the complete fixed header before reading any integer.
std::uint64_t ReadInteger(std::span<const std::uint8_t> bytes, std::size_t offset, unsigned width) {
    std::uint64_t value = 0;
    for (unsigned index = 0; index < width; ++index) {
        value |= static_cast<std::uint64_t>(bytes[offset + index]) << (index * 8);
    }
    return value;
}

struct CounterStorage {
    std::atomic<std::uint64_t> hits{0}, misses{0}, rejects{0}, stores{0};
    std::array<std::atomic<std::uint64_t>, kStoreSkipReasonCount> store_skips{};
    std::mutex session_mutex;
    SessionAvailabilitySnapshot session;
};
CounterStorage& Storage() {
    static CounterStorage storage;
    return storage;
}

// Own only an exclusively created temporary file. Failure cleanup never removes
// a pre-existing candidate belonging to another writer.
class TemporaryEntry {
public:
    explicit TemporaryEntry(const std::filesystem::path& path)
        : m_path(path) {}
    ~TemporaryEntry() {
#if defined(_WIN32)
        if (m_owned && m_handle != INVALID_HANDLE_VALUE) {
            // Remove only our retained file, even if its old name was replaced.
            FILE_DISPOSITION_INFO disposition{.DeleteFile = TRUE};
            SetFileInformationByHandle(
                m_handle, FileDispositionInfo, &disposition, sizeof(disposition));
        }
        Close();
#else
        Close();
        if (m_owned) {
            try {
                std::error_code error;
                std::filesystem::remove(m_path, error);
            } catch (const std::exception&) {
                // Failure cleanup is optional, including allocation failures.
            }
        }
#endif
    }
    TemporaryEntry(const TemporaryEntry&) = delete;
    TemporaryEntry& operator=(const TemporaryEntry&) = delete;

    bool Create() {
#if defined(_WIN32)
        m_handle = CreateFileW(m_path.c_str(),
                               GENERIC_WRITE | DELETE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr,
                               CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        m_owned = m_handle != INVALID_HANDLE_VALUE;
#else
        m_stream = std::fopen(m_path.c_str(), "wbx");
        m_owned = m_stream != nullptr;
#endif
        return m_owned;
    }

    bool Write(std::span<const std::uint8_t> bytes) {
#if defined(_WIN32)
        // WriteEntryAtomically caps the complete image at 32 MiB plus its header.
        static_assert(kEntryHeaderBytes + kMaxEntryPayloadBytes <= MAXDWORD);
        DWORD written = 0;
        return WriteFile(
                   m_handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
               written == bytes.size() && FlushFileBuffers(m_handle);
#else
        return std::fwrite(bytes.data(), 1, bytes.size(), m_stream) == bytes.size() &&
               std::fflush(m_stream) == 0 && std::ferror(m_stream) == 0;
#endif
    }

    bool FinishWrite() {
#if defined(_WIN32)
        // Write flushed the image. Retain the exact file through publication.
        return true;
#else
        return Close();
#endif
    }

    bool Close() {
#if defined(_WIN32)
        return m_handle == INVALID_HANDLE_VALUE ||
               CloseHandle(std::exchange(m_handle, INVALID_HANDLE_VALUE)) != 0;
#else
        if (!m_stream) {
            return true;
        }
        return std::fclose(std::exchange(m_stream, nullptr)) == 0;
#endif
    }

    bool Publish(const std::filesystem::path& destination) {
#if defined(_WIN32)
        auto absolute = Filesystem::AbsolutePath(destination);
        absolute.make_preferred();
        const auto& name = absolute.native();
        // Windows paths are bounded by 32,767 UTF-16 code units. Check before
        // multiplication/allocation; the rename buffer is at most 64 KiB + header.
        if (name.empty() || name.size() >= 32767) {
            return false;
        }
        // FileRenameInfoEx has the FILE_RENAME_INFO layout with a DWORD flags
        // field in place of ReplaceIfExists. Spell it out for older SDK headers.
        struct RenameInformation {
            DWORD flags;
            HANDLE root_directory;
            DWORD file_name_length;
            wchar_t file_name[1];
        };
        static_assert(offsetof(RenameInformation, file_name) ==
                      offsetof(FILE_RENAME_INFO, FileName));
        const auto name_bytes = name.size() * sizeof(wchar_t);
        // FileNameLength excludes the NUL, but the Win32 path conversion also
        // requires that terminator to be present within the supplied buffer.
        const auto buffer_bytes =
            std::max({sizeof(RenameInformation),
                      sizeof(FILE_RENAME_INFO),
                      offsetof(RenameInformation, file_name) + name_bytes + sizeof(wchar_t)});
        auto storage = std::make_unique<std::byte[]>(buffer_bytes);
        auto* information = std::construct_at(reinterpret_cast<RenameInformation*>(storage.get()));
        // FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS.
        // One kernel rename replaces the name while open readers retain the old
        // image. MoveFileExW's separate target open races other replacing writers.
        information->flags = 0x1 | 0x2;
        information->file_name_length = static_cast<DWORD>(name_bytes);
        std::memcpy(information->file_name, name.data(), name_bytes);
        information->file_name[name.size()] = L'\0';
        // FILE_INFO_BY_HANDLE_CLASS FileRenameInfoEx (22).
        // Concurrent writers replacing the same NTFS directory entry can observe
        // transient sharing/lock contention; bound retries without retrying access errors.
        constexpr int kMaxSharingRetries = 64;
        constexpr int kYieldOnlyRetries = 4;
        bool published = false;
        DWORD error = ERROR_SUCCESS;
        for (int attempt = 0; attempt <= kMaxSharingRetries; ++attempt) {
            published = Detail::CacheRenameOperation()(m_handle,
                                                       static_cast<FILE_INFO_BY_HANDLE_CLASS>(22),
                                                       information,
                                                       static_cast<DWORD>(buffer_bytes)) != 0;
            if (published) {
                break;
            }
            error = GetLastError();
            if ((error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) ||
                attempt == kMaxSharingRetries) {
                break;
            }
            if (attempt < kYieldOnlyRetries) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (!published) {
            if (error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED ||
                error == ERROR_INVALID_FUNCTION) {
                // Legacy rename retains replace-existing semantics and uses the
                // same owning handle. No pathname is reopened for publication.
                auto* legacy =
                    std::construct_at(reinterpret_cast<FILE_RENAME_INFO*>(storage.get()));
                legacy->ReplaceIfExists = TRUE;
                legacy->FileNameLength = static_cast<DWORD>(name_bytes);
                std::memcpy(legacy->FileName, name.data(), name_bytes);
                legacy->FileName[name.size()] = L'\0';
                for (int attempt = 0; attempt <= kMaxSharingRetries; ++attempt) {
                    published =
                        Detail::CacheRenameOperation()(
                            m_handle, FileRenameInfo, legacy, static_cast<DWORD>(buffer_bytes)) !=
                        0;
                    if (published) {
                        break;
                    }
                    const auto legacy_error = GetLastError();
                    if ((legacy_error != ERROR_SHARING_VIOLATION &&
                         legacy_error != ERROR_LOCK_VIOLATION) ||
                        attempt == kMaxSharingRetries) {
                        break;
                    }
                    if (attempt < kYieldOnlyRetries) {
                        std::this_thread::yield();
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                }
            }
        }
#else
        std::error_code error;
        std::filesystem::rename(m_path, destination, error);
        const bool published = !error;
#endif
        if (published) {
            m_owned = false;
        }
        return published;
    }

private:
    const std::filesystem::path m_path;
    bool m_owned = false;
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    std::FILE* m_stream = nullptr;
#endif
};

std::string TemporarySuffix() {
    static std::atomic<std::uint64_t> sequence{0};
    static const std::string token = [] {
        std::random_device random;
        return std::to_string(random()) + "." + std::to_string(random());
    }();
    return "." + token + "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) +
           ".tmp";
}

#if defined(_WIN32)
std::optional<std::string> ReadWindowsEnvironmentUtf8(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    // Windows environment values are limited to 32,767 characters plus the terminator.
    if (required != 0 && required <= 32768) {
        std::wstring value(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(name, value.data(), required);
        if (length != 0 && length < required) {
            const int utf8_size = WideCharToMultiByte(CP_UTF8,
                                                      WC_ERR_INVALID_CHARS,
                                                      value.data(),
                                                      static_cast<int>(length),
                                                      nullptr,
                                                      0,
                                                      nullptr,
                                                      nullptr);
            if (utf8_size > 0) {
                std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
                if (WideCharToMultiByte(CP_UTF8,
                                        WC_ERR_INVALID_CHARS,
                                        value.data(),
                                        static_cast<int>(length),
                                        utf8.data(),
                                        utf8_size,
                                        nullptr,
                                        nullptr) == utf8_size) {
                    return utf8;
                }
            }
        }
    }
    return std::nullopt;
}
#endif

} // namespace

Key Sha256(std::span<const std::uint8_t> bytes) {
    Sha256State state;
    state.Update(bytes);
    return state.Finish();
}
Key Sha256(std::string_view text) {
    return Sha256(Bytes(text));
}

Key DeriveKey(std::string_view vertex_source,
              std::string_view fragment_source,
              std::span<const std::string> feedback_varyings,
              const DriverIdentity& driver) {
    return DeriveKey(
        StageDomain::Graphics, vertex_source, fragment_source, feedback_varyings, driver);
}

Key DeriveKey(StageDomain domain,
              std::string_view vertex_source,
              std::string_view fragment_source,
              std::span<const std::string> feedback_varyings,
              const DriverIdentity& driver) {
    Sha256State state;
    HashField(state, Bytes("Luminumbra program binary cache"));
    HashInteger(state, kFormatVersion);
    HashInteger(state, static_cast<std::uint8_t>(domain));
    HashField(state, Bytes(driver.vendor));
    HashField(state, Bytes(driver.renderer));
    HashField(state, Bytes(driver.version));
    auto formats = driver.binary_formats;
    std::sort(formats.begin(), formats.end());
    HashInteger(state, formats.size());
    for (const auto format : formats) {
        HashInteger(state, format);
    }
    HashField(state, Sha256(vertex_source));
    HashField(state, Sha256(fragment_source));
    HashInteger(state, feedback_varyings.size());
    for (const auto& varying : feedback_varyings) {
        HashField(state, Bytes(varying));
    }
    return state.Finish();
}

std::string KeyToHex(const Key& key) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result(64, '0');
    for (std::size_t index = 0; index < key.size(); ++index) {
        result[index * 2] = digits[key[index] >> 4];
        result[index * 2 + 1] = digits[key[index] & 15];
    }
    return result;
}

std::vector<std::uint8_t>
EncodeEntry(const Key& key, std::uint32_t binary_format, std::span<const std::uint8_t> payload) {
    if (payload.empty() || payload.size() > kMaxEntryPayloadBytes) {
        return {};
    }
    std::vector<std::uint8_t> bytes;
    // The allocation is bounded by the fixed header plus the 32 MiB payload cap.
    bytes.reserve(kEntryHeaderBytes + payload.size());
    bytes.insert(bytes.end(), {'L', 'P', 'B', 'C'});
    AppendInteger(bytes, kFormatVersion, 4);
    bytes.insert(bytes.end(), key.begin(), key.end());
    AppendInteger(bytes, binary_format, 4);
    AppendInteger(bytes, payload.size(), 8);
    const auto checksum = Sha256(payload);
    bytes.insert(bytes.end(), checksum.begin(), checksum.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

DecodeStatus DecodeEntry(std::span<const std::uint8_t> bytes,
                         const Key& expected_key,
                         std::span<const std::uint32_t> supported_formats,
                         DecodedEntry& out) {
    if (bytes.size() < kEntryHeaderBytes) {
        return DecodeStatus::TooShort;
    }
    if (!std::equal(bytes.begin(), bytes.begin() + 4, Bytes("LPBC").begin())) {
        return DecodeStatus::BadMagic;
    }
    if (ReadInteger(bytes, 4, 4) != kFormatVersion) {
        return DecodeStatus::BadVersion;
    }
    if (!std::equal(expected_key.begin(), expected_key.end(), bytes.begin() + 8)) {
        return DecodeStatus::KeyMismatch;
    }
    const auto format = static_cast<std::uint32_t>(ReadInteger(bytes, 40, 4));
    if (std::find(supported_formats.begin(), supported_formats.end(), format) ==
        supported_formats.end()) {
        return DecodeStatus::UnsupportedFormat;
    }
    const auto length = ReadInteger(bytes, 44, 8);
    if (length == 0) {
        return DecodeStatus::EmptyPayload;
    }
    if (length > kMaxEntryPayloadBytes) {
        return DecodeStatus::TooLarge;
    }
    if (length != bytes.size() - kEntryHeaderBytes) {
        return DecodeStatus::LengthMismatch;
    }
    const auto payload = bytes.subspan(kEntryHeaderBytes);
    const auto checksum = Sha256(payload);
    if (!std::equal(checksum.begin(), checksum.end(), bytes.begin() + 52)) {
        return DecodeStatus::ChecksumMismatch;
    }
    out = {.binary_format = format, .payload = payload};
    return DecodeStatus::Ok;
}

std::optional<std::filesystem::path> ResolveCacheDirectory(const EnvironmentPaths& paths) {
    const auto path_from_utf8 = [](const std::string& text) {
        return Filesystem::PathFromUtf8(text);
    };
    if (paths.override_dir && !paths.override_dir->empty()) {
        return path_from_utf8(*paths.override_dir);
    }
    if (paths.local_app_data && !paths.local_app_data->empty()) {
        return path_from_utf8(*paths.local_app_data) / "Luminumbra" / "cache" / "shaders";
    }
    if (paths.xdg_cache_home && !paths.xdg_cache_home->empty()) {
        return path_from_utf8(*paths.xdg_cache_home) / "luminumbra" / "shaders";
    }
    if (paths.home && !paths.home->empty()) {
        return path_from_utf8(*paths.home) / ".cache" / "luminumbra" / "shaders";
    }
    return std::nullopt;
}

EnvironmentPaths ReadEnvironmentPaths() {
    EnvironmentPaths paths{};
#if defined(_WIN32)
    paths.override_dir = ReadWindowsEnvironmentUtf8(L"LUMINUMBRA_SHADER_CACHE_DIR");
    paths.local_app_data = ReadWindowsEnvironmentUtf8(L"LOCALAPPDATA");
#else
    paths.override_dir = Core::ReadEnvironment("LUMINUMBRA_SHADER_CACHE_DIR");
    paths.xdg_cache_home = Core::ReadEnvironment("XDG_CACHE_HOME");
    paths.home = Core::ReadEnvironment("HOME");
#endif
    // A relative environment default must never put cache files in the launch directory.
    for (auto* base : {&paths.local_app_data, &paths.xdg_cache_home, &paths.home}) {
        if (*base && !Filesystem::IsAbsolutePath(Filesystem::PathFromUtf8(**base)))
            base->reset();
    }
    return paths;
}

bool CacheEnabled(const std::optional<std::string>& switch_value) {
    if (!switch_value) {
        return true;
    }
    constexpr std::array<std::string_view, 6> disabled{
        "0", "off", "false", "no", "disable", "disabled"};
    const auto equals_ascii = [](char supplied, char expected) {
        const char folded =
            supplied >= 'A' && supplied <= 'Z' ? static_cast<char>(supplied - 'A' + 'a') : supplied;
        return folded == expected;
    };
    for (const auto word : disabled) {
        if (std::equal(switch_value->begin(),
                       switch_value->end(),
                       word.begin(),
                       word.end(),
                       equals_ascii)) {
            return false;
        }
    }
    return true;
}

bool CacheEnabledFromEnvironment() {
    return CacheEnabled(Core::ReadEnvironment("LUMINUMBRA_SHADER_CACHE"));
}

std::filesystem::path EntryPath(const std::filesystem::path& dir, const Key& key) {
    return dir / (KeyToHex(key) + ".lpb");
}

ReadStatus ReadEntryFile(const std::filesystem::path& path, std::vector<std::uint8_t>& out) {
    try {
        Filesystem::ReplacementSafeInputFile input;
        // Open nonblocking and validate the opened regular file; never size one
        // path image and then read another image after concurrent replacement.
        bool opened = false;
        // A writer can publish the entry between a failed open and the status
        // check below. Retry while the path now names a regular file.
        for (unsigned attempt = 0; attempt < 3 && !opened; ++attempt) {
            opened = input.open(path);
            if (opened) {
                break;
            }
            // Inspect absence only after a failed open. A dangling link or a
            // special file is an existing, unreadable entry, rather than a miss.
            std::error_code status_error;
            const auto status = std::filesystem::symlink_status(path, status_error);
            const bool missing =
                status.type() == std::filesystem::file_type::not_found &&
                (!status_error || status_error == std::errc::no_such_file_or_directory);
            if (missing) {
                return ReadStatus::Missing;
            }
            if (status.type() != std::filesystem::file_type::regular) {
                return ReadStatus::IoError;
            }
        }
        if (!opened) {
            return ReadStatus::IoError;
        }
        std::error_code error;
        const auto size = input.size(error);
        if (error) {
            return ReadStatus::IoError;
        }
        if (size > kEntryHeaderBytes + kMaxEntryPayloadBytes) {
            return ReadStatus::TooLarge;
        }
        // The same open handle supplies the size and at most 32 MiB plus header.
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        if (!bytes.empty() && !input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
            return ReadStatus::IoError;
        }
        char extra = 0;
        if (input.read(&extra, 1)) {
            return ReadStatus::IoError;
        }
        out.swap(bytes);
        return ReadStatus::Ok;
    } catch (const std::exception&) {
        return ReadStatus::IoError;
    }
}

bool WriteEntryAtomically(const std::filesystem::path& dir,
                          const Key& key,
                          std::span<const std::uint8_t> bytes) {
    try {
        if (bytes.empty() || bytes.size() > kEntryHeaderBytes + kMaxEntryPayloadBytes) {
            return false;
        }
        std::error_code error;
        std::filesystem::create_directories(dir, error);
        if (error) {
            return false;
        }
        const auto destination = EntryPath(dir, key);
        // Bound collision retries, including stale names from a colliding random token.
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            TemporaryEntry temporary(dir / (KeyToHex(key) + TemporarySuffix()));
            if (!temporary.Create()) {
                continue;
            }
            if (!temporary.Write(bytes) || !temporary.FinishWrite()) {
                return false;
            }
            return temporary.Publish(destination);
        }
    } catch (const std::exception&) {
        return false;
    }
    return false;
}

void RemoveEntryFile(const std::filesystem::path& path) {
    try {
        std::error_code error;
        std::filesystem::remove(path, error);
    } catch (const std::exception&) {
        // Removal is best effort; a retained entry will be rejected again.
    }
}

PruneReport PruneDirectory(const std::filesystem::path& dir,
                           std::uint64_t trigger_bytes,
                           std::uint64_t target_bytes) {
    PruneReport report;
    try {
        struct Candidate {
            std::filesystem::path path;
            std::filesystem::file_time_type modified;
            std::uint64_t size;
        };
        std::vector<Candidate> entries;
        std::uint64_t total = 0;
        // A skipped or failed step leaves part of the directory unaccounted for, so the
        // report must not claim a size it did not establish.
        bool complete = true;
        std::error_code error;
        const auto stale_before =
            std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
        // Maintenance runs once after a store, never on the frame or simulation paths.
        for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end;
             it.increment(error)) {
            std::error_code item_error;
            // Refuse links and special files; maintenance never traverses a child directory.
            const auto status = it->symlink_status(item_error);
            if (item_error) {
                complete = false;
                continue;
            }
            if (!std::filesystem::is_regular_file(status)) {
                continue;
            }
            const auto extension = it->path().extension();
            if (extension != ".lpb" && extension != ".tmp") {
                continue;
            }
            const auto modified = it->last_write_time(item_error);
            if (item_error) {
                complete = false;
                continue;
            }
            if (extension == ".tmp") {
                if (modified < stale_before) {
                    if (std::filesystem::remove(it->path(), item_error)) {
                        ++report.removed;
                    } else if (item_error) {
                        complete = false;
                    }
                }
                continue;
            }
            const auto size = it->file_size(item_error);
            if (item_error || size > std::numeric_limits<std::uint64_t>::max() - total) {
                complete = false;
                continue;
            }
            total += size;
            entries.push_back({.path = it->path(), .modified = modified, .size = size});
        }
        if (error) {
            complete = false;
        }
        if (total > trigger_bytes) {
            std::sort(
                entries.begin(), entries.end(), [](const Candidate& left, const Candidate& right) {
                    if (left.modified != right.modified) {
                        return left.modified < right.modified;
                    }
                    return left.path < right.path;
                });
            for (const auto& entry : entries) {
                if (total <= target_bytes) {
                    break;
                }
                std::error_code remove_error;
                const bool removed = std::filesystem::remove(entry.path, remove_error);
                if (remove_error) {
                    complete = false;
                    continue;
                }
                // An entry another process already removed no longer counts either way.
                total -= entry.size;
                if (removed) {
                    ++report.removed;
                }
            }
        }
        report.remaining_bytes = total;
        report.complete = complete;
    } catch (const std::exception&) {
        // A cache maintenance failure cannot affect rendering.
        report.complete = false;
    }
    return report;
}

std::size_t PruneToBudget(const std::filesystem::path& dir, std::uint64_t max_total_bytes) {
    return PruneDirectory(dir, max_total_bytes, max_total_bytes).removed;
}

void RecordHit() {
    Storage().hits.fetch_add(1, std::memory_order_relaxed);
}
void RecordMiss() {
    Storage().misses.fetch_add(1, std::memory_order_relaxed);
}
void RecordReject() {
    Storage().rejects.fetch_add(1, std::memory_order_relaxed);
}
void RecordStore() {
    Storage().stores.fetch_add(1, std::memory_order_relaxed);
}
void RecordStoreSkip(StoreSkipReason reason) {
    Storage()
        .store_skips.at(static_cast<std::size_t>(reason))
        .fetch_add(1, std::memory_order_relaxed);
}
CounterSnapshot Counters() {
    auto& storage = Storage();
    CounterSnapshot result{.hits = storage.hits.load(std::memory_order_relaxed),
                           .misses = storage.misses.load(std::memory_order_relaxed),
                           .rejects = storage.rejects.load(std::memory_order_relaxed),
                           .stores = storage.stores.load(std::memory_order_relaxed),
                           .store_skips = {}};
    for (std::size_t index = 0; index < result.store_skips.size(); ++index) {
        result.store_skips[index] = storage.store_skips[index].load(std::memory_order_relaxed);
    }
    return result;
}
void ResetCountersForTest() {
    auto& storage = Storage();
    storage.hits.store(0, std::memory_order_relaxed);
    storage.misses.store(0, std::memory_order_relaxed);
    storage.rejects.store(0, std::memory_order_relaxed);
    storage.stores.store(0, std::memory_order_relaxed);
    for (auto& count : storage.store_skips) {
        count.store(0, std::memory_order_relaxed);
    }
    const std::lock_guard lock(storage.session_mutex);
    storage.session = {};
}

std::optional<UnavailableReason> ClassifyUnavailable(bool entry_points_present,
                                                     bool switch_enabled,
                                                     bool strings_present,
                                                     int format_count,
                                                     bool directory_resolved) {
    if (!entry_points_present) {
        return UnavailableReason::MissingEntryPoints;
    }
    if (!switch_enabled) {
        return UnavailableReason::SwitchOff;
    }
    if (!strings_present) {
        return UnavailableReason::NoGlStrings;
    }
    if (format_count < 1 || format_count > 64) {
        return UnavailableReason::FormatCountOutOfRange;
    }
    if (!directory_resolved) {
        return UnavailableReason::NoCacheDirectory;
    }
    return std::nullopt;
}

std::string_view ReasonToken(UnavailableReason reason) {
    switch (reason) {
        case UnavailableReason::MissingEntryPoints:
            return "missing_entry_points";
        case UnavailableReason::SwitchOff:
            return "switch_off";
        case UnavailableReason::NoGlStrings:
            return "no_gl_strings";
        case UnavailableReason::FormatCountOutOfRange:
            return "format_count_out_of_range";
        case UnavailableReason::NoCacheDirectory:
            return "no_cache_directory";
        case UnavailableReason::Exception:
            return "exception";
    }
    return "exception";
}

std::string_view ReasonToken(StoreSkipReason reason) {
    switch (reason) {
        case StoreSkipReason::ZeroLength:
            return "zero_length";
        case StoreSkipReason::TooLarge:
            return "too_large";
        case StoreSkipReason::ShortWrite:
            return "short_write";
        case StoreSkipReason::UnlistedFormat:
            return "unlisted_format";
        case StoreSkipReason::WriteFailed:
            return "write_failed";
        case StoreSkipReason::Exception:
            return "exception";
    }
    return "exception";
}

bool NoteSessionUnavailable(UnavailableReason reason, int format_count) {
    auto& storage = Storage();
    const std::lock_guard lock(storage.session_mutex);
    storage.session.format_count = format_count;
    if (storage.session.state != AvailabilityState::Unprobed) {
        return false;
    }
    storage.session.state = AvailabilityState::Disabled;
    storage.session.reason = reason;
    return true;
}

void NoteSessionAvailable(int format_count) {
    auto& storage = Storage();
    const std::lock_guard lock(storage.session_mutex);
    storage.session.state = AvailabilityState::Enabled;
    storage.session.reason.reset();
    storage.session.format_count = format_count;
}

SessionAvailabilitySnapshot SessionAvailability() {
    auto& storage = Storage();
    const std::lock_guard lock(storage.session_mutex);
    return storage.session;
}

namespace {
// Both diagnostic encodings visit the same fixed set of fields in summary order.
template<typename Emit>
void ForEachSummaryField(const CounterSnapshot& counters,
                         const SessionAvailabilitySnapshot& availability,
                         const Emit& emit) {
    const auto state = availability.state == AvailabilityState::Enabled    ? "enabled"
                       : availability.state == AvailabilityState::Disabled ? "disabled"
                                                                           : "unprobed";
    const auto reason = availability.state == AvailabilityState::Disabled && availability.reason
                            ? ReasonToken(*availability.reason)
                            : "none";
    emit("state", state, true);
    emit("reason", reason, true);
    emit("formats", std::to_string(std::max(availability.format_count, 0)), false);
    emit("hits", std::to_string(counters.hits), false);
    emit("misses", std::to_string(counters.misses), false);
    emit("rejects", std::to_string(counters.rejects), false);
    emit("stores", std::to_string(counters.stores), false);
    for (std::size_t index = 0; index < counters.store_skips.size(); ++index) {
        const auto name = "skip_" + std::string(ReasonToken(static_cast<StoreSkipReason>(index)));
        emit(name, std::to_string(counters.store_skips[index]), false);
    }
}
} // namespace

std::string FormatSummaryLine(const CounterSnapshot& counters,
                              const SessionAvailabilitySnapshot& availability) {
    std::string line = "[shader-cache] summary";
    ForEachSummaryField(
        counters, availability, [&line](std::string_view name, std::string_view value, bool) {
            line += " ";
            line += name;
            line += "=";
            line += value;
        });
    return line;
}

std::string FormatSummaryJson(const CounterSnapshot& counters,
                              const SessionAvailabilitySnapshot& availability) {
    std::string json = "{";
    ForEachSummaryField(counters,
                        availability,
                        [&json](std::string_view name, std::string_view value, bool quoted) {
                            if (json.size() > 1) {
                                json += ",";
                            }
                            json += "\"";
                            json += name;
                            json += "\":";
                            if (quoted) {
                                json += "\"";
                            }
                            json += value;
                            if (quoted) {
                                json += "\"";
                            }
                        });
    json += "}";
    return json;
}

} // namespace Luminumbra::Rendering::ProgramBinaryCache
