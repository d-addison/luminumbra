#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering::ProgramBinaryCache {

inline constexpr std::uint32_t kFormatVersion = 1;
inline constexpr std::uint64_t kMaxEntryPayloadBytes = 32ULL * 1024 * 1024;
inline constexpr std::uint64_t kDefaultMaxCacheBytes = 256ULL * 1024 * 1024;
inline constexpr std::size_t kEntryHeaderBytes = 84;
using Key = std::array<std::uint8_t, 32>;

struct DriverIdentity {
    std::string vendor, renderer, version;
    std::vector<std::uint32_t> binary_formats;
};

Key Sha256(std::span<const std::uint8_t> bytes);
Key Sha256(std::string_view text);
Key DeriveKey(std::string_view vertex_source,
              std::string_view fragment_source,
              std::span<const std::string> feedback_varyings,
              const DriverIdentity& driver);
std::string KeyToHex(const Key& key);
std::vector<std::uint8_t>
EncodeEntry(const Key& key, std::uint32_t binary_format, std::span<const std::uint8_t> payload);

enum class DecodeStatus {
    Ok,
    TooShort,
    BadMagic,
    BadVersion,
    KeyMismatch,
    UnsupportedFormat,
    EmptyPayload,
    TooLarge,
    LengthMismatch,
    ChecksumMismatch
};
struct DecodedEntry {
    std::uint32_t binary_format = 0;
    // Borrows the input image; only changed on successful decoding.
    std::span<const std::uint8_t> payload;
};
DecodeStatus DecodeEntry(std::span<const std::uint8_t> bytes,
                         const Key& expected_key,
                         std::span<const std::uint32_t> supported_formats,
                         DecodedEntry& out);

struct EnvironmentPaths {
    std::optional<std::string> override_dir, local_app_data, xdg_cache_home, home;
};
std::optional<std::filesystem::path> ResolveCacheDirectory(const EnvironmentPaths& paths);
EnvironmentPaths ReadEnvironmentPaths();
bool CacheEnabled(const std::optional<std::string>& switch_value);
bool CacheEnabledFromEnvironment();
std::filesystem::path EntryPath(const std::filesystem::path& dir, const Key& key);

enum class ReadStatus {
    Missing,
    IoError,
    TooLarge,
    Ok
};
ReadStatus ReadEntryFile(const std::filesystem::path& path, std::vector<std::uint8_t>& out);
void RemoveEntryFile(const std::filesystem::path& path);
bool WriteEntryAtomically(const std::filesystem::path& dir,
                          const Key& key,
                          std::span<const std::uint8_t> bytes);
std::size_t PruneToBudget(const std::filesystem::path& dir, std::uint64_t max_total_bytes);

struct CounterSnapshot {
    std::uint64_t hits, misses, rejects, stores;
};
void RecordHit();
void RecordMiss();
void RecordReject();
void RecordStore();
CounterSnapshot Counters();
void ResetCountersForTest();

} // namespace Luminumbra::Rendering::ProgramBinaryCache
