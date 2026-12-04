#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
enum class StageDomain : std::uint8_t {
    Graphics = 1,
    Compute = 2
};
// The domain separates graphics from compute keys so no source text can cross domains.
// For Compute, vertex_source carries the compute source; fragment_source and varyings are empty.
Key DeriveKey(StageDomain domain,
              std::string_view vertex_source,
              std::string_view fragment_source,
              std::span<const std::string> feedback_varyings,
              const DriverIdentity& driver);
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

struct PruneReport {
    // Stale temporary files and evicted entries removed by this call.
    std::size_t removed = 0;
    // Bytes of cache entries left in the directory. Meaningful only when `complete`.
    std::uint64_t remaining_bytes = 0;
    // False when any directory read, stat or removal failed. The directory may then hold
    // more than `remaining_bytes`, so the caller must not rely on that figure.
    bool complete = false;
};
// Removes entries oldest-first down to `target_bytes`, but only when the directory holds
// more than `trigger_bytes`. `target_bytes` is expected to be at most `trigger_bytes`.
PruneReport PruneDirectory(const std::filesystem::path& dir,
                           std::uint64_t trigger_bytes,
                           std::uint64_t target_bytes);

// Keeps one cache directory inside its byte budget for the whole session without
// rescanning it on every store. Each store adds to an upper bound on the directory
// size; only when that bound may exceed the budget is the directory pruned,
// oldest-first, down to a low-water mark one eighth below the budget. The mark gives
// the bound headroom, so a full cache rescans once per budget/8 bytes stored rather
// than once per store.
//
// The bound is only trustworthy for this process's own stores. Other processes may
// share the directory, so the directory is also rescanned, and the bound reset to the
// measured size, every kRescanIntervalStores stores or once budget/8 bytes have been
// stored since the last scan, whichever comes first. Between rescans, each process can
// still add up to that much unseen: with P processes storing concurrently the directory
// can transiently exceed the budget by roughly P times that window until the next
// rescan prunes it. The budget is therefore a soft bound with that residual window, not
// a cross-process guarantee.
//
// A scan that fails partway (a read, stat or removal error) leaves the size unknown. The
// next scan is retried after a growing number of stores (1, 2, 4, ... capped at
// kMaxRetryGapStores), or once budget/8 bytes have been stored, so a persistent failure
// does not cost a directory scan on every store.
class BudgetEnforcer {
public:
    static constexpr std::size_t kRescanIntervalStores = 16;
    static constexpr std::size_t kMaxRetryGapStores = 32;
    using PruneFunction =
        std::function<PruneReport(const std::filesystem::path&, std::uint64_t, std::uint64_t)>;

    // `prune` defaults to PruneDirectory; tests may inject a failing or counting one.
    explicit BudgetEnforcer(std::uint64_t max_total_bytes, PruneFunction prune = &PruneDirectory)
        : m_prune(std::move(prune))
        , m_max_total_bytes(max_total_bytes)
        , m_low_water_bytes(max_total_bytes - max_total_bytes / 8)
        , m_rescan_bytes(max_total_bytes / 8) {}

    // Call after each successful store of `stored_bytes` into `dir`. The first store
    // into a directory always scans it because its existing size is unknown. Returns
    // the number of files removed.
    std::size_t NoteStore(const std::filesystem::path& dir, std::uint64_t stored_bytes) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (dir != m_directory || !m_scanned) {
            m_directory = dir;
            m_scanned = true;
            m_known = false;
            m_retry_gap_stores = 0;
            m_stores_since_scan = 0;
            m_bytes_since_scan = 0;
            return Scan();
        }
        ++m_stores_since_scan;
        m_bytes_since_scan = SaturatingAdd(m_bytes_since_scan, stored_bytes);
        if (m_known) {
            m_upper_bound_bytes = SaturatingAdd(m_upper_bound_bytes, stored_bytes);
            if (m_upper_bound_bytes <= m_max_total_bytes &&
                m_stores_since_scan < kRescanIntervalStores &&
                m_bytes_since_scan < m_rescan_bytes) {
                return 0;
            }
        } else if (m_stores_since_scan < m_retry_gap_stores &&
                   m_bytes_since_scan < m_rescan_bytes) {
            return 0;
        }
        return Scan();
    }

private:
    static std::uint64_t SaturatingAdd(std::uint64_t left, std::uint64_t right) {
        return right > std::numeric_limits<std::uint64_t>::max() - left
                   ? std::numeric_limits<std::uint64_t>::max()
                   : left + right;
    }

    std::size_t Scan() {
        m_stores_since_scan = 0;
        m_bytes_since_scan = 0;
        PruneReport report;
        try {
            report = m_prune(m_directory, m_max_total_bytes, m_low_water_bytes);
        } catch (const std::exception&) {
            report = {};
        }
        if (report.complete) {
            m_known = true;
            m_retry_gap_stores = 0;
            m_upper_bound_bytes = report.remaining_bytes;
        } else {
            m_known = false;
            m_retry_gap_stores =
                m_retry_gap_stores == 0 ? 1 : std::min(m_retry_gap_stores * 2, kMaxRetryGapStores);
        }
        return report.removed;
    }

    PruneFunction m_prune;
    std::mutex m_mutex;
    std::filesystem::path m_directory;
    std::uint64_t m_max_total_bytes;
    std::uint64_t m_low_water_bytes;
    std::uint64_t m_rescan_bytes;
    std::uint64_t m_upper_bound_bytes = 0;
    std::uint64_t m_bytes_since_scan = 0;
    std::size_t m_stores_since_scan = 0;
    std::size_t m_retry_gap_stores = 0;
    bool m_scanned = false;
    bool m_known = false;
};

enum class UnavailableReason {
    MissingEntryPoints,
    SwitchOff,
    NoGlStrings,
    FormatCountOutOfRange,
    NoCacheDirectory,
    Exception
};
std::optional<UnavailableReason> ClassifyUnavailable(bool entry_points_present,
                                                     bool switch_enabled,
                                                     bool strings_present,
                                                     int format_count,
                                                     bool directory_resolved);
std::string_view ReasonToken(UnavailableReason reason);

enum class StoreSkipReason {
    ZeroLength,
    TooLarge,
    ShortWrite,
    UnlistedFormat,
    WriteFailed,
    Exception
};
inline constexpr std::size_t kStoreSkipReasonCount = 6;
std::string_view ReasonToken(StoreSkipReason reason);

struct CounterSnapshot {
    std::uint64_t hits, misses, rejects, stores;
    std::array<std::uint64_t, kStoreSkipReasonCount> store_skips{};
};
void RecordHit();
void RecordMiss();
void RecordReject();
void RecordStore();
void RecordStoreSkip(StoreSkipReason reason);
CounterSnapshot Counters();

enum class AvailabilityState {
    Unprobed,
    Enabled,
    Disabled
};
struct SessionAvailabilitySnapshot {
    AvailabilityState state = AvailabilityState::Unprobed;
    std::optional<UnavailableReason> reason;
    int format_count = 0;
};
// A successful probe overrides Disabled permanently. Until then, retain the first
// unavailable reason. A session can warn only once; Enabled never warns.
// Callers supply the last observed count (zero before any count was read).
bool NoteSessionUnavailable(UnavailableReason reason, int format_count);
void NoteSessionAvailable(int format_count);
SessionAvailabilitySnapshot SessionAvailability();

// Stable diagnostic grammar, without a trailing newline. All numbers are unsigned
// decimal; invalid negative driver counts are represented as zero in both formats.
// [shader-cache] summary state=<enabled|disabled|unprobed> reason=<token|none> formats=<n> hits=<n>
// misses=<n> rejects=<n> stores=<n> skip_zero_length=<n> skip_too_large=<n> skip_short_write=<n>
// skip_unlisted_format=<n> skip_write_failed=<n> skip_exception=<n>
//
// Unavailable warning:
// [shader-cache] unavailable reason=<token> formats=<n>
std::string FormatSummaryLine(const CounterSnapshot& counters,
                              const SessionAvailabilitySnapshot& availability);
// Same fields, order and tokens as the summary line, as one JSON object on one line.
// State and reason are strings; all other fields are unsigned integers.
std::string FormatSummaryJson(const CounterSnapshot& counters,
                              const SessionAvailabilitySnapshot& availability);
// Reset counters, skip counters and availability; callers must quiesce probes first.
void ResetCountersForTest();

} // namespace Luminumbra::Rendering::ProgramBinaryCache

namespace Luminumbra::Rendering {
// Logs the process-wide diagnostic snapshot once, after renderer shutdown.
void LogShaderCacheSummary();
} // namespace Luminumbra::Rendering
