#include "WorldSaveService.h"
#include "AuthorityContributor.h"
#include "ComponentMember.h"
#include "CreatedWorldArtifacts.h"
#include "DiscoveredPlacesPersistence.h"
#include "ExploredAreaPersistence.h"
#include "PublicationFilesystem.h"
#include "RecoveryDurability.h"
#include "RegionFileWriteGuard.h"
#include "RegionWriteWatch.h"
#include "ReplacementOutputFile.h"
#include "SaveFormatRegistry.h"
#include "SimulationPendingState.h"
#include "TraceFieldPersistence.h"
#include "WorldSaveEncoding.h"
#include "containers/ContainerPersistence.h"
#include "core/Crc32.h"
#include "core/Profiler.h"
#include "core/SessionDigest.h"
#include "core/SystemConfig.h"
#include "systems/WeatherSystem.h"
#include "world/FarVolumeMemory.h"

#include "../ecs/EntitySnapshot.h" //  plant entity snapshot persistence
#include "../fields/EnergyFieldState.h"
#include "SaveTransaction.h"
#include "SavedInputFile.h"
#include "SavedInputLimits.h"
#include "SavedJsonAdmission.h"
#include "SessionAuthority.h"
#include "WorldPersistenceRoundtrip.h"
#include "core/CaptureContentPaths.h"
#include "core/FilesystemPath.h"
#include "core/Log.h"
#include "core/NativeFileOwner.h"
#include "luminumbra/core/Types.h"
#include "persistence/WorldClockAuthority.h"
#include "world/ActiveRegionLedger.h"
#include "world/Chunk.h"
#include "world/FarAuthorityOverlay.h"
#include "world/FarLodStore.h"
#include "world/WorldClock.h"
#include "world/WorldMetadata.h"
#include "world/WorldStreamingState.h"

#include "nlohmann/json.hpp"
#include "nlohmann/json_fwd.hpp"

#include <lz4.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <ios>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

namespace Luminumbra::Persistence {

bool HasValidWaterColumnState(const Chunk& chunk) {
    const int resolution = chunk.current_water_resolution.load();
    if (chunk.has_water_sim.load() && resolution != 0) {
        return chunk.has_complete_water_state();
    }
    if (!HasValidWaterPersistenceState(chunk)) {
        return false;
    }
    // Off clears the resolution and float mirrors, retaining integer truth.
    // Validate its former grid by shape; at most 1,024 cells / 2,048 fluxes.
    const auto cells = chunk.water_depth_mm.size();
    if (cells != 0u) {
        if (resolution == 0) {
            if (cells != 4u && cells != 16u && cells != 64u && cells != 256u && cells != 1024u) {
                return false;
            }
        } else if (cells !=
                   static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution)) {
            return false;
        }
    }
    if (chunk.water_bed_mm.size() != cells || chunk.water_edge_flux.size() != 2u * cells ||
        (!chunk.water_flow_data.empty() && chunk.water_flow_data.size() != cells)) {
        return false;
    }
    for (const auto* mirror :
         {&chunk.water_level_data, &chunk.water_sim_terrain_height, &chunk.water_rest_level}) {
        if ((!mirror->empty() && mirror->size() != cells) ||
            !std::all_of(
                mirror->begin(), mirror->end(), [](float value) { return std::isfinite(value); })) {
            return false;
        }
    }
    return true;
}

namespace {
std::vector<const std::shared_mutex*>& HeldPublicationMutexes() {
    thread_local std::vector<const std::shared_mutex*> held;
    return held;
}
} // namespace

using detail::DurabilityCounters;

#if !defined(_WIN32)
namespace {
int SyncSavedFile(int descriptor) {
    if (detail::SkipDurabilityBarrierForTesting())
        return 0;
    return ::fsync(descriptor);
}
} // namespace
#endif

void reset_durability_counts_for_testing() {
    auto& counts = DurabilityCounters();
    counts.journal_appends = 0;
    counts.directory_flushes = 0;
    counts.file_flushes = 0;
    counts.journal_file_flushes = 0;
    counts.write_through_moves = 0;
    counts.skipped_barriers = 0;
}

DurabilityCounts read_durability_counts_for_testing() {
    const auto& counts = DurabilityCounters();
    return {.journal_appends = counts.journal_appends.load(),
            .directory_flushes = counts.directory_flushes.load(),
            .file_flushes = counts.file_flushes.load(),
            .journal_file_flushes = counts.journal_file_flushes.load(),
            .write_through_moves = counts.write_through_moves.load(),
            .skipped_barriers = counts.skipped_barriers.load()};
}

namespace detail {

DirectoryFlushBatch*& DirectoryFlushBatch::active() {
    static thread_local DirectoryFlushBatch* batch = nullptr;
    return batch;
}

DirectoryFlushBatch::DirectoryFlushBatch()
    : m_previous(active()) {
    active() = this;
}

DirectoryFlushBatch::~DirectoryFlushBatch() {
    active() = m_previous;
}

bool DirectoryFlushBatch::defer(const std::filesystem::path& directory) {
    if (!active())
        return false;
    active()->m_directories.insert(directory);
    return true;
}

bool DirectoryFlushBatch::barrier(std::vector<std::string>* errors) {
    auto* batch = active();
    if (!batch)
        return true;
    const bool flushed = batch->flush(errors);
    active() = batch;
    return flushed;
}

bool DirectoryFlushBatch::flush(std::vector<std::string>* errors) {
    // Bypass all enclosing batches: success is a real durable phase barrier.
    active() = nullptr;
    for (const auto& directory : m_directories) {
        if (!WorldSaveService::durable_flush_directory(directory, errors)) {
            active() = m_previous;
            return false;
        }
    }
    m_directories.clear();
    active() = m_previous;
    return true;
}

struct RegionFileSync {
    std::shared_mutex publication;
    std::atomic<std::size_t> waiting_publishers{0};
};

namespace {
std::size_t RegionFileStripeFor(const std::filesystem::path& path) {
    // Fixed storage bounds synchronization overhead regardless of world size.
    // Hash the generated filename so relative/absolute world paths and Windows
    // case differences select the same stripe. Collisions may delay publication;
    // readers never acquire the writer mutex that covers compression or fsync.
    std::size_t hash = 0;
    const auto filename = path.filename().native();
    for (const auto character : filename) {
        const auto folded =
            character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character;
        hash = hash * 31u + static_cast<std::size_t>(folded);
    }
    return hash % 256u;
}

RegionFileSync& RegionFileSyncFor(const std::filesystem::path& path) {
    static std::array<RegionFileSync, 256> stripes;
    return stripes[RegionFileStripeFor(path)];
}
} // namespace

// Const diagnostic of the actual publication stripe; does not acquire a gate.
std::size_t file_publication_stripe_for_testing(const std::filesystem::path& path) {
    return RegionFileStripeFor(path);
}

FilePublicationReadGuard::FilePublicationReadGuard(const std::filesystem::path& path)
    : m_sync(&RegionFileSyncFor(path)) {
    // Completion can read a journal whose filename collides with the member
    // currently being published. Its owning thread already excludes writers
    // and readers on this stripe; do not recursively acquire a shared lock.
    const auto& held = HeldPublicationMutexes();
    if (std::find(held.begin(), held.end(), &m_sync->publication) != held.end()) {
        m_sync = nullptr;
        return;
    }
    m_sync->publication.lock_shared();
}

FilePublicationReadGuard::~FilePublicationReadGuard() {
    if (m_sync) {
        m_sync->publication.unlock_shared();
    }
}

RegionFileWriteGuard::RegionFileWriteGuard(const std::filesystem::path&) {}

RegionFileWriteGuard::~RegionFileWriteGuard() = default;

std::size_t RegionFileWriteGuard::waiting_writers() const {
    return WorldSaveService::waiting_save_writers();
}

} // namespace detail

// File-operation injection is defined here rather than in the production API.
// Persistence regressions observe real open streams and emulate Windows sharing
// violations on every platform. Hooks are installed before starting any workers.
namespace detail {
using ReadObserver = void (*)(const std::filesystem::path&, bool);
using PublicationHook = bool (*)(const std::filesystem::path&, bool);
namespace {
std::atomic<ReadObserver>& ReadObserverForTesting() {
    static std::atomic<ReadObserver> observer{nullptr};
    return observer;
}
std::atomic<PublicationHook>& PublicationHookForTesting() {
    static std::atomic<PublicationHook> hook{nullptr};
    return hook;
}
std::atomic<unsigned>& ChunkEncodeWorkersForTesting() {
    static std::atomic<unsigned> workers{0};
    return workers;
}
std::atomic<std::size_t>& ChunkEncodeInFlightLimitForTesting() {
    static std::atomic<std::size_t> limit{0};
    return limit;
}
std::atomic<ChunkEncodeHook>& ChunkEncodeHookForTesting() {
    static std::atomic<ChunkEncodeHook> hook{nullptr};
    return hook;
}
} // namespace
void set_file_read_observer_for_testing(ReadObserver observer) {
    ReadObserverForTesting().store(observer, std::memory_order_release);
}
void set_file_publication_hook_for_testing(PublicationHook hook) {
    PublicationHookForTesting().store(hook, std::memory_order_release);
}
void set_chunk_encode_workers_for_testing(unsigned workers) {
    ChunkEncodeWorkersForTesting().store(workers, std::memory_order_release);
}
void set_chunk_encode_in_flight_limit_for_testing(std::size_t bytes) {
    ChunkEncodeInFlightLimitForTesting().store(bytes, std::memory_order_release);
}
void set_chunk_encode_hook_for_testing(ChunkEncodeHook hook) {
    ChunkEncodeHookForTesting().store(hook, std::memory_order_release);
}
std::size_t waiting_file_publishers_for_testing(const std::filesystem::path& path) {
    return RegionFileSyncFor(path).waiting_publishers.load(std::memory_order_acquire);
}
} // namespace detail
namespace {
bool MissingSavedInputAncestorsAreValid(const std::filesystem::path& path);
}

SavedInputFile::SavedInputFile(const std::filesystem::path& path, LeafSymlinks leaf_symlinks)
    : m_publication(path)
    , m_path(path) {
#if defined(_WIN32)
    // Win32 can report PATH_NOT_FOUND for an overlong component beneath a
    // missing directory. Such an invalid path must never become a clean miss.
    // Win32 file-name components are bounded to 255 UTF-16 code units.
    for (const auto& component : path) {
        if (component.native().size() > 255)
            return;
    }
    const DWORD flags = leaf_symlinks == LeafSymlinks::Refuse
                            ? FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS
                            : FILE_FLAG_BACKUP_SEMANTICS;
    std::error_code path_error;
    const auto native = Filesystem::NativeFilePath(path, path_error);
    if (path_error)
        return;
    m_handle = ::CreateFileW(
        native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr);
    if (m_handle == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        m_missing = error == ERROR_FILE_NOT_FOUND ||
                    (error == ERROR_PATH_NOT_FOUND && MissingAncestorsAreDirectories(path));
    }
#else
    // NONBLOCK prevents a FIFO open from waiting for a writer; NOFOLLOW
    // refuses even dangling symlinks rather than mistaking them for absence.
    const int flags = leaf_symlinks == LeafSymlinks::Refuse
                          ? O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC
                          : O_RDONLY | O_NONBLOCK | O_CLOEXEC;
    m_descriptor = ::open(path.c_str(), flags);
    m_missing = m_descriptor < 0 && errno == ENOENT;
#endif

#if defined(_WIN32)
    Filesystem::NativeFileOwner opened_file(m_handle);
    const bool opened = m_handle != INVALID_HANDLE_VALUE;
#else
    Filesystem::NativeFileOwner opened_file(m_descriptor);
    const bool opened = m_descriptor >= 0;
#endif
    if (!opened && m_missing && leaf_symlinks == LeafSymlinks::Refuse)
        m_missing = MissingSavedInputAncestorsAreValid(m_path);
    if (opened) {
        if (const auto observer =
                detail::ReadObserverForTesting().load(std::memory_order_acquire)) {
            invalidate_snapshot_observations();
            observer(m_path, true);
        }
        if (leaf_symlinks == LeafSymlinks::Refuse)
            m_location_admitted = is_within_save_root();
    }
    opened_file.release(); // The completed reader now owns the native file.
}

SavedInputFile::~SavedInputFile() {
#if defined(_WIN32)
    const bool opened = m_handle != INVALID_HANDLE_VALUE;
#else
    const bool opened = m_descriptor >= 0;
#endif

#if defined(_WIN32)
    if (m_handle != INVALID_HANDLE_VALUE)
        ::CloseHandle(m_handle);
#else
    if (m_descriptor >= 0)
        ::close(m_descriptor);
#endif

    if (opened) {
        if (const auto observer =
                detail::ReadObserverForTesting().load(std::memory_order_acquire)) {
            invalidate_snapshot_observations();
            observer(m_path, false);
        }
    }
}

std::shared_ptr<const void> SavedInputFile::retain_identity() const {
    std::array<std::uint64_t, 3> checked{};
    if (!identity(checked))
        return {};
#if defined(_WIN32)
    Filesystem::NativeFileOwner retained(CreatedWorldArtifacts::retain_file_identity(m_handle));
#else
    Filesystem::NativeFileOwner retained(::fcntl(m_descriptor, F_DUPFD_CLOEXEC, 0));
    if (retained.get() < 0)
        return {};
#endif
    return std::make_shared<Filesystem::NativeFileOwner>(std::move(retained));
}

namespace {

std::shared_mutex& ClockPairPublicationMutex() {
    static std::shared_mutex mutex;
    return mutex;
}

void AcquirePublicationLock(std::unique_lock<std::shared_mutex>& lock,
                            detail::RegionFileSync& sync) {
    if (!lock.try_lock()) {
        // Count only confirmed contention, so diagnostics establish that an
        // open reader really prevented publication, independent of scheduling.
        sync.waiting_publishers.fetch_add(1, std::memory_order_release);
        lock.lock();
        sync.waiting_publishers.fetch_sub(1, std::memory_order_release);
    }
}

// Exclusive publication gate that its owning thread may re-enter. Recorded
// removal completion retires a world member through remove_owned_entry while
// the publisher (PublishProtectedMember, durable_remove) already holds that
// member's gate; locking a std::shared_mutex twice from one thread is undefined
// and fails with EDEADLK on glibc. Readers on this thread borrow that ownership.
class PublicationLock {
public:
    PublicationLock() = default;
    PublicationLock(const PublicationLock&) = delete;
    PublicationLock& operator=(const PublicationLock&) = delete;
    PublicationLock(PublicationLock&& other) noexcept = default;
    PublicationLock& operator=(PublicationLock&&) = delete;
    ~PublicationLock() {
        if (!m_lock.owns_lock())
            return;
        auto& held = HeldPublicationMutexes();
        const auto found = std::find(held.begin(), held.end(), m_lock.mutex());
        if (found != held.end())
            held.erase(found);
    }

    void acquire(std::shared_mutex& mutex, detail::RegionFileSync& sync) {
        auto& held = HeldPublicationMutexes();
        if (std::find(held.begin(), held.end(), &mutex) != held.end())
            return;
        m_lock = std::unique_lock(mutex, std::defer_lock);
        AcquirePublicationLock(m_lock, sync);
        held.push_back(&mutex);
    }

private:
    std::unique_lock<std::shared_mutex> m_lock;
};

struct PublicationLocks {
    PublicationLock clock_pair;
    PublicationLock file;
};

PublicationLocks LockPublication(const std::filesystem::path& path) {
    auto& sync = detail::RegionFileSyncFor(path);
    PublicationLocks locks;
    // Readers comparing ledger and clock need one consistent pair, including
    // across a rewind. Writers keep the installed ledger tick <= clock tick.
    // Only replacement holds this gate; staging and fsync never acquire it.
    if (path.filename() == "world_info.json" || path.filename() == "active-regions.arl")
        locks.clock_pair.acquire(ClockPairPublicationMutex(), sync);
    locks.file.acquire(sync.publication, sync);
    return locks;
}

constexpr const char* kChunksDirectoryName = "chunks";
constexpr const char* kWorldStateFileName = "world-state.json";
constexpr const char* kWorldStateBackupFileName = "world-state.json.bak";
constexpr const char* kRegionDirectoryName = "region";
constexpr const char* kWorldManifestFileName = "world-manifest.json";
constexpr const char* kWorldManifestSchema = FormatGate::kManifestSchema;
constexpr const char* kIndexedWorldManifestSchema = FormatGate::kIndexedSchema;
constexpr const char* kRegionFileExtension = ".lmr";

// Container constants (the deterministic runtime contract section 3).
constexpr std::uint16_t kRegionVersion = WorldSaveService::kContainerVersion;
static_assert(kRegionVersion == FormatGate::kRegionRevision);
// Record header: u64 id | u8 lod_level | u8 flags | u32 uncompressed_size |
// u32 compressed_size.
constexpr std::size_t kRecordHeaderSize = 18;

constexpr std::uint8_t kRecordFlagEdited = 0x01;
constexpr std::uint8_t kRecordFlagWaterPresent = 0x02;

// Discovery may follow a directory link only within the resolved save root.
// Payload leaves still use no-follow, same-handle type/length/read admission.
// Missing directories are quiet; a present dangling link or wrong type is not.
enum class PersistenceDirectory {
    Missing,
    Present,
    Invalid
};

bool IsSaveDescendant(const std::filesystem::path& target, const std::filesystem::path& root) {
    auto component = target.begin();
    // Both resolved paths are bounded to 32767 native characters, bounding this walk.
    for (const auto& expected : root) {
        if (component == target.end() || !Filesystem::PathSpellingEqual(*component, expected))
            return false;
        ++component;
    }
    return component != target.end();
}

PersistenceDirectory InspectPersistenceDirectory(const std::filesystem::path& path,
                                                 const std::filesystem::path& save_root) {
    if (path.native().size() > 32767 || save_root.native().size() > 32767)
        return PersistenceDirectory::Invalid;
    std::error_code error;
    const auto leaf = PublicationFilesystem::symlink_status(path, error);
    if (leaf.type() == std::filesystem::file_type::not_found &&
        (!error || error == std::errc::no_such_file_or_directory))
        return PersistenceDirectory::Missing;
    if (error)
        return PersistenceDirectory::Invalid;
    if (PublicationFilesystem::is_directory(leaf))
        return PersistenceDirectory::Present;
    if (!PublicationFilesystem::is_symlink(leaf) ||
        !PublicationFilesystem::is_directory(path, error) || error)
        return PersistenceDirectory::Invalid;
    const auto root = Filesystem::WeaklyCanonicalPath(
        save_root.empty() ? std::filesystem::path(".") : save_root, error);
    if (error)
        return PersistenceDirectory::Invalid;
    const auto target = Filesystem::WeaklyCanonicalPath(path, error);
    if (error || root.native().size() > 32767 || target.native().size() > 32767)
        return PersistenceDirectory::Invalid;
    return IsSaveDescendant(target, root) ? PersistenceDirectory::Present
                                          : PersistenceDirectory::Invalid;
}

bool MissingSavedInputAncestorsAreValid(const std::filesystem::path& path) {
    const auto directory = path.parent_path();
    if (directory.filename() != kRegionDirectoryName ||
        directory.parent_path().filename() != kChunksDirectoryName)
        return true;
    const auto save_root = directory.parent_path().parent_path();
    // A missing payload beneath an escaping/dangling directory link is a
    // refusal, not an optional miss. Ordinary missing directories stay quiet.
    return InspectPersistenceDirectory(directory.parent_path(), save_root) !=
               PersistenceDirectory::Invalid &&
           InspectPersistenceDirectory(directory, save_root) != PersistenceDirectory::Invalid;
}

#if !defined(_WIN32)
int OpenResolvedSavedInput(const std::filesystem::path& resolved) {
#if defined(O_PATH)
    constexpr int directory_access = O_PATH;
#elif defined(O_SEARCH)
    constexpr int directory_access = O_SEARCH;
#else
    constexpr int directory_access = O_RDONLY;
#endif
    constexpr int directory_flags = directory_access | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int descriptor = ::open(resolved.root_path().c_str(), directory_flags);
    if (descriptor < 0)
        return -1;
    try {
        const auto relative = resolved.relative_path();
        // The caller bounds resolved to 32767 native characters before this walk.
        for (auto component = relative.begin(); component != relative.end(); ++component) {
            auto next = component;
            ++next;
            const int flags = next == relative.end()
                                  ? O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC
                                  : directory_flags;
            const int child = ::openat(descriptor, component->c_str(), flags);
            ::close(descriptor);
            descriptor = child;
            if (descriptor < 0)
                return -1;
        }
    } catch (...) {
        ::close(descriptor);
        throw;
    }
    return descriptor;
}
#endif

struct FileIdentity {
#if defined(_WIN32)
    DWORD volume = 0;
    DWORD index_high = 0;
    DWORD index_low = 0;
#else
    dev_t device{};
    ino_t inode{};
#endif
    bool valid = false;
};

bool ReadFileIdentity(const std::filesystem::path& path, FileIdentity& identity) {
    // Inspect the leaf entry itself; parent symlinks still resolve normally.
#if defined(_WIN32)
    const HANDLE handle = ::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                        FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    BY_HANDLE_FILE_INFORMATION information{};
    const bool read = ::GetFileInformationByHandle(handle, &information) != 0;
    const bool closed = ::CloseHandle(handle) != 0;
    if (!read || !closed)
        return false;
    identity.volume = information.dwVolumeSerialNumber;
    identity.index_high = information.nFileIndexHigh;
    identity.index_low = information.nFileIndexLow;
#else
    struct stat information {};
    if (::lstat(path.c_str(), &information) != 0)
        return false;
    identity.device = information.st_dev;
    identity.inode = information.st_ino;
#endif
    identity.valid = true;
    return true;
}

bool SameFileIdentity(const FileIdentity& current, const FileIdentity& expected) {
    if (!current.valid || !expected.valid)
        return false;
#if defined(_WIN32)
    return current.volume == expected.volume && current.index_high == expected.index_high &&
           current.index_low == expected.index_low;
#else
    return current.device == expected.device && current.inode == expected.inode;
#endif
}

bool MatchesFileIdentity(const std::filesystem::path& path, const FileIdentity& expected) {
    FileIdentity current;
    return ReadFileIdentity(path, current) && SameFileIdentity(current, expected);
}

bool WriteFileDurably(const std::filesystem::path& destination,
                      const std::string& bytes,
                      const std::filesystem::path& staging,
                      std::vector<std::string>* errors,
                      FileIdentity* published_identity = nullptr,
                      CreatedWorldArtifacts* artifacts = nullptr);

bool FlushAncestorEntries(const std::filesystem::path& destination,
                          std::vector<std::string>* errors);
bool FlushRemovalDirectory(const std::filesystem::path& destination,
                           std::vector<std::string>* errors);

void ValidateRegionDigestKey(world::RegionKey key) {
    // Packed chunk coordinates are [-2^20,2^20); reject unsupported public
    // region keys before multiplying bounds or reading any durable member.
    constexpr int minimum_key = -(1 << 20) / WorldSaveService::kRegionChunkSpan;
    constexpr int maximum_key = (1 << 20) / WorldSaveService::kRegionChunkSpan;
    if (key.x < minimum_key || key.x >= maximum_key || key.z < minimum_key ||
        key.z >= maximum_key) {
        throw std::invalid_argument("Invalid region digest key");
    }
}

std::atomic<std::uint64_t>& RegionTempSequence() {
    static std::atomic<std::uint64_t> sequence{0};
    return sequence;
}

std::atomic<bool>& InterruptBeforeRegionReplaceForTesting() {
    static std::atomic<bool> interrupt{false};
    return interrupt;
}

// Number of POSIX directory flushes to let succeed before the next one fails;
// negative disables the seam.
std::atomic<int>& DirectoryFlushFailureCountdownForTesting() {
    static std::atomic<int> countdown{-1};
    return countdown;
}

#if !defined(_WIN32)
// True when the injected flush failure fires on this flush.
bool ConsumeDirectoryFlushFailureForTesting() {
    std::atomic<int>& countdown = DirectoryFlushFailureCountdownForTesting();
    int current = countdown.load(std::memory_order_acquire);
    while (current >= 0) {
        const int next = current == 0 ? -1 : current - 1;
        if (countdown.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return current == 0;
        }
    }
    return false;
}
#endif

using ActiveRegionsReplaceHook = bool (*)();
ActiveRegionsReplaceHook& BeforeActiveRegionsReplaceForTesting() {
    static ActiveRegionsReplaceHook hook = nullptr;
    return hook;
}

// A process-wide lock also covers aliases of the same destination, nested pair
// saves, and region read/merge/write transactions. No path-keyed lock cache grows
// with the number of saves. Inputs owned by callers must remain stable for a call.
std::recursive_mutex& SaveMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

std::recursive_mutex& LiveSaveMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

unsigned& DetachedWriterDepth() {
    thread_local unsigned depth = 0;
    return depth;
}

std::atomic<std::size_t>& WaitingSaveWriters() {
    static std::atomic<std::size_t> waiting{0};
    return waiting;
}

using SaveGuard = WorldSaveService::SaveOwnership;

int FloorDiv(int value, int divisor) {
    const int quotient = value / divisor;
    const int remainder = value % divisor;
    return (remainder != 0 && ((remainder < 0) != (divisor < 0))) ? quotient - 1 : quotient;
}

void AppendU16(std::string& buffer, std::uint16_t value) {
    buffer.push_back(static_cast<char>(value & 0xffu));
    buffer.push_back(static_cast<char>((value >> 8) & 0xffu));
}

void AppendU32(std::string& buffer, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        buffer.push_back(static_cast<char>((value >> shift) & 0xffu));
    }
}

void AppendU64(std::string& buffer, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        buffer.push_back(static_cast<char>((value >> shift) & 0xffu));
    }
}

std::uint16_t ReadU16(const unsigned char* bytes) {
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::uint32_t ReadU32(const unsigned char* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint64_t ReadU64(const unsigned char* bytes) {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) {
        value = (value << 8) | static_cast<std::uint64_t>(bytes[i]);
    }
    return value;
}

void AddError(std::vector<std::string>* errors, std::string message) {
    if (errors) {
        errors->push_back(std::move(message));
    } else {
        LUMINUMBRA_CORE_ERROR("{}", message);
    }
}

// A ledger that grew past the file cap is a save refusal, not an exception from the writer.
bool EncodeActiveRegionsForSave(const world::ActiveRegionLedger& ledger,
                                std::string& bytes,
                                std::vector<std::string>* errors) {
    try {
        bytes = ledger.encode();
    } catch (const std::length_error& capacity) {
        AddError(errors, capacity.what());
        return false;
    }
    return true;
}

bool AllowPublication(const std::filesystem::path& path,
                      bool removing,
                      std::vector<std::string>* errors) {
    if (const auto hook = detail::PublicationHookForTesting().load(std::memory_order_acquire)) {
        invalidate_snapshot_observations();
        if (!hook(path, removing)) {
            AddError(errors,
                     "file publication refused: " + Filesystem::GenericUtf8PathString(path));
            return false;
        }
    }
    return true;
}

bool ValidSimulationAnchorCoordinate(double value, bool horizontal) {
    // ActiveRegionLedger's horizontal domain is [-2^24, 2^24) metres. This
    // also leaves ample int64_t headroom for wind/aether cell origins and extents.
    constexpr double kSimulationAnchorLimitM = 16777216.0;
    return std::isfinite(value) && value >= -std::numeric_limits<float>::max() &&
           value <= std::numeric_limits<float>::max() &&
           (!horizontal || (value >= -kSimulationAnchorLimitM && value < kSimulationAnchorLimitM));
}

bool ReadAmbientAnchor(const nlohmann::json& metadata,
                       std::optional<Vec3>& anchor,
                       std::string& error) {
    anchor.reset();
    if (!metadata.contains("simulationTick") && !metadata.contains("calendar"))
        return true;
    // Older clock snapshots used spawnPoint itself as the ambient anchor.
    const char* key = metadata.contains("ambientFieldAnchor") ? "ambientFieldAnchor" : "spawnPoint";
    if (!metadata.contains(key))
        return true;
    const auto& value = metadata.at(key);
    Vec3 point{};
    for (int i = 0; i < 3; ++i) {
        const char* axis = i == 0 ? "x" : (i == 1 ? "y" : "z");
        if (!value.is_object() || value.size() != 3 || !value.contains(axis) ||
            !value.at(axis).is_number()) {
            error = "Corrupt world metadata: invalid ambient field anchor.";
            return false;
        }
        const double coordinate = value.at(axis).get<double>();
        if (!ValidSimulationAnchorCoordinate(coordinate, i != 1)) {
            error = "Corrupt world metadata: ambient field anchor outside simulation domain.";
            return false;
        }
        point[i] = value.at(axis).get<float>();
    }
    if (!world::ActiveRegionLedger::valid_anchor(point)) {
        error = "Corrupt world metadata: ambient field anchor outside simulation domain.";
        return false;
    }
    anchor = point;
    return true;
}

std::uint64_t CurrentProcessIdValue() {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

std::filesystem::path NextRegionTempPath(const std::filesystem::path& destination) {
    const std::uint64_t sequence =
        RegionTempSequence().fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::filesystem::path temp = destination;
    temp += ".tmp." + std::to_string(CurrentProcessIdValue()) + "." + std::to_string(sequence);
    return temp;
}

void RemoveTemporaryFile(const std::filesystem::path& path,
                         CreatedWorldArtifacts* artifacts = nullptr) {
    // Creation rollback owns these files and checks identity after writers drain.
    if (artifacts)
        return;
    std::error_code remove_error;
    PublicationFilesystem::remove(path, remove_error);
}

// A sidecar is separate from every save format. Its instance identity is the
// exclusively created record's file identity; the payload binds that instance
// to one filename, one staging identity/change stamp and one save directory.
using StagingIdentity = std::array<std::uint64_t, 6>;

class StagingFile {
public:
    enum class RetainedAccess {
        Identity,
        Read
    };
    enum class Mode {
        Inspect,
        ReadVersion,
        Complete,
        Create,
        Deferred,
        Directory
    };

    StagingFile(const std::filesystem::path& path, Mode mode)
        : m_path(path) {
        if (mode != Mode::Deferred)
            open(mode);
    }

    void open(Mode mode) {
#if defined(_WIN32)
        const auto native = Filesystem::NativeFilePath(m_path, m_open_error);
        if (m_open_error)
            return;
        const DWORD access = mode == Mode::Directory     ? FILE_READ_ATTRIBUTES
                             : mode == Mode::ReadVersion ? GENERIC_READ
                             : mode == Mode::Create || mode == Mode::Complete
                                 ? GENERIC_READ | GENERIC_WRITE
                                 : GENERIC_READ | DELETE;
        // Completion holds the verified name against rename/removal and excludes writers
        // until its flush finishes. ReadVersion verifies occupant metadata without
        // requesting DELETE so rollback can inspect files held open by external readers.
        // Inspection/publication retain their existing sharing.
        const DWORD sharing = mode == Mode::Complete ? FILE_SHARE_READ
                              : mode == Mode::Create || mode == Mode::Directory
                                  ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
                                  : FILE_SHARE_READ | FILE_SHARE_DELETE;
        m_handle = ::CreateFileW(native.c_str(),
                                 access,
                                 sharing,
                                 nullptr,
                                 mode == Mode::Create ? CREATE_NEW : OPEN_EXISTING,
                                 // write() flushes before any staging publication.
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                 nullptr);
        m_open_error =
            m_handle == INVALID_HANDLE_VALUE
                ? std::error_code(static_cast<int>(::GetLastError()), std::system_category())
                : std::error_code{};
#else
        const int flags = mode == Mode::Create ? O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC
                          : mode == Mode::Directory
                              ? O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
                              : O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        m_descriptor = ::open(m_path.c_str(), flags, 0666);
        m_open_error =
            m_descriptor < 0 ? std::error_code(errno, std::generic_category()) : std::error_code{};
#endif
    }
    StagingFile(const StagingFile&) = delete;
    StagingFile& operator=(const StagingFile&) = delete;
    ~StagingFile() {
        close();
    }

    bool close() {
#if defined(_WIN32)
        if (m_handle == INVALID_HANDLE_VALUE)
            return true;
        const bool closed = ::CloseHandle(m_handle) != 0;
        m_handle = INVALID_HANDLE_VALUE;
#else
        if (m_descriptor < 0)
            return true;
        const bool closed = ::close(m_descriptor) == 0;
        m_descriptor = -1;
#endif
        return closed;
    }

    detail::StableVolumeIdentity stable_volume() const {
#if defined(_WIN32)
        return detail::VolumeIdentityFromHandle(m_handle);
#else
        struct stat info {};
        if (m_descriptor < 0 || ::fstat(m_descriptor, &info) != 0)
            return {};
        return {.words = {static_cast<std::uint64_t>(info.st_dev), 1}};
#endif
    }

    bool identity(StagingIdentity& result, bool directory = false, unsigned links = 1) const {
#if defined(_WIN32)
        BY_HANDLE_FILE_INFORMATION info{};
        if (m_handle == INVALID_HANDLE_VALUE || ::GetFileType(m_handle) != FILE_TYPE_DISK ||
            !::GetFileInformationByHandle(m_handle, &info) ||
            (info.nFileIndexHigh == 0 && info.nFileIndexLow == 0) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory ||
            (!directory && (info.nNumberOfLinks == 0 || info.nNumberOfLinks > links)))
            return false;
        result = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow, 0, 0, 0};
        // Directory contents may change between recording and orphan cleanup.
        // Bind only volume/index; retain timestamps and length for ordinary files.
        if (directory)
            return true;
        result[3] = (static_cast<std::uint64_t>(info.ftCreationTime.dwHighDateTime) << 32) |
                    info.ftCreationTime.dwLowDateTime;
        result[4] = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                    info.ftLastWriteTime.dwLowDateTime;
        result[5] = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
        struct stat info {};
        if (m_descriptor < 0 || ::fstat(m_descriptor, &info) != 0 || info.st_ino == 0 ||
            (directory ? !S_ISDIR(info.st_mode) : !S_ISREG(info.st_mode)) ||
            (!directory && (info.st_nlink == 0 || info.st_nlink > links || info.st_size < 0)))
            return false;
        result = {static_cast<std::uint64_t>(info.st_dev),
                  static_cast<std::uint64_t>(info.st_ino),
                  0,
                  0,
                  0,
                  0};
        // ctime changes on entry creation, rename and removal within a directory.
        if (directory)
            return true;
#if defined(__APPLE__)
        const auto changed = info.st_ctimespec;
#else
        const auto changed = info.st_ctim;
#endif
        result[3] = static_cast<std::uint64_t>(changed.tv_sec);
        result[4] = static_cast<std::uint64_t>(changed.tv_nsec);
        result[5] = static_cast<std::uint64_t>(info.st_size);
#endif
        return true;
    }

    bool version(SavedInputFile::Version& result) const {
#if defined(_WIN32)
        return SavedInputFile::native_version(m_handle, result);
#else
        return SavedInputFile::native_version(m_descriptor, result);
#endif
    }

    bool write(const std::string& bytes) const {
        return append(bytes) && flush();
    }

    bool append(std::string_view bytes) const {
        std::size_t offset = 0;
        // Each transfer is capped at 64 KiB; no payload-sized scratch allocation.
        while (offset < bytes.size()) {
#if defined(_WIN32)
            DWORD written = 0;
            const auto count =
                static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 65536));
            if (!::WriteFile(m_handle, bytes.data() + offset, count, &written, nullptr) ||
                written == 0)
                return false;
#else
            const auto count = std::min<std::size_t>(bytes.size() - offset, 65536);
            const auto written = ::write(m_descriptor, bytes.data() + offset, count);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return false;
#endif
            offset += static_cast<std::size_t>(written);
        }
        return true;
    }

    bool flush() const {
#if defined(_WIN32)
        return Detail::FlushSavedFile(m_handle);
#else
        ++DurabilityCounters().file_flushes;
        int flushed = 0;
        do {
            flushed = SyncSavedFile(m_descriptor);
        } while (flushed != 0 && errno == EINTR);
        return flushed == 0;
#endif
    }

    bool replace(const std::filesystem::path& destination);

    bool promote_seed(const std::filesystem::path& destination,
                      bool& occupied,
                      std::vector<std::string>* errors) {
        occupied = false;
        if (!matches_name())
            return refuse("staging reservation name no longer matches retained identity", errors);
#if defined(_WIN32)
        ++DurabilityCounters().write_through_moves;
        if (!::MoveFileExW(Filesystem::NativeFilePath(m_path).c_str(),
                           Filesystem::NativeFilePath(destination).c_str(),
                           Detail::SavedMoveFlags(MOVEFILE_WRITE_THROUGH))) {
            const DWORD error = ::GetLastError();
            occupied = error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS;
            return refuse("cannot exclusively promote staging reservation", errors);
        }
#else
            // Prefer native no-replace rename, including on filesystems without
            // hard links. The portable fallback also refuses every occupied leaf.
#if defined(__linux__)
        const int renamed = static_cast<int>(::syscall(SYS_renameat2,
                                                       AT_FDCWD,
                                                       m_path.c_str(),
                                                       AT_FDCWD,
                                                       destination.c_str(),
                                                       RENAME_NOREPLACE));
        if (renamed != 0 && errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
            occupied = errno == EEXIST;
            return refuse("cannot exclusively promote staging reservation", errors);
        }
        const bool needs_link = renamed != 0;
#elif defined(__APPLE__)
        if (::renamex_np(m_path.c_str(), destination.c_str(), RENAME_EXCL) != 0) {
            occupied = errno == EEXIST;
            return refuse("cannot exclusively promote staging reservation", errors);
        }
        constexpr bool needs_link = false;
#else
        constexpr bool needs_link = true;
#endif
        if (needs_link) {
            // An interruption between link and unlink leaves two names, both
            // of which recovery verifies against the durable reservation.
            if (::link(m_path.c_str(), destination.c_str()) != 0) {
                occupied = errno == EEXIST;
                return refuse("cannot exclusively promote staging reservation", errors);
            }
            if (!matches_name(2) || ::unlink(m_path.c_str()) != 0)
                return refuse("cannot retire staging reservation name", errors);
        }
#endif
        m_path = destination;
        return matches_name();
    }

    bool truncate_payload() const {
#if defined(_WIN32)
        LARGE_INTEGER start{};
        return ::SetFilePointerEx(m_handle, start, nullptr, FILE_BEGIN) && ::SetEndOfFile(m_handle);
#else
        return ::lseek(m_descriptor, 0, SEEK_SET) == 0 && ::ftruncate(m_descriptor, 0) == 0;
#endif
    }

    bool finish_write(RetainedAccess access, std::vector<std::string>* errors) {
        // Check close errors before use, then retain only the same file through
        // publication. A replacement observed during reopening is never adopted.
        StagingIdentity before{};
        if (!identity(before))
            return refuse("cannot identify staging file before closing writer", errors);
#if defined(_WIN32)
        const bool closed = ::CloseHandle(m_handle) != 0;
        m_handle = INVALID_HANDLE_VALUE;
        if (!closed)
            return refuse("cannot close staging writer", errors);
        // ReplaceFileW opens the replacement without sharing read/write/delete
        // access. Retain attributes only for a payload: a GENERIC_READ handle
        // conflicts even when that handle itself grants FILE_SHARE_DELETE.
        // Sidecars need read access but are never replacement payloads.
        m_handle =
            ::CreateFileW(Filesystem::NativeFilePath(m_path).c_str(),
                          access == RetainedAccess::Read ? GENERIC_READ : FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                          nullptr);
#else
        const bool closed = ::close(m_descriptor) == 0;
        m_descriptor = -1;
        if (!closed)
            return refuse("cannot close staging writer", errors);
        (void)access;
        m_descriptor = ::open(m_path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
#endif
        StagingIdentity after{};
#if defined(_WIN32)
        // Windows finalizes last-write time when the writing handle closes.
        // Creation time, identity and length must survive the reopen unchanged.
        if (identity(after) && std::equal(before.begin(), before.begin() + 4, after.begin()) &&
            before[5] == after[5])
            return true;
#else
        if (identity(after) && after == before)
            return true;
#endif
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_handle);
        m_handle = INVALID_HANDLE_VALUE;
#else
        if (m_descriptor >= 0)
            ::close(m_descriptor);
        m_descriptor = -1;
#endif
        return refuse("cannot retain unchanged staging identity after closing writer", errors);
    }

    bool read_record(std::string& bytes, std::uint64_t maximum = 512) const {
        StagingIdentity current{};
        // Ordinary ownership records admit 512 bytes; pair undo supplies its explicit bound.
        if (!identity(current) || current[5] > maximum || current[5] > bytes.max_size())
            return false;
        bytes.assign(static_cast<std::size_t>(current[5]), '\0');
#if defined(_WIN32)
        LARGE_INTEGER start{};
        if (!::SetFilePointerEx(m_handle, start, nullptr, FILE_BEGIN))
            return false;
#else
        if (::lseek(m_descriptor, 0, SEEK_SET) < 0)
            return false;
#endif
        std::size_t offset = 0;
        while (offset < bytes.size()) {
#if defined(_WIN32)
            DWORD received = 0;
            if (!::ReadFile(m_handle,
                            bytes.data() + offset,
                            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 65536)),
                            &received,
                            nullptr) ||
                received == 0)
                return false;
#else
            const auto received = ::read(m_descriptor,
                                         bytes.data() + offset,
                                         std::min<std::size_t>(bytes.size() - offset, 65536));
            if (received < 0 && errno == EINTR)
                continue;
            if (received <= 0)
                return false;
#endif
            offset += static_cast<std::size_t>(received);
        }
        StagingIdentity after{};
        return identity(after) && after == current;
    }

    bool matches_path(const std::filesystem::path& path, unsigned links = 1) const {
        StagingIdentity held{};
        FileIdentity named;
        if (!identity(held, false, links) || !ReadFileIdentity(path, named))
            return false;
#if defined(_WIN32)
        return named.volume == held[0] && named.index_high == held[1] && named.index_low == held[2];
#else
        return static_cast<std::uint64_t>(named.device) == held[0] &&
               static_cast<std::uint64_t>(named.inode) == held[1];
#endif
    }

    bool matches_name(unsigned links = 1) const {
        return matches_path(m_path, links);
    }

    void retain_publication_identity() {
#if defined(_WIN32)
        // Both first installation and journal creation publish through hard
        // links. A named payload handle keeps the source link delete-pending
        // even with delete sharing; retain only its identity before publication.
        const auto retained = CreatedWorldArtifacts::retain_file_identity(m_handle);
        const bool retired = close();
        m_handle = retained;
        if (!retired)
            throw std::runtime_error("Cannot close named staging payload handle.");
#endif
    }

    void record_artifact(CreatedWorldArtifacts& artifacts) {
        retain_publication_identity();
#if defined(_WIN32)
        artifacts.record_staged_file(m_path, m_handle);
#else
        artifacts.record_staged_file(m_path, m_descriptor);
#endif
        m_artifacts = &artifacts;
    }

    bool remove(unsigned links = 1, const BoundPublicationStage* stage = nullptr) {
        StagingIdentity held{};
        if (!identity(held, false, links) || !matches_name(links))
            return false;
#if defined(_WIN32)
        (void)stage;
        // Reopen only for delete access, verify against the retained identity,
        // then disposition targets that handle even if the name is substituted.
        const HANDLE retiring =
            ::CreateFileW(Filesystem::NativeFilePath(m_path).c_str(),
                          DELETE | FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                          nullptr);
        if (retiring == INVALID_HANDLE_VALUE)
            return false;
        BY_HANDLE_FILE_INFORMATION info{};
        const bool removed =
            ::GetFileInformationByHandle(retiring, &info) &&
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ==
                0 &&
            info.nNumberOfLinks > 0 && info.nNumberOfLinks <= links &&
            info.dwVolumeSerialNumber == held[0] && info.nFileIndexHigh == held[1] &&
            info.nFileIndexLow == held[2] && Detail::WindowsDisposeLink(retiring);
        // Keep retiring open while releasing the staged references, so identity
        // cannot be recycled between the removal and journal retirement.
        const bool finished = removed && finish_removal();
        const bool closed = ::CloseHandle(retiring) != 0;
        return finished && closed;
#else
        try {
            CreatedWorldArtifacts::remove_bound_entry(m_path, m_descriptor, false, stage);
            return finish_removal();
        } catch (const std::exception&) {
            return false;
        }
#endif
    }

    bool publish_bound(const std::filesystem::path& destination,
                       const BoundPublicationStage* stage = nullptr,
                       std::string* failure = nullptr) {
        try {
#if defined(_WIN32)
            // Exclusive publication reopens the named source without delete sharing.
            // Keep only an attributes-only, open-by-ID handle across that reopen.
            retain_publication_identity();
            CreatedWorldArtifacts::publish_bound_file(m_path, destination, m_handle, stage);
#else
            CreatedWorldArtifacts::publish_bound_file(m_path, destination, m_descriptor, stage);
#endif
            return true;
        } catch (const std::exception& error) {
            if (failure)
                *failure = error.what();
            return false;
        }
    }

    bool remove_bound(bool directory = false,
                      const BoundPublicationStage* stage = nullptr,
                      const detail::StableVolumeIdentity* expected_volume = nullptr) {
        try {
#if defined(_WIN32)
            if (expected_volume) {
                // Directory inspection has attributes-only access. Bind the final
                // deletion handle and verify the stable identity on that handle,
                // rather than letting a path reopen fall back to serial equality.
                StagingIdentity held{};
                if (!expected_volume->known() ||
                    !identity(held, directory, std::numeric_limits<unsigned>::max()))
                    return false;
                const HANDLE retiring =
                    ::CreateFileW(Filesystem::NativeFilePath(m_path).c_str(),
                                  FILE_READ_ATTRIBUTES | DELETE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
                if (retiring == INVALID_HANDLE_VALUE)
                    return false;
                Filesystem::NativeFileOwner retirement_owner(retiring);
                BY_HANDLE_FILE_INFORMATION info{};
                const bool verified =
                    ::GetFileType(retiring) == FILE_TYPE_DISK &&
                    ::GetFileInformationByHandle(retiring, &info) &&
                    (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                    ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory &&
                    (directory || info.nNumberOfLinks > 0) &&
                    WorldSaveService::ArtifactIdentity{
                        info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow} ==
                        WorldSaveService::ArtifactIdentity{held[0], held[1], held[2]} &&
                    detail::VolumeIdentityFromHandle(retiring) == *expected_volume;
                if (verified && stage && stage->report)
                    stage->report("crash-retirement-bound", m_path);
                const bool removed = verified && Detail::WindowsDisposeLink(retiring);
                const bool closed = ::CloseHandle(retirement_owner.release()) != 0;
                return removed && closed && close();
            }
            CreatedWorldArtifacts::remove_bound_entry(m_path, m_handle, directory, stage);
#else
            (void)expected_volume;
            CreatedWorldArtifacts::remove_bound_entry(m_path, m_descriptor, directory, stage);
#endif
            return close();
        } catch (const std::exception&) {
            return false;
        }
    }

    bool refuse(const char* reason, std::vector<std::string>* errors) const {
        AddError(errors,
                 std::string(reason) + ": " + Filesystem::GenericUtf8PathString(m_path) +
                     (m_open_error ? ": " + m_open_error.message() : ""));
        return false;
    }

private:
    bool finish_removal() {
        if (m_artifacts) {
            try {
#if defined(_WIN32)
                m_artifacts->forget_removed_staged_file(m_path, m_handle);
#else
                m_artifacts->forget_removed_staged_file(m_path, m_descriptor);
#endif
                m_artifacts = nullptr;
            } catch (const std::exception&) {
                return false;
            }
        }
        return close();
    }

    std::filesystem::path m_path;
    std::error_code m_open_error;
    CreatedWorldArtifacts* m_artifacts = nullptr;
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_descriptor = -1;
#endif
};

std::filesystem::path OwnershipPath(const std::filesystem::path& staging) {
    auto record = staging;
    record += ".owner";
    return record;
}

std::filesystem::path ClaimPath(const std::filesystem::path& staging) {
    auto record = staging;
    record += ".claim";
    return record;
}

StagingIdentity StablePayloadIdentity(const StagingIdentity& identity) {
    // An incomplete claim binds the reserved inode/file index, before its
    // contents and change stamps exist. Completed .owner records keep all six words.
    auto stable = identity;
    std::fill(stable.begin() + 3, stable.end(), 0);
    return stable;
}

std::string StagingOwnershipBytes(const std::filesystem::path& staging,
                                  const StagingIdentity& world_identity,
                                  const StagingIdentity& staging_identity,
                                  const StagingIdentity& instance_identity) {
    const auto filename = staging.filename();
    const auto& native_name = filename.native();
    // Native staging names are short ASCII; reject foreign names before UTF-8
    // conversion, including ill-formed native Unicode. The record is <= 512 bytes.
    if (native_name.size() > 256 ||
        std::any_of(native_name.begin(), native_name.end(), [](auto unit) {
            return static_cast<std::uint64_t>(unit) > 127;
        }))
        return {};
    const auto name = Filesystem::GenericUtf8PathString(filename);
    // Version 1 already stores only the directory's three stable identity words.
    // At most 408 bytes: 8 magic + 12 identity words + name length + 256 name
    // bytes + 32 instance bytes + checksum. This stays within the 512-byte reader bound.
    std::string bytes = "AROWN001";
    for (std::size_t index = 0; index < 3; ++index)
        AppendU64(bytes, world_identity[index]);
    for (const auto value : staging_identity)
        AppendU64(bytes, value);
    for (std::size_t index = 0; index < 3; ++index)
        AppendU64(bytes, instance_identity[index]);
    AppendU64(bytes, name.size());
    bytes += name;
    const auto instance_start = name.rfind('.');
    if (instance_start == std::string::npos || name.size() - instance_start - 1 != 32)
        return {};
    const auto instance = name.substr(instance_start + 1);
    if (instance.find_first_not_of("0123456789abcdef") != std::string::npos)
        return {};
    bytes += instance;
    std::uint64_t checksum = 14695981039346656037ull;
    for (const char byte : bytes) {
        checksum ^= static_cast<unsigned char>(byte);
        checksum *= 1099511628211ull;
    }
    AppendU64(bytes, checksum);
    return bytes;
}

bool ValidStagingOwnership(const std::filesystem::path& staging,
                           const StagingFile& payload,
                           const StagingFile& record,
                           std::string* reason = nullptr) {
    // This detects invalid/altered records, not deliberate valid fabrication by
    // an actor already able to write the save directory; that is outside scope.
    const auto parent =
        staging.has_parent_path() ? staging.parent_path() : std::filesystem::path(".");
    const StagingFile directory(parent, StagingFile::Mode::Directory);
    StagingIdentity world_identity{}, staging_identity{}, instance_identity{};
    std::string recorded;
    const auto refuse = [reason](const char* message) {
        if (reason)
            *reason = message;
        return false;
    };
    if (!payload.matches_name())
        return refuse("staging payload name no longer matches retained identity");
    if (!record.matches_name())
        return refuse("staging ownership name no longer matches retained identity");
    if (!directory.identity(world_identity, true))
        return refuse("cannot identify staging save directory during ownership validation");
    if (!payload.identity(staging_identity))
        return refuse("cannot identify staging payload during ownership validation");
    if (!record.identity(instance_identity))
        return refuse("cannot identify staging ownership instance during validation");
    if (!record.read_record(recorded))
        return refuse("cannot read complete unchanged staging ownership within 512-byte limit");
    const auto expected =
        StagingOwnershipBytes(staging, world_identity, staging_identity, instance_identity);
    if (expected.empty())
        return refuse("cannot encode staging ownership filename or instance during validation");
    if (recorded != expected)
        return refuse(
            "staging ownership bytes do not match directory, payload, instance or filename");
    return true;
}

bool ReclaimOwnedLedgerStaging(const std::filesystem::path& staging) {
    StagingFile payload(staging, StagingFile::Mode::Inspect);
    StagingFile record(OwnershipPath(staging), StagingFile::Mode::Inspect);
    if (!ValidStagingOwnership(staging, payload, record))
        return false;
    if (!payload.remove())
        return payload.refuse("cannot reclaim verified abandoned staging payload", nullptr);
    if (!record.remove())
        record.refuse("cannot reclaim staging ownership after payload removal", nullptr);
    FlushRemovalDirectory(staging, nullptr);
    return true;
}

bool ValidOrphanedStagingOwnership(const std::filesystem::path& staging,
                                   const StagingFile& record,
                                   StagingIdentity* payload_identity = nullptr) {
    const auto parent =
        staging.has_parent_path() ? staging.parent_path() : std::filesystem::path(".");
    const StagingFile directory(parent, StagingFile::Mode::Directory);
    StagingIdentity world_identity{}, staging_identity{}, instance_identity{};
    std::string recorded;
    if (!record.matches_name() || !directory.identity(world_identity, true) ||
        !record.identity(instance_identity) || !record.read_record(recorded))
        return false;
    // Only the historical payload identity is unavailable after publication.
    // Read its six fixed-width fields within the admitted 512-byte record, then
    // require the entire canonical encoding, including all remaining bindings.
    constexpr std::size_t kPayloadIdentityOffset = 8 + 3 * 8;
    if (recorded.size() < kPayloadIdentityOffset + staging_identity.size() * 8)
        return false;
    for (std::size_t index = 0; index < staging_identity.size(); ++index)
        staging_identity[index] = ReadU64(reinterpret_cast<const unsigned char*>(
            recorded.data() + kPayloadIdentityOffset + index * 8));
    const auto expected =
        StagingOwnershipBytes(staging, world_identity, staging_identity, instance_identity);
    if (expected.empty() || recorded != expected)
        return false;
    if (payload_identity)
        *payload_identity = staging_identity;
    return true;
}

bool StagingPathMissing(const std::filesystem::path& staging) {
    // A failed open is not absence: preserve inaccessible and nonregular leaves,
    // including dangling symlinks and reparse points.
    const auto refuse = [&staging](const char* reason) {
        AddError(nullptr, std::string(reason) + ": " + Filesystem::GenericUtf8PathString(staging));
        return false;
    };
#if defined(_WIN32)
    const HANDLE leaf = ::CreateFileW(Filesystem::NativeFilePath(staging).c_str(),
                                      FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                      nullptr);
    if (leaf != INVALID_HANDLE_VALUE) {
        if (!::CloseHandle(leaf))
            return refuse("cannot close staging leaf inspection handle during orphan cleanup");
        return refuse("preserving staging ownership: payload leaf is still present");
    }
    const DWORD error = ::GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
        return true;
#else
    struct stat named {};
    if (::lstat(staging.c_str(), &named) == 0)
        return refuse("preserving staging ownership: payload leaf is still present");
    if (errno == ENOENT)
        return true;
#endif
    return refuse("cannot inspect staging payload leaf during orphan cleanup");
}

bool ReclaimOrphanedLedgerStaging(const std::filesystem::path& staging) {
    StagingFile record(OwnershipPath(staging), StagingFile::Mode::Inspect);
    if (!ValidOrphanedStagingOwnership(staging, record) || !StagingPathMissing(staging))
        return false;
    if (!record.remove())
        return record.refuse("cannot reclaim verified orphaned staging ownership", nullptr);
    FlushRemovalDirectory(staging, nullptr);
    return true;
}

bool ReclaimClaimedLedgerStaging(const std::filesystem::path& staging) {
    StagingFile claim(ClaimPath(staging), StagingFile::Mode::Inspect);
    StagingIdentity reserved{};
    if (!ValidOrphanedStagingOwnership(staging, claim, &reserved) ||
        reserved != StablePayloadIdentity(reserved) || (reserved[1] == 0 && reserved[2] == 0))
        return false;
    StagingFile payload(staging, StagingFile::Mode::Inspect);
    StagingIdentity present{};
    if (payload.identity(present, false, 2)) {
        if (StablePayloadIdentity(present) != reserved || !payload.matches_name(2))
            return false;
        // A POSIX interruption between link and unlink leaves both names of
        // the reservation. Permit two links only when BOTH names prove that
        // exact inode; an unrelated hard link is never sufficient.
        StagingFile seed(OwnershipPath(staging), StagingFile::Mode::Inspect);
        StagingIdentity seed_identity{};
        if (seed.identity(seed_identity, false, 2) &&
            StablePayloadIdentity(seed_identity) == reserved) {
            if (!seed.remove(2) || !seed.close())
                return false;
        }
        if (!payload.remove() || !payload.close())
            return false;
        // A completed record is removable by the ordinary orphan validator.
        // A partial or substituted completion remains unprovable and survives.
        ReclaimOrphanedLedgerStaging(staging);
    } else if (!StagingPathMissing(staging)) {
        return false;
    } else {
        ReclaimOrphanedLedgerStaging(staging);
    }
    if (!claim.remove())
        return claim.refuse("cannot reclaim verified staging claim", nullptr);
    FlushRemovalDirectory(staging, nullptr);
    return true;
}

std::filesystem::path NextLedgerTempPath(const std::filesystem::path& destination) {
    auto path = NextRegionTempPath(destination);
    std::random_device entropy;
    // A 128-bit suffix avoids predictable collisions after sequence/PID reuse.
    constexpr char digits[] = "0123456789abcdef";
    std::string instance;
    instance.reserve(32);
    for (int word = 0; word < 4; ++word) {
        const auto value = static_cast<std::uint32_t>(entropy());
        for (int shift = 28; shift >= 0; shift -= 4)
            instance.push_back(digits[(value >> shift) & 15u]);
    }
    path += "." + instance;
    return path;
}

class LedgerStaging {
public:
    explicit LedgerStaging(const std::filesystem::path& destination)
        : m_path(NextLedgerTempPath(destination))
        , m_payload(OwnershipPath(m_path), StagingFile::Mode::Create)
        , m_claim(ClaimPath(m_path), StagingFile::Mode::Create)
        , m_record(OwnershipPath(m_path), StagingFile::Mode::Deferred) {}
    ~LedgerStaging() {
        // Only remove objects created by this call. A substituted payload or
        // record has lost proof and both occupants must survive untouched.
        bool payload_remains = false;
        if (m_ready) {
            if (!ValidStagingOwnership(m_path, m_payload, m_record)) {
                payload_remains = true;
                m_record.refuse("preserving staging pair: ownership changed before rollback",
                                nullptr);
            } else if (!m_payload.remove()) {
                payload_remains = true;
                m_payload.refuse("cannot remove verified staging payload during rollback", nullptr);
            } else if (!m_record.remove()) {
                m_record.refuse("cannot remove staging ownership after payload rollback", nullptr);
            }
        } else {
            if (m_payload_created && !m_payload.remove()) {
                payload_remains = true;
                m_payload.refuse("cannot remove newly created staging payload", nullptr);
            }
            if (m_record_created && !m_record.remove())
                m_record.refuse("cannot remove newly created staging ownership", nullptr);
        }
        if (!payload_remains && m_claim_created && !m_claim.remove())
            m_claim.refuse("cannot remove newly created staging claim", nullptr);
    }
    LedgerStaging(const LedgerStaging&) = delete;
    LedgerStaging& operator=(const LedgerStaging&) = delete;

    bool available(std::vector<std::string>* errors) {
        StagingIdentity payload_identity{}, claim_identity{};
        m_payload_created = m_payload.identity(payload_identity);
        m_claim_created = m_claim.identity(claim_identity);
        if (!m_payload_created)
            return m_payload.refuse("cannot exclusively create and identify staging payload",
                                    errors);
        if (!m_claim_created)
            return m_claim.refuse("cannot exclusively create and identify staging ownership",
                                  errors);
        return true;
    }
    bool prepare(const std::string& bytes, std::vector<std::string>* errors) {
        const auto parent =
            m_path.has_parent_path() ? m_path.parent_path() : std::filesystem::path(".");
        const StagingFile directory(parent, StagingFile::Mode::Directory);
        StagingIdentity world_identity{}, staging_identity{}, instance_identity{}, claim_identity{};
        if (!directory.identity(world_identity, true))
            return directory.refuse("cannot identify staging save directory", errors);
        if (!m_payload.identity(instance_identity) || !m_claim.identity(claim_identity))
            return m_record.refuse("cannot identify staging ownership instance", errors);
        // The future payload starts as a small, self-identifying ownership
        // record. No ledger bytes exist until its identity is durably claimed.
        const auto seed = StagingOwnershipBytes(m_path, world_identity, {}, instance_identity);
        const auto claim = StagingOwnershipBytes(
            m_path, world_identity, StablePayloadIdentity(instance_identity), claim_identity);
        if (seed.empty() || claim.empty())
            return m_claim.refuse("cannot encode staging ownership filename or instance", errors);
        if (!m_payload.write(seed) || !m_claim.write(claim))
            return m_claim.refuse("cannot write and flush staging claim", errors);
        if (!m_claim.finish_write(StagingFile::RetainedAccess::Read, errors) ||
            !FlushAncestorEntries(m_path, errors) || !FlushRemovalDirectory(m_path, errors))
            return false;
        if (!m_payload.promote_seed(m_path, m_occupied, errors) ||
            !FlushRemovalDirectory(m_path, errors))
            return false;
        if (!m_payload.truncate_payload() || !m_payload.write(bytes))
            return m_payload.refuse("cannot write and flush staging payload", errors);
        if (!m_payload.finish_write(StagingFile::RetainedAccess::Identity, errors))
            return false;
        if (!m_payload.identity(staging_identity))
            return m_payload.refuse("cannot identify completed staging payload", errors);
        m_record.open(StagingFile::Mode::Create);
        m_record_created = m_record.identity(instance_identity);
        if (!m_record_created)
            return m_record.refuse("cannot exclusively create and identify staging completion",
                                   errors);
        // The record is still empty here. Its size and change stamps move as it is
        // written, so bind only the device and file index, which are what the
        // encoder and every validator compare.
        instance_identity = StablePayloadIdentity(instance_identity);
        const auto ownership =
            StagingOwnershipBytes(m_path, world_identity, staging_identity, instance_identity);
        if (ownership.empty())
            return m_record.refuse("cannot encode staging ownership filename or instance", errors);
        if (!m_record.write(ownership))
            return m_record.refuse("cannot write and flush staging ownership", errors);
        if (!m_record.finish_write(StagingFile::RetainedAccess::Read, errors) ||
            !FlushRemovalDirectory(m_path, errors))
            return false;
        m_ready = true;
        // Keep the durable stable-identity claim until completion is durable;
        // a torn completion write can never strand a ledger-sized payload.
        if (!m_claim.remove())
            return m_claim.refuse("cannot retire completed staging claim", errors);
        m_claim_created = false;
        // Windows does not retire a delete-pending name until the last handle
        // closes. Hooks and publication must not observe that name as a payload.
        if (!m_claim.close())
            return m_claim.refuse("cannot close retired staging claim", errors);
        if (!FlushRemovalDirectory(m_path, errors))
            return false;
        return true;
    }
    bool valid(std::vector<std::string>* errors) const {
        if (!m_ready)
            return m_record.refuse("staging ownership has not been prepared", errors);
        std::string reason;
        if (!ValidStagingOwnership(m_path, m_payload, m_record, &reason))
            return m_record.refuse(reason.c_str(), errors);
        return true;
    }
    bool occupied() const {
        return m_occupied;
    }
    const std::filesystem::path& path() const {
        return m_path;
    }
    StagingFile& payload() {
        return m_payload;
    }
    void record_payload(CreatedWorldArtifacts& artifacts) {
        // Register only the validated attempt immediately before publication.
        // Staging still owns identity-checked payload/sidecar cleanup on failure;
        // the journal tolerates the absent temporary and owns the published file.
        m_payload.record_artifact(artifacts);
    }
    bool installed_at(const std::filesystem::path& destination, unsigned links = 1) const {
        return m_payload.matches_path(destination, links);
    }
    void published(std::vector<std::string>* errors) {
        // The payload was renamed (including a post-rename flush failure).
        // The caller's live ledger is never retired through this handle.
        m_ready = false;
        m_payload_created = false;
        if (m_record.remove())
            m_record_created = false;
        else
            m_record.refuse("cannot remove staging ownership after publication", errors);
        FlushRemovalDirectory(m_path, errors);
    }

private:
    std::filesystem::path m_path;
    StagingFile m_payload;
    StagingFile m_claim;
    StagingFile m_record;
    bool m_payload_created = false;
    bool m_record_created = false;
    bool m_claim_created = false;
    bool m_ready = false;
    bool m_occupied = false;
};

bool StagingNameHasPrefix(const std::filesystem::path& name, const std::filesystem::path& prefix) {
    const auto& native_name = name.native();
    const auto& native_prefix = prefix.native();
    if (native_name.size() < native_prefix.size())
        return false;
    return std::equal(
        native_prefix.begin(), native_prefix.end(), native_name.begin(), [](auto left, auto right) {
#if defined(_WIN32)
            // Generated names are ASCII. Recognize their case aliases
            // before choosing ownership-aware cleanup on Windows.
            const auto fold = [](auto unit) {
                return unit >= 'A' && unit <= 'Z' ? unit + ('a' - 'A') : unit;
            };
            return fold(left) == fold(right);
#else
                          return left == right;
#endif
        });
}

bool StagingNameEquals(const std::filesystem::path& name, const std::filesystem::path& expected) {
    return name.native().size() == expected.native().size() && StagingNameHasPrefix(name, expected);
}

// SaveGuard spans enumeration through replacement/removal for every writer.
// Existing staging belongs to a completed or terminated save, never another
// active in-process writer. Independently launched processes sharing a save
// directory are outside the persistence ownership contract. Best effort: one
// pass over the staging directory, outside strict save scans.
std::size_t ReclaimAbandonedStaging(const std::filesystem::path& destination,
                                    bool world_owned = false) {
    std::error_code list_error;
    const auto directory =
        destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    // Compare native filename code units, including Unicode on Windows.
    const auto prefix = destination.filename().native() + std::filesystem::path(".tmp.").native();
    std::size_t reclaimed = 0;
    auto it = PublicationFilesystem::DirectoryEntries(directory, list_error);
    if (list_error)
        return 0;
    for (const PublicationFilesystem::DirectoryIterator end; !list_error && it != end;
         it.increment(list_error)) {
        const auto entry_path = PublicationFilesystem::EntryPath(directory, *it);
        if (!StagingNameHasPrefix(entry_path.filename(), prefix))
            continue;
        if (StagingNameEquals(destination.filename(), "active-regions.arl")) {
            if (StagingNameEquals(entry_path.extension(), ".claim")) {
                auto staging = entry_path;
                staging.replace_extension();
                if (ReclaimClaimedLedgerStaging(staging))
                    ++reclaimed;
            } else if (StagingNameEquals(entry_path.extension(), ".owner")) {
                auto staging = entry_path;
                staging.replace_extension();
                if (ReclaimOrphanedLedgerStaging(staging))
                    ++reclaimed;
            } else if (ReclaimOwnedLedgerStaging(entry_path))
                ++reclaimed;
            continue;
        }
        if (world_owned) {
            const auto completed =
                SaveTransaction::complete_owned_removal(entry_path, nullptr, false);
            if (completed.has_value()) {
                if (*completed)
                    ++reclaimed;
                continue;
            }
        }
        StagingFile abandoned(entry_path, StagingFile::Mode::Inspect);
        StagingIdentity identity{};
        if (abandoned.identity(identity) && abandoned.remove_bound())
            ++reclaimed;
    }
    return reclaimed;
}

bool PublishProtectedMember(const std::filesystem::path& temp,
                            const std::filesystem::path& destination,
                            const std::array<std::uint64_t, 3>& expected,
                            const std::array<std::uint64_t, 3>& incoming,
                            std::vector<std::string>* errors,
                            const BoundPublicationStage* source_stage = nullptr,
                            const BoundPublicationStage* retired_stage = nullptr,
                            const detail::StableVolumeIdentity* retired_volume = nullptr) {
    // Explicit stages belong to journal replay, whose recorded identities and
    // rollback slots are authoritative even if a live writer remains registered.
    const bool recorded_restoration = source_stage || retired_stage;
    BoundPublicationStage source_slot, retired_slot;
    if (!recorded_restoration &&
        SaveTransaction::publication_stages(destination, source_slot, retired_slot)) {
        source_stage = &source_slot;
        retired_stage = &retired_slot;
    }
    StagingFile source(temp, StagingFile::Mode::Inspect);
    StagingIdentity source_identity{};
    if (!source.identity(source_identity) ||
        !std::equal(incoming.begin(), incoming.end(), source_identity.begin())) {
        AddError(errors, "snapshot incoming publication ownership changed");
        return false;
    }
    if (expected != std::array<std::uint64_t, 3>{}) {
        const auto completed = recorded_restoration
                                   ? std::optional<bool>{}
                                   : SaveTransaction::complete_owned_removal(destination, errors);
        if (completed.has_value()) {
            if (!*completed)
                return false;
        } else {
            StagingFile current(destination, StagingFile::Mode::Inspect);
            StagingIdentity actual{};
#if defined(_WIN32)
            if (retired_volume && !retired_volume->known()) {
                AddError(errors, "snapshot publication stable volume unknown");
                return false;
            }
#endif
            if (!current.identity(actual) ||
                !std::equal(expected.begin(), expected.end(), actual.begin()) ||
                (retired_volume && retired_volume->known() &&
                 current.stable_volume() != *retired_volume) ||
                !current.remove_bound(false, retired_stage, retired_volume)) {
                AddError(errors, "snapshot publication occupant changed");
                return false;
            }
        }
        report_snapshot_step("after-retire", destination);
    }
    std::string failure;
    if (!source.publish_bound(destination, source_stage, &failure)) {
        AddError(errors,
                 "cannot exclusively publish protected snapshot member: " +
                     Filesystem::GenericUtf8PathString(destination) + ": " + failure);
        return false;
    }
    return !source_stage ||
           WorldSaveService::durable_flush_directory(source_stage->directory, errors);
}

struct WrittenRegionDigest {
    MemberDigest digest;
    SavedInputFile::Version version{};
    std::shared_ptr<detail::RegionWriteWatch> watch;
    std::int64_t validation_started = 0;
    std::uint64_t observation_revision = 0;
};

#if defined(_WIN32)

std::string WindowsErrorMessage(DWORD error) {
    return std::error_code(static_cast<int>(error), std::system_category()).message();
}

bool WriteDurableRegionTemp(const std::filesystem::path& destination,
                            const std::string& bytes,
                            std::filesystem::path& out_temp,
                            std::vector<std::string>* errors,
                            CreatedWorldArtifacts* artifacts = nullptr,
                            WorldSaveService::ArtifactIdentity* identity = nullptr,
                            WrittenRegionDigest* written_region = nullptr) {
    LUMIN_PROFILE_ZONE_N("File save write");
    // At most one probe per path component, plus 128 occupied temporary names.
    auto staging = destination;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 128;) {
        out_temp = NextRegionTempPath(staging);
        if (artifacts)
            artifacts->reserve_file(out_temp);
        file = ::CreateFileW(Filesystem::NativeFilePath(out_temp).c_str(),
                             GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                             artifacts ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE : 0,
                             nullptr,
                             CREATE_NEW,
                             // The complete payload is flushed below before publication.
                             FILE_ATTRIBUTE_NORMAL,
                             nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            try {
                if (artifacts)
                    artifacts->file_created(out_temp, file);
                report_snapshot_step("crash-staging-created", out_temp);
            } catch (...) {
                ::CloseHandle(file);
                throw;
            }
            break;
        }
        const DWORD error = ::GetLastError();
        if (artifacts)
            artifacts->abandon_file_reservation();
        if (!artifacts && (error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND)) {
            const auto parent = staging.parent_path();
            if (!parent.empty() && parent != parent.parent_path()) {
                staging = parent.parent_path() / staging.filename();
                continue;
            }
        }
        if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
            ++attempt;
            continue;
        }
        AddError(errors,
                 "failed to create temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " +
                     WindowsErrorMessage(error));
        return false;
    }
    if (file == INVALID_HANDLE_VALUE) {
        AddError(errors,
                 "failed to allocate a unique temporary region file for: " +
                     Filesystem::GenericUtf8PathString(destination));
        return false;
    }

    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t remaining = bytes.size() - offset;
        const DWORD requested = static_cast<DWORD>(
            std::min<std::size_t>(remaining, static_cast<std::size_t>(0xffffffffu)));
        DWORD written = 0;
        if (!::WriteFile(file, bytes.data() + offset, requested, &written, nullptr) ||
            written == 0) {
            DWORD error = ::GetLastError();
            if (error == ERROR_SUCCESS) {
                error = ERROR_WRITE_FAULT;
            }
            ::CloseHandle(file);
            RemoveTemporaryFile(out_temp, artifacts);
            AddError(errors,
                     "failed to write temporary region file: " +
                         Filesystem::GenericUtf8PathString(out_temp) + ": " +
                         WindowsErrorMessage(error));
            return false;
        }
        offset += written;
        try {
            report_snapshot_step("crash-staging-written", out_temp);
        } catch (...) {
            ::CloseHandle(file);
            throw;
        }
    }

    bool stable_write_time = false;
    if (written_region) {
        // Win32 can defer automatic last-write updates until the write handle
        // closes. Set the completed write time while the staging file is still
        // exclusive so that its version can be verified again after close.
        FILETIME write_time{};
        ::GetSystemTimeAsFileTime(&write_time);
        stable_write_time = ::SetFileTime(file, nullptr, nullptr, &write_time) != 0;
    }
    if (!Detail::FlushSavedFile(file)) {
        const DWORD error = ::GetLastError();
        ::CloseHandle(file);
        RemoveTemporaryFile(out_temp, artifacts);
        AddError(errors,
                 "failed to durably flush temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " +
                     WindowsErrorMessage(error));
        return false;
    }
    if (stable_write_time && SavedInputFile::native_version(file, written_region->version)) {
        if (!written_region->watch->arm(file))
            written_region->watch.reset();
    }
    if (identity) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(file, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) !=
                0 ||
            (info.nFileIndexHigh == 0 && info.nFileIndexLow == 0)) {
            ::CloseHandle(file);
            AddError(errors, "cannot identify created snapshot staging file");
            return false;
        }
        *identity = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    }
    if (!::CloseHandle(file)) {
        const DWORD error = ::GetLastError();
        RemoveTemporaryFile(out_temp, artifacts);
        AddError(errors,
                 "failed to close temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " +
                     WindowsErrorMessage(error));
        return false;
    }
    return true;
}

bool ReplaceRegionFileAtomically(const std::filesystem::path& temp,
                                 const std::filesystem::path& destination,
                                 std::vector<std::string>* errors,
                                 CreatedWorldArtifacts* artifacts = nullptr,
                                 StagingFile* retained_payload = nullptr,
                                 bool durable_namespace = true) {
    LUMIN_PROFILE_ZONE_N("File save replace");
    if (durable_namespace) {
        if (!FlushAncestorEntries(destination, errors))
            return false;
    }
    const auto publish = LockPublication(destination);
    if (!AllowPublication(destination, false, errors) ||
        !SaveTransaction::check_publication_target(destination, errors))
        return false;
    if (!durable_namespace && (!retained_payload || !retained_payload->matches_name()))
        return false;
    if (artifacts) {
        artifacts->publish_file(temp, destination);
        return true;
    }
    std::array<std::uint64_t, 3> expected{}, incoming{};
    if (durable_namespace &&
        SaveTransaction::publication_identity(destination, expected, incoming)) {
        if (retained_payload)
            retained_payload->retain_publication_identity();
        return PublishProtectedMember(temp, destination, expected, incoming, errors);
    }
    const DWORD attributes = ::GetFileAttributesW(Filesystem::NativeFilePath(destination).c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES || !durable_namespace) {
        if (retained_payload && durable_namespace)
            retained_payload->retain_publication_identity();
        // Payload and transaction undo bytes are flushed before publication.
        // ReplaceFileW does not support write-through; use the supported same-volume move.
        const DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
        ++DurabilityCounters().write_through_moves;
        if (::MoveFileExW(Filesystem::NativeFilePath(temp).c_str(),
                          Filesystem::NativeFilePath(destination).c_str(),
                          Detail::SavedMoveFlags(flags)))
            return true;
        const DWORD error = ::GetLastError();
        AddError(errors,
                 "failed to atomically replace region file: " +
                     Filesystem::GenericUtf8PathString(destination) + ": " +
                     WindowsErrorMessage(error));
        return false;
    }

    const DWORD attributes_error = ::GetLastError();
    if (attributes_error != ERROR_FILE_NOT_FOUND && attributes_error != ERROR_PATH_NOT_FOUND) {
        AddError(errors,
                 "failed to inspect region file before replacement: " +
                     Filesystem::GenericUtf8PathString(destination) + ": " +
                     WindowsErrorMessage(attributes_error));
        return false;
    }
    // First install retires a hard-link source, so release its named handle
    // while keeping the retained publication identity.
    if (retained_payload)
        retained_payload->retain_publication_identity();
    auto file = ::CreateFileW(Filesystem::NativeFilePath(temp).c_str(),
                              GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr,
                              OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        AddError(errors, "cannot bind file installation: " + WindowsErrorMessage(::GetLastError()));
        return false;
    }
    try {
        file =
            Detail::WindowsPublishWithoutReplacement(std::exchange(file, INVALID_HANDLE_VALUE),
                                                     temp,
                                                     destination,
                                                     GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES);
        // Flush the published object's data and metadata through its bound link.
        if (!Detail::FlushSavedFile(file))
            throw std::system_error(static_cast<int>(::GetLastError()),
                                    std::system_category(),
                                    "Cannot flush installed file");
    } catch (const std::exception& error) {
        if (file != INVALID_HANDLE_VALUE)
            ::CloseHandle(file);
        AddError(errors, "failed to atomically install region file: " + std::string(error.what()));
        return false;
    }
    ::CloseHandle(file);
    return true;
}

#else

std::string PosixErrorMessage(int error) {
    return std::error_code(error, std::generic_category()).message();
}

bool WriteDurableRegionTemp(const std::filesystem::path& destination,
                            const std::string& bytes,
                            std::filesystem::path& out_temp,
                            std::vector<std::string>* errors,
                            CreatedWorldArtifacts* artifacts = nullptr,
                            WorldSaveService::ArtifactIdentity* identity = nullptr,
                            WrittenRegionDigest* written_region = nullptr) {
    LUMIN_PROFILE_ZONE_N("File save write");
    // At most one probe per path component, plus 128 occupied temporary names.
    auto staging = destination;
    int file = -1;
    for (int attempt = 0; attempt < 128;) {
        out_temp = NextRegionTempPath(staging);
        if (artifacts)
            artifacts->reserve_file(out_temp);
        file = ::open(out_temp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (file >= 0) {
            try {
                if (artifacts)
                    artifacts->file_created(out_temp, file);
                if (written_region && !written_region->watch->arm(file))
                    written_region->watch.reset();
                report_snapshot_step("crash-staging-created", out_temp);
            } catch (...) {
                ::close(file);
                throw;
            }
            break;
        }
        const int error = errno;
        if (artifacts)
            artifacts->abandon_file_reservation();
        if (!artifacts && error == ENOENT) {
            const auto parent = staging.parent_path();
            if (!parent.empty() && parent != parent.parent_path()) {
                staging = parent.parent_path() / staging.filename();
                continue;
            }
        }
        if (error == EEXIST) {
            ++attempt;
            continue;
        }
        AddError(errors,
                 "failed to create temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " + PosixErrorMessage(error));
        return false;
    }
    if (file < 0) {
        AddError(errors,
                 "failed to allocate a unique temporary region file for: " +
                     Filesystem::GenericUtf8PathString(destination));
        return false;
    }

    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t remaining = bytes.size() - offset;
        const std::size_t requested = std::min<std::size_t>(
            remaining, static_cast<std::size_t>((std::numeric_limits<ssize_t>::max)()));
        const ssize_t written = ::write(file, bytes.data() + offset, requested);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            const int error = written < 0 ? errno : EIO;
            ::close(file);
            RemoveTemporaryFile(out_temp, artifacts);
            AddError(errors,
                     "failed to write temporary region file: " +
                         Filesystem::GenericUtf8PathString(out_temp) + ": " +
                         PosixErrorMessage(error));
            return false;
        }
        offset += static_cast<std::size_t>(written);
        if (written_region && offset == bytes.size() &&
            !SavedInputFile::native_version(file, written_region->version))
            written_region->version = {};
        try {
            report_snapshot_step("crash-staging-written", out_temp);
        } catch (...) {
            ::close(file);
            throw;
        }
    }

    ++DurabilityCounters().file_flushes;
    while (SyncSavedFile(file) != 0) {
        if (errno == EINTR) {
            continue;
        }
        const int error = errno;
        ::close(file);
        RemoveTemporaryFile(out_temp, artifacts);
        AddError(errors,
                 "failed to durably flush temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " + PosixErrorMessage(error));
        return false;
    }
    if (identity) {
        struct stat info {};
        if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_ino == 0) {
            ::close(file);
            AddError(errors, "cannot identify created snapshot staging file");
            return false;
        }
        *identity = {
            static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0};
    }
    if (::close(file) != 0) {
        const int error = errno;
        RemoveTemporaryFile(out_temp, artifacts);
        AddError(errors,
                 "failed to close temporary region file: " +
                     Filesystem::GenericUtf8PathString(out_temp) + ": " + PosixErrorMessage(error));
        return false;
    }
    return true;
}

bool FlushDirectoryEntry(const std::filesystem::path& directory_path,
                         std::vector<std::string>* errors);

bool ReplaceRegionFileAtomically(const std::filesystem::path& temp,
                                 const std::filesystem::path& destination,
                                 std::vector<std::string>* errors,
                                 CreatedWorldArtifacts* artifacts = nullptr,
                                 StagingFile* retained_payload = nullptr,
                                 bool durable_namespace = true) {
    LUMIN_PROFILE_ZONE_N("File save replace");
    if (durable_namespace) {
        if (!FlushAncestorEntries(destination, errors))
            return false;
    }
    // Only publication excludes open readers, matching Windows semantics. Flush
    // both directory entries after releasing that lock when staging is elsewhere.
    {
        const auto publish = LockPublication(destination);
        if (!AllowPublication(destination, false, errors) ||
            !SaveTransaction::check_publication_target(destination, errors))
            return false;
        if (!durable_namespace && (!retained_payload || !retained_payload->matches_name()))
            return false;
        if (artifacts) {
            artifacts->publish_file(temp, destination);
        } else {
            std::array<std::uint64_t, 3> expected{}, incoming{};
            const bool protected_member =
                durable_namespace &&
                SaveTransaction::publication_identity(destination, expected, incoming);
            if (protected_member &&
                !PublishProtectedMember(temp, destination, expected, incoming, errors))
                return false;
            if (!protected_member && std::rename(temp.c_str(), destination.c_str()) != 0) {
                const int error = errno;
                AddError(errors,
                         "failed to atomically replace region file: " +
                             Filesystem::GenericUtf8PathString(destination) + ": " +
                             PosixErrorMessage(error));
                return false;
            }
        }
    }

    if (!durable_namespace)
        return true;

    // Persist the directory entry update as well as the replacement bytes.
    // Without this fsync, rename is atomically visible to live processes but a
    // power loss may resurrect the prior directory entry on some filesystems.
    const std::filesystem::path parent =
        destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    if (ConsumeDirectoryFlushFailureForTesting()) {
        AddError(errors,
                 "region file was replaced but its directory flush failed (test seam): " +
                     Filesystem::GenericUtf8PathString(parent));
        return false;
    }
    if (detail::DirectoryFlushBatch::defer(parent)) {
        detail::DirectoryFlushBatch::defer(temp.has_parent_path() ? temp.parent_path()
                                                                  : std::filesystem::path("."));
        return true;
    }
    ++DurabilityCounters().directory_flushes;
    int directory_flags = O_RDONLY;
#if defined(O_DIRECTORY)
    directory_flags |= O_DIRECTORY;
#endif
    const int directory = ::open(parent.c_str(), directory_flags);
    if (directory < 0) {
        const int error = errno;
        AddError(
            errors,
            "region file was replaced but its directory could not be opened for durable flush: " +
                Filesystem::GenericUtf8PathString(parent) + ": " + PosixErrorMessage(error));
        return false;
    }
    while (SyncSavedFile(directory) != 0) {
        if (errno == EINTR)
            continue;
        const int error = errno;
        ::close(directory);
        AddError(errors,
                 "region file was replaced but its directory flush failed: " +
                     Filesystem::GenericUtf8PathString(parent) + ": " + PosixErrorMessage(error));
        return false;
    }
    if (::close(directory) != 0) {
        const int error = errno;
        AddError(errors,
                 "region directory close failed after durable replacement: " +
                     Filesystem::GenericUtf8PathString(parent) + ": " + PosixErrorMessage(error));
        return false;
    }
    return temp.parent_path() == destination.parent_path() ||
           FlushDirectoryEntry(
               temp.has_parent_path() ? temp.parent_path() : std::filesystem::path("."), errors);
}

// Flushes the directory that holds a newly created entry so the entry survives
// power loss.
bool FlushDirectoryEntry(const std::filesystem::path& directory_path,
                         std::vector<std::string>* errors) {
    if (ConsumeDirectoryFlushFailureForTesting()) {
        AddError(errors,
                 "directory flush failed (test seam): " +
                     Filesystem::GenericUtf8PathString(directory_path));
        return false;
    }
    if (detail::DirectoryFlushBatch::defer(directory_path))
        return true;
    const auto observation_revision = snapshot_observation_revision();
    ++DurabilityCounters().directory_flushes;
    int directory_flags = O_RDONLY;
#if defined(O_DIRECTORY)
    directory_flags |= O_DIRECTORY;
#endif
    const int directory = ::open(directory_path.c_str(), directory_flags);
    if (directory < 0) {
        const int error = errno;
        AddError(errors,
                 "cannot open directory for durable flush: " +
                     Filesystem::GenericUtf8PathString(directory_path) + ": " +
                     PosixErrorMessage(error));
        return false;
    }
    while (SyncSavedFile(directory) != 0) {
        if (errno == EINTR) {
            continue;
        }
        const int error = errno;
        ::close(directory);
        AddError(errors,
                 "directory flush failed: " + Filesystem::GenericUtf8PathString(directory_path) +
                     ": " + PosixErrorMessage(error));
        return false;
    }
    if (::close(directory) != 0) {
        const int error = errno;
        AddError(errors,
                 "directory close failed after flush: " +
                     Filesystem::GenericUtf8PathString(directory_path) + ": " +
                     PosixErrorMessage(error));
        return false;
    }
    if (auto* batch = detail::AncestorFlushBatch::current())
        batch->remember(directory_path, observation_revision);
    return true;
}

#endif

std::atomic<std::uint64_t>& PublicationRevision() {
    static std::atomic<std::uint64_t> revision{0};
    return revision;
}

WorldSaveService::SaveFactsScope*& ActiveFacts() {
    static thread_local WorldSaveService::SaveFactsScope* active = nullptr;
    return active;
}

class MemberPublicationBatch {
public:
    explicit MemberPublicationBatch(bool enabled = true)
        : m_previous(active()) {
        active() = enabled ? this : nullptr;
    }
    ~MemberPublicationBatch() {
        active() = m_previous;
        try {
            if (m_admitted)
                return;
            if (m_admission_started) {
                // A failed append (or Windows receipt preparation) can already be
                // durable. Only an unchanged complete journal proves no admission.
                const SavedInputFile journal(m_journal_path);
                SavedInputFile::Version current{};
                if (m_journal_version == SavedInputFile::Version{} || !journal.version(current) ||
                    current != m_journal_version)
                    return;
            }
            // At most kMaxSnapshotMembers identities, captured before admission.
            for (std::size_t index = 0; index < m_staged.size(); ++index) {
                StagingFile incoming(m_publications[index].incoming, StagingFile::Mode::Inspect);
                StagingIdentity current{};
                if (incoming.identity(current) && current == m_staged[index].identity)
                    incoming.remove_bound();
            }
        } catch (const std::exception&) {
            // Cleanup is best effort and must not throw while unwinding a writer.
        }
    }
    MemberPublicationBatch(const MemberPublicationBatch&) = delete;
    MemberPublicationBatch& operator=(const MemberPublicationBatch&) = delete;
    static MemberPublicationBatch*& active() {
        static thread_local MemberPublicationBatch* batch = nullptr;
        return batch;
    }
    bool stage(const std::filesystem::path& temp,
               const std::filesystem::path& destination,
               const WrittenRegionDigest* written,
               std::vector<std::string>* errors) {
        // The same snapshot member cap bounds paths and retained digests.
        if (m_publications.size() == kMaxSnapshotMembers) {
            AddError(errors, "snapshot member count limit");
            return false;
        }
        StagingFile incoming(temp, StagingFile::Mode::Inspect);
        StagingIdentity identity{};
        if (!incoming.identity(identity))
            return incoming.refuse("cannot bind unadmitted staging", errors);
        try {
            m_publications.push_back({.destination = destination, .incoming = temp});
            m_staged.push_back(
                {.identity = identity,
                 .digest = written ? std::optional<WrittenRegionDigest>{*written} : std::nullopt});
        } catch (const std::exception&) {
            incoming.remove_bound();
            throw;
        }
        return true;
    }
    bool publish(std::vector<std::string>* errors);

private:
    struct StagedMember {
        StagingIdentity identity;
        std::optional<WrittenRegionDigest> digest;
    };
    MemberPublicationBatch* m_previous;
    std::vector<SaveTransaction::Publication> m_publications;
    std::vector<StagedMember> m_staged;
    std::filesystem::path m_journal_path;
    SavedInputFile::Version m_journal_version{};
    bool m_admission_started = false;
    bool m_admitted = false;
};

// Every member replacement funnels through here so tests can observe real publication sites.
bool ReplaceMember(const std::filesystem::path& temp,
                   const std::filesystem::path& destination,
                   std::vector<std::string>* errors,
                   CreatedWorldArtifacts* artifacts = nullptr,
                   StagingFile* retained_payload = nullptr,
                   const WrittenRegionDigest* written = nullptr,
                   bool prepared = false) {
    if (auto* batch = MemberPublicationBatch::active(); batch && !artifacts && !retained_payload)
        return batch->stage(temp, destination, written, errors);
    if (!prepared && !SaveTransaction::prepare_publication(destination, temp, errors))
        return false;
    report_snapshot_step("before-replace", destination);
    bool unchanged_output = false;
    if (written) {
        const SavedInputFile input(temp);
        SavedInputFile::Version version{};
        unchanged_output = input.version(version) && version == written->version;
    }
    PublicationRevision().fetch_add(1, std::memory_order_relaxed);
    if (ActiveFacts() != nullptr)
        ActiveFacts()->invalidate_presence_facts();
    if (!ReplaceRegionFileAtomically(temp, destination, errors, artifacts, retained_payload))
        return false;
    if (unchanged_output) {
        const SavedInputFile input(destination);
        SavedInputFile::Version version{};
        // Publication changes ctime. Identity, length and nanosecond mtime must
        // still match the write handle; future reuse compares the complete stamp.
        if (input.version(version) &&
            snapshot_observation_revision() == written->observation_revision &&
            std::equal(version.begin(), version.begin() + 6, written->version.begin())) {
            const auto root = destination.parent_path().parent_path().parent_path();
            if (auto* transaction = SaveTransaction::active_for(root))
                transaction->remember_written_digest(destination,
                                                     written->digest,
                                                     version,
                                                     written->validation_started,
                                                     written->observation_revision,
                                                     written->watch);
        }
    }
    report_snapshot_step("after-replace", destination);
    return true;
}
bool MemberPublicationBatch::publish(std::vector<std::string>* errors) {
    active() = m_previous;
    if (!m_publications.empty()) {
        const auto root =
            m_publications.front().destination.parent_path().parent_path().parent_path();
        if (SaveTransaction::active_for(root)) {
            m_journal_path = journal_directory(root) / "txn.json";
            const SavedInputFile journal(m_journal_path);
            SavedInputFile::Version current{};
            char delimiter = 0;
            // A complete prefix cannot be truncated by append_journal_record.
            // Read its final byte and version through the same bounded handle.
            if (!journal.version(m_journal_version) || m_journal_version[3] == 0 ||
                !journal.seek(m_journal_version[3] - 1) || !journal.read_exact(&delimiter, 1) ||
                delimiter != '\n' || !journal.version(current) || current != m_journal_version) {
                // An unreadable journal or partial tail cannot prove non-admission.
                // Preserve the ordinary append/recovery handling in that case.
                m_journal_version = {};
            }
            m_admission_started = true;
        }
    }
    if (!SaveTransaction::prepare_publications(m_publications, errors))
        return false;
    m_admitted = true;
    detail::DirectoryFlushBatch directories;
    for (std::size_t index = 0; index < m_publications.size(); ++index) {
        const auto& publication = m_publications[index];
        const auto& digest = m_staged[index].digest;
        if (!ReplaceMember(publication.incoming,
                           publication.destination,
                           errors,
                           nullptr,
                           nullptr,
                           digest ? &*digest : nullptr,
                           true))
            return false;
    }
    return directories.flush(errors);
}

} // namespace

namespace detail {
AncestorFlushBatch::AncestorFlushBatch(const std::filesystem::path& root)
    : m_root(root)
    , m_previous(active()) {
    active() = this;
}

AncestorFlushBatch::~AncestorFlushBatch() {
    active() = m_previous;
}

AncestorFlushBatch*& AncestorFlushBatch::active() {
    static thread_local AncestorFlushBatch* batch = nullptr;
    return batch;
}

AncestorFlushBatch* AncestorFlushBatch::current() {
    return active();
}

bool AncestorFlushBatch::contains(const std::filesystem::path& directory) const {
    // Nested prepared writers share the transaction's established ancestors.
    const auto revision = snapshot_observation_revision();
    for (auto* batch = this; batch != nullptr; batch = batch->m_previous) {
        if (batch->m_observation_revision == revision && batch->m_flushed.contains(directory))
            return true;
    }
    return false;
}

void AncestorFlushBatch::remember(const std::filesystem::path& directory,
                                  std::uint64_t observation_revision) {
    // A callback can change paths, including while a flush is in progress.
    if (observation_revision != snapshot_observation_revision())
        return;
    // Save-root staging and journal entries change throughout publication.
    // Only their already-established ancestors can share a completed flush.
    for (auto* batch = this; batch != nullptr; batch = batch->m_previous) {
        if (batch->m_observation_revision != observation_revision) {
            batch->m_flushed.clear();
            batch->m_observation_revision = observation_revision;
        }
        if (directory != batch->m_root && IsSaveDescendant(batch->m_root, directory))
            batch->m_flushed.insert(directory);
    }
}
} // namespace detail

namespace {

// Directory traversal is bounded by the supplied path's component count. Repeat
// it on retries even when a prior attempt already created the directories.
bool FlushAncestorEntries(const std::filesystem::path& destination,
                          std::vector<std::string>* errors) {
#if !defined(_WIN32)
    for (std::filesystem::path ancestor = destination.parent_path();
         !ancestor.empty() && ancestor != ancestor.root_path();
         ancestor = ancestor.parent_path()) {
        const auto holder =
            ancestor.has_parent_path() ? ancestor.parent_path() : std::filesystem::path(".");
        auto* batch = detail::AncestorFlushBatch::current();
        if (batch && batch->contains(holder))
            continue;
        if (!FlushDirectoryEntry(holder, errors))
            return false;
    }
#else
    (void)destination;
    (void)errors;
#endif
    return true;
}

bool FlushRemovalDirectory(const std::filesystem::path& destination,
                           std::vector<std::string>* errors) {
#if !defined(_WIN32)
    const auto parent =
        destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    std::error_code error;
    const bool exists = PublicationFilesystem::exists(parent, error);
    if (error) {
        AddError(errors, "cannot inspect removal directory: " + error.message());
        return false;
    }
    // A wholly absent hierarchy is a clean miss. An existing parent must be
    // flushed even when unlink already succeeded on a previous attempt.
    return !exists || FlushDirectoryEntry(parent, errors);
#else
    (void)destination;
    (void)errors;
    return true;
#endif
}

// Holds a reference to the newly published file until source retirement. A
// failed source unlink rolls back only this publication. Process save ownership
// spans identity checking and removal, as it does all other persistence writers.
class NewFilePublication {
public:
    NewFilePublication(const std::filesystem::path& temp, const std::filesystem::path& destination)
        : m_temp(temp)
        , m_destination(destination) {}
    NewFilePublication(const NewFilePublication&) = delete;
    NewFilePublication& operator=(const NewFilePublication&) = delete;
    ~NewFilePublication() {
        if (m_published && !m_committed)
            PublicationRevision().fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) {
            if (m_published && !m_committed) {
                FILE_DISPOSITION_INFO disposition{TRUE};
                ::SetFileInformationByHandle(m_handle,
                                             FileDispositionInfo,
                                             &disposition,
                                             static_cast<DWORD>(sizeof(disposition)));
            }
            ::CloseHandle(m_handle);
        }
#else
        if (m_published && !m_committed) {
            try {
                CreatedWorldArtifacts::remove_bound_entry(m_destination, m_descriptor, false);
                FlushRemovalDirectory(m_destination, nullptr);
            } catch (const std::exception&) {
                // Best-effort rollback must not throw during stack unwinding. Retain any
                // artifact that cannot be removed; descriptor and temporary cleanup continue.
            }
        }
        if (m_descriptor >= 0)
            ::close(m_descriptor);
#endif
        RemoveTemporaryFile(m_temp);
    }
    bool Publish(std::vector<std::string>* errors) {
        if (!FlushAncestorEntries(m_destination, errors))
            return false;
        const auto publish = LockPublication(m_destination);
        if (!AllowPublication(m_destination, false, errors))
            return false;
        PublicationRevision().fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
        // Keep the created destination link bound; rollback targets its handle, never a
        // replacement file found by looking up the destination a second time.
        m_handle = ::CreateFileW(Filesystem::NativeFilePath(m_temp).c_str(),
                                 GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT,
                                 nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) {
            AddError(errors,
                     "cannot publish an unoccupied destination: " +
                         WindowsErrorMessage(::GetLastError()));
            return false;
        }
        try {
            m_handle = Detail::WindowsPublishWithoutReplacement(
                std::exchange(m_handle, INVALID_HANDLE_VALUE),
                m_temp,
                m_destination,
                GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES);
        } catch (const std::exception& error) {
            AddError(errors,
                     "cannot publish an unoccupied destination: " + std::string(error.what()));
            return false;
        }
        m_published = true;
        if (!Detail::FlushSavedFile(m_handle)) {
            AddError(errors,
                     "cannot flush published file: " + WindowsErrorMessage(::GetLastError()));
            return false;
        }
        return true;
#else
        m_descriptor = ::open(m_temp.c_str(), O_RDONLY);
        if (m_descriptor < 0) {
            AddError(errors, "cannot retain publication identity: " + PosixErrorMessage(errno));
            return false;
        }
        try {
            CreatedWorldArtifacts::publish_bound_file(m_temp, m_destination, m_descriptor);
        } catch (const std::exception& error) {
            AddError(errors,
                     "cannot publish an unoccupied destination: " + std::string(error.what()));
            return false;
        }
        m_published = true;
        return FlushRemovalDirectory(m_destination, errors);
#endif
    }
    void Commit() {
        m_committed = true;
    }

private:
    const std::filesystem::path& m_temp;
    const std::filesystem::path& m_destination;
    bool m_published = false;
    bool m_committed = false;
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
    int m_descriptor = -1;
#endif
};

std::atomic<std::uint64_t>& RecordCompressionCounter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

SaveWorkCounts& SaveWork() {
    static thread_local SaveWorkCounts counts;
    return counts;
}

bool CompressPayload(std::string_view payload,
                     RegionRecord& record,
                     std::vector<std::string>* errors,
                     std::uint64_t& bytes_compressed) {
    if (payload.empty() || payload.size() > SavedInputLimits::kRegionRecordBytes) {
        AddError(errors, "region record payload exceeds the 64 MiB compatibility limit");
        return false;
    }
    bytes_compressed += payload.size();
    RecordCompressionCounter().fetch_add(1, std::memory_order_relaxed);
    const int bound = LZ4_compressBound(static_cast<int>(payload.size()));
    std::string compressed(static_cast<std::size_t>(bound), '\0');
    const int written = LZ4_compress_default(
        payload.data(), compressed.data(), static_cast<int>(payload.size()), bound);
    if (written <= 0) {
        AddError(errors, "LZ4 compression of a region record failed");
        return false;
    }
    record.uncompressed_size = static_cast<std::uint32_t>(payload.size());
    // Region batches retain many records. Keep only the compressed bytes, rather than retaining
    // LZ4's allocation for the entire uncompressed JSON payload for every chunk in the batch.
    record.compressed_payload.assign(compressed.data(), static_cast<std::size_t>(written));
    return true;
}

struct ChunkEncodeWork {
    std::shared_ptr<Chunk> chunk;
    RegionRecord record;
    std::string inputs;
    bool water_authority = false;
    bool strict_water_valid = false;
    bool has_null = false;
    bool success = false;
    std::vector<std::string> errors{};
    std::exception_ptr exception{};
    std::uint64_t bytes_compressed = 0;
    bool serialized = false;
    std::string_view checkpoint_payload{};
};

// Matches the budget of the admitted-record cache that receives the retained inputs.
constexpr std::size_t kEncodeRetainedInputBytes = std::size_t{64} * 1024 * 1024;
// Bounds the memory that concurrently encoding records may hold together.
constexpr std::size_t kEncodeInFlightBytes = std::size_t{256} * 1024 * 1024;
// A record holds its captured inputs, the serialized JSON payload (base64 of the arrays) and
// LZ4's compression buffer while it encodes.
constexpr std::size_t kEncodeInFlightFactor = 4;

// Admits a record when nothing is in flight or when its estimate still fits, so one oversized
// record always proceeds on its own and the save cannot stall.
class EncodeInFlightBudget {
public:
    explicit EncodeInFlightBudget(std::size_t limit)
        : m_limit(limit) {}
    void acquire(std::size_t bytes) {
        std::unique_lock lock(m_mutex);
        m_released.wait(
            lock, [&] { return m_used == 0 || bytes <= m_limit - std::min(m_used, m_limit); });
        m_used += bytes;
    }
    void release(std::size_t bytes) noexcept {
        {
            const std::lock_guard lock(m_mutex);
            m_used -= bytes;
        }
        m_released.notify_all();
    }

private:
    const std::size_t m_limit;
    std::mutex m_mutex;
    std::condition_variable m_released;
    std::size_t m_used = 0;
};

void EncodeChunkRecords(std::vector<ChunkEncodeWork>& work) {
    struct WorkReport {
        const std::vector<ChunkEncodeWork>& items;
        ~WorkReport() {
            // Workers join before this diagnostic folds their plain per-record counts,
            // including on failure or thread-creation exceptions. No shared hot counter.
            auto& counts = SaveWork();
            for (const auto& item : items) {
                counts.owners_serialized += item.serialized ? 1u : 0u;
                // Save acknowledgement clears the dirty flags only after publication, so they
                // still describe each owner here. A water-only edit is not a clean sibling.
                const bool clean = item.serialized && !item.chunk->is_voxel_data_dirty() &&
                                   !item.chunk->is_water_state_dirty();
                counts.clean_siblings_serialized += clean ? 1u : 0u;
                counts.bytes_compressed += item.bytes_compressed;
            }
        }
    } work_report{work};
    const auto hook = detail::ChunkEncodeHookForTesting().load(std::memory_order_acquire);
    const auto limit_override =
        detail::ChunkEncodeInFlightLimitForTesting().load(std::memory_order_acquire);
    EncodeInFlightBudget in_flight(limit_override == 0 ? kEncodeInFlightBytes : limit_override);
    // Records after the lowest failed index are never inspected by the merge, so workers stop
    // claiming them once an earlier one has failed.
    std::atomic<std::size_t> first_failure{std::numeric_limits<std::size_t>::max()};
    std::atomic<std::size_t> retained_inputs{0};
    const auto note_failure = [&first_failure](std::size_t index) noexcept {
        auto seen = first_failure.load(std::memory_order_relaxed);
        while (index < seen &&
               !first_failure.compare_exchange_weak(seen, index, std::memory_order_relaxed)) {}
    };
    const auto encode = [&work, hook, &first_failure, &retained_inputs, &note_failure, &in_flight](
                            std::size_t index) noexcept {
        if (index > first_failure.load(std::memory_order_relaxed))
            return;
        auto& item = work[index];
        std::size_t admitted = 0;
        try {
            // The budget is reserved from the snapshot size before anything is copied, so
            // workers waiting here hold no buffers, and a failing save never stages the rest of
            // the region.
            const std::size_t estimate =
                ChunkSnapshotInputByteCount(*item.chunk) * kEncodeInFlightFactor;
            in_flight.acquire(estimate);
            admitted = estimate;
            if (index > first_failure.load(std::memory_order_relaxed)) {
                in_flight.release(admitted);
                admitted = 0;
                return;
            }
            if (hook)
                hook(index);
            std::string encoded;
            auto payload = item.checkpoint_payload;
            if (payload.empty()) {
                item.inputs = ChunkSnapshotInputBytes(*item.chunk);
                item.serialized = true;
                encoded = SerializeChunkRecordPayloadJson(*item.chunk, &item.strict_water_valid);
                payload = encoded;
            }
            if (!CompressPayload(payload, item.record, &item.errors, item.bytes_compressed)) {
                in_flight.release(admitted);
                admitted = 0;
                note_failure(index);
                return;
            }
            // A JSON null follows ':', '[' or ','; none of those occur in base64 data.
            item.has_null = payload.find(":null") != std::string_view::npos ||
                            payload.find("[null") != std::string_view::npos ||
                            payload.find(",null") != std::string_view::npos;
            // Inputs beyond the cache budget would be dropped by the cache anyway.
            if (retained_inputs.fetch_add(item.inputs.size(), std::memory_order_relaxed) +
                    item.inputs.size() >
                kEncodeRetainedInputBytes) {
                retained_inputs.fetch_sub(item.inputs.size(), std::memory_order_relaxed);
                std::string().swap(item.inputs);
            }
            item.success = true;
        } catch (...) {
            item.exception = std::current_exception();
            note_failure(index);
        }
        if (admitted != 0)
            in_flight.release(admitted);
    };

    unsigned workers = 1;
    if (work.size() >= 128) {
        const auto override_workers =
            detail::ChunkEncodeWorkersForTesting().load(std::memory_order_acquire);
        workers = std::clamp(
            override_workers == 0 ? std::thread::hardware_concurrency() : override_workers, 1u, 8u);
    }
    if (workers == 1) {
        for (std::size_t index = 0; index < work.size(); ++index) {
            encode(index);
            if (!work[index].success)
                break;
        }
        return;
    }

    // The session job pool has no owner in this layer. Local workers also keep saves
    // independent of a caller's pool being quiesced while persistence ownership is held.
    std::atomic<std::size_t> next{0};
    std::vector<std::jthread> threads;
    threads.reserve(workers);
    for (unsigned worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&] {
            for (;;) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= work.size())
                    return;
                encode(index);
            }
        });
    }
    // jthread joins before the caller inspects results, including if thread creation throws.
}

bool DecompressPayload(const RegionRecord& record,
                       std::string& out_payload,
                       std::vector<std::string>* errors) {
    // Bound allocation before trusting an on-disk length or narrowing to LZ4's int API.
    if (record.uncompressed_size == 0 ||
        record.uncompressed_size > SavedInputLimits::kRegionRecordBytes ||
        record.compressed_payload.empty() ||
        record.compressed_payload.size() > SavedInputLimits::kRegionCompressedBytes) {
        AddError(errors, "corrupt region record payload length");
        return false;
    }
    out_payload.assign(record.uncompressed_size, '\0');
    const int produced = LZ4_decompress_safe(record.compressed_payload.data(),
                                             out_payload.data(),
                                             static_cast<int>(record.compressed_payload.size()),
                                             static_cast<int>(record.uncompressed_size));
    if (produced < 0 || static_cast<std::uint32_t>(produced) != record.uncompressed_size) {
        AddError(errors, "LZ4 decompression of a region record failed");
        return false;
    }
    return true;
}

std::atomic<std::uint64_t>& RegionReadCounter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

// Reservations for compatibility parsers use conservative storage envelopes.
// 256 bytes per admitted text byte covers DOM nodes, tree nodes, string/vector
// capacities (including growth overlap), decoded arrays and parser scratch on
// supported standard libraries. One chunk/control allocation is added separately.
// Scratch envelopes unwind at return; retained capacities stay charged through
// every returned chunk alias, not just the read.
struct AuthorityReadStorage {
    explicit AuthorityReadStorage(const std::shared_ptr<World::FarVolumeMemoryPool>& memory)
        : pool(memory)
        , lease(*memory) {}
    std::shared_ptr<World::FarVolumeMemoryPool> pool;
    World::FarVolumeMemoryLease lease;
    void charge(std::uint64_t count, std::uint64_t size) {
        if (count > std::numeric_limits<std::uint64_t>::max() / size ||
            count > std::numeric_limits<std::size_t>::max() / size ||
            !lease.TryCharge(count * size)) {
            throw World::FarVolumeMemoryRefused();
        }
    }
};

struct AuthorityReadBudget {
    explicit AuthorityReadBudget(const WorldSaveService::AuthorityReadLimits& read_limits,
                                 const std::shared_ptr<World::FarVolumeMemoryPool>& memory = {})
        : limits(read_limits)
        , storage(memory ? std::allocate_shared<AuthorityReadStorage>(
                               World::FarVolumePoolAllocator<AuthorityReadStorage>(memory), memory)
                         : nullptr) {}
    ~AuthorityReadBudget() {
        // Declared before operation-local containers, so scratch is freed before
        // returning its reservation. Only admitted output capacities survive.
        if (storage && committed_storage) {
            storage->lease.Uncharge(storage->lease.bytes() - retained_bytes);
        }
    }
    const WorldSaveService::AuthorityReadLimits& limits;
    std::shared_ptr<AuthorityReadStorage> storage;
    std::uint64_t retained_bytes = 0;
    mutable std::uint64_t scan_scratch_peak_bytes = 0;
    std::uint64_t scan_storage_baseline = 0;
    bool scanning = false;
    bool committed_storage = false;
    void retain_storage(std::uint64_t count, std::uint64_t size) {
        if (storage) {
            const auto available = storage->lease.bytes() - retained_bytes;
            if (count > available / size) {
                throw World::FarVolumeMemoryRefused();
            }
            retained_bytes += count * size;
        }
    }
    void charge_storage(std::uint64_t count, std::uint64_t size) const {
        if (storage) {
            storage->charge(count, size);
            if (scanning) {
                scan_scratch_peak_bytes = std::max(scan_scratch_peak_bytes,
                                                   storage->lease.bytes() - scan_storage_baseline);
            }
        }
    }
    void charge_paths(const std::filesystem::path& root) const {
        // At most 32 path temporaries. Component-vector capacity/growth uses
        // at most 64 bytes per root unit; each directory entry adds one bounded
        // filename. Include UTF-8/native conversion and overlapping buffers.
        constexpr std::size_t max_path_units = 32768;
        if (root.native().size() > max_path_units) {
            throw std::runtime_error("authority path limit exceeded");
        }
        charge_storage(root.native().size() + 1,
                       32 * 64 * sizeof(std::filesystem::path::value_type));
        charge_storage(32 * max_path_units, 4 * sizeof(std::filesystem::path::value_type));
    }
    std::uint64_t members = 0;
    std::uint64_t records = 0;
    std::uint64_t headers = 0;
    std::uint64_t probes = 0;
    std::uint64_t compressed = 0;
    std::uint64_t decoded = 0;

    static bool Charge(std::uint64_t amount, std::uint64_t maximum, std::uint64_t& used) {
        if (used > maximum || amount > maximum - used)
            return false;
        used += amount;
        return true;
    }
    [[nodiscard]] bool valid() const {
        return limits.members != 0 && limits.records != 0 && limits.headers != 0 &&
               limits.probes != 0 && limits.compressed_member_bytes != 0 &&
               limits.compressed_total_bytes != 0 && limits.decoded_member_bytes != 0 &&
               limits.decoded_total_bytes != 0 && limits.control_bytes != 0;
    }
};

// Declare before the buffers it admits. Nested scopes return only their new
// scratch; capacities retained by an admitted output remain in the shared lease.
struct AuthorityReadScratch {
    explicit AuthorityReadScratch(AuthorityReadBudget& read_budget)
        : budget(read_budget)
        , initial_bytes(budget.storage ? budget.storage->lease.bytes() : 0)
        , initial_retained(budget.retained_bytes) {}
    AuthorityReadScratch(const AuthorityReadScratch&) = delete;
    AuthorityReadScratch& operator=(const AuthorityReadScratch&) = delete;
    ~AuthorityReadScratch() {
        if (budget.storage) {
            budget.storage->lease.Uncharge(budget.storage->lease.bytes() - initial_bytes -
                                           (budget.retained_bytes - initial_retained));
        }
    }
    AuthorityReadBudget& budget;
    const std::uint64_t initial_bytes;
    const std::uint64_t initial_retained;
};

template<typename Input>
std::string ReadRegionData(const Input& input,
                           std::uint64_t file_size,
                           FormatGate gate,
                           std::vector<RegionRecord>& records,
                           const std::stop_token& stop,
                           AuthorityReadBudget* budget) {
    std::array<char, FormatGate::kStablePrefix + 2> header{};
    const auto header_size = gate.prefix_size() + 2;
    const auto available =
        static_cast<std::size_t>(std::min<std::uint64_t>(file_size, header_size));
    if (!input.read_exact(header.data(), available, stop))
        return "truncated region file header";
    std::uint32_t checksum = 0;
    const std::string_view bytes(header.data(), available);
    const auto* control = reinterpret_cast<const unsigned char*>(header.data());
    if (!gate.stable() && available != header_size)
        return "truncated region file header";
    if (auto error = gate.ReadPrefix(SaveArtifact::Region, bytes, checksum); !error.empty())
        return error;
    if (available != header_size)
        return "truncated region file header";
    const auto count = ReadU16(control + gate.prefix_size());
    if (budget && !AuthorityReadBudget::Charge(count, budget->limits.headers, budget->headers))
        return "authority record or header limit exceeded";
    const std::size_t manifest_bytes = static_cast<std::size_t>(count) * kRecordHeaderSize;
    if (file_size < header_size + manifest_bytes)
        return "region file record manifest is truncated";
    // u16 count bounds this manifest to 65535 * 18 bytes.
    if (budget) {
        budget->charge_storage(file_size, 2);
        budget->charge_storage(count, sizeof(RegionRecord) + 256);
    }
    std::string manifest(manifest_bytes, '\0');
    if (!input.read_exact(manifest.data(), manifest.size(), stop))
        return "region file record manifest is truncated";
    Core::Crc32Accumulator crc;
    if (gate.stable()) {
        crc.Update(header.data() + gate.prefix_size(), 2);
        crc.Update(manifest.data(), manifest.size());
    }
    std::vector<RegionRecord> candidate(count);
    std::set<std::pair<u8, u64>> keys;
    std::uint64_t payload_bytes = 0;
    std::uint64_t work_bytes = 0;
    for (std::size_t index = 0; index < count; ++index) {
        if (stop.stop_requested())
            return "Saved-world validation cancelled.";
        const auto* entry =
            reinterpret_cast<const unsigned char*>(manifest.data()) + index * kRecordHeaderSize;
        auto& record = candidate[index];
        record.id = ReadU64(entry);
        record.lod_level = entry[8];
        record.flags = entry[9];
        if (budget && (record.lod_level != 0 || (record.flags & kRecordFlagEdited) != 0u) &&
            !AuthorityReadBudget::Charge(1, budget->limits.records, budget->records))
            return "authority record limit exceeded";
        record.uncompressed_size = ReadU32(entry + 10);
        const auto compressed_size = ReadU32(entry + 14);
        if (record.lod_level > 2 || (record.flags & ~3u) != 0u ||
            !keys.emplace(record.lod_level, record.id).second)
            return "corrupt or unknown region record header";
        if (record.uncompressed_size == 0 ||
            record.uncompressed_size > SavedInputLimits::kRegionRecordBytes ||
            compressed_size == 0 || compressed_size > SavedInputLimits::kRegionCompressedBytes ||
            record.uncompressed_size > SavedInputLimits::kRegionReadWorkBytes - work_bytes)
            return "Saved-input admission refused: region record or aggregate exceeds "
                   "compatibility limit";
        work_bytes += record.uncompressed_size;
        if (compressed_size > SavedInputLimits::kRegionCompressedAggregateBytes - payload_bytes)
            return "Saved-input admission refused: region compressed aggregate exceeds "
                   "compatibility limit";
        payload_bytes += compressed_size; // u16 * bounded u32 fits u64.
    }
    if (budget && (work_bytes > budget->limits.decoded_member_bytes ||
                   !AuthorityReadBudget::Charge(
                       work_bytes, budget->limits.decoded_total_bytes, budget->decoded)))
        return "authority decoded byte limit exceeded";
    const auto available_payload_bytes = file_size - header_size - manifest_bytes;
    if (payload_bytes > available_payload_bytes)
        return "region record payload is truncated: payload lengths do not match file size";
    if (payload_bytes != available_payload_bytes)
        return "region file payload lengths do not match file size";
    // All declared sizes and aggregate decompression work pass before any payload allocation.
    for (std::size_t index = 0; index < count; ++index) {
        if (stop.stop_requested())
            return "Saved-world validation cancelled.";
        const auto* entry =
            reinterpret_cast<const unsigned char*>(manifest.data()) + index * kRecordHeaderSize;
        auto& payload = candidate[index].compressed_payload;
        payload.resize(ReadU32(entry + 14));
        if (!input.read_exact(payload.data(), payload.size(), stop))
            return "truncated region record payload";
        if (gate.stable())
            crc.Update(payload.data(), payload.size());
    }
    if (gate.stable() && crc.Value() != checksum)
        return "LMR1 region CRC mismatch";
    if (!input.at_end(stop))
        return "region file has trailing bytes after the last record";
    records = std::move(candidate);
    return {};
}

bool ReadRegionFile(const std::filesystem::path& path,
                    std::vector<RegionRecord>& out_records,
                    std::vector<std::string>* errors,
                    const std::stop_token& stop = {},
                    bool missing_allowed = false,
                    AuthorityReadBudget* budget = nullptr,
                    const SavedInputFile::Version* expected_version = nullptr,
                    SavedInputFile::Version* admitted_version = nullptr) {
    LUMIN_PROFILE_ZONE_N("File save read");
    if (budget && !AuthorityReadBudget::Charge(1, budget->limits.probes, budget->probes)) {
        AddError(errors, "authority probe limit exceeded");
        return false;
    }
    RegionReadCounter().fetch_add(1, std::memory_order_relaxed);
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    const SavedInputFile input(path);
    if (missing_allowed && input.missing()) {
        out_records.clear();
        return true;
    }
    const auto refuse = [errors, &path, &stop](const std::string& reason) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                                       : reason + ": " + Filesystem::GenericUtf8PathString(path));
        return false;
    };
    SavedInputFile::Version before{};
    if (budget && (!input.version(before) || (expected_version && before != *expected_version)))
        return refuse("authority member identity changed or unreadable");
    std::uint64_t file_size = 0;
    if (!input.length(file_size))
        return refuse("Saved-input admission refused: unreadable or non-regular region file");
    if (!SavedInputLimits::RegionFileLengthAllowed(file_size))
        return refuse(
            "Saved-input admission refused: region file exceeds byte compatibility limit");
    if (budget && (file_size > budget->limits.compressed_member_bytes ||
                   !AuthorityReadBudget::Charge(
                       file_size, budget->limits.compressed_total_bytes, budget->compressed) ||
                   !AuthorityReadBudget::Charge(1, budget->limits.headers, budget->headers)))
        return refuse("authority compressed byte or header limit exceeded");
    std::vector<RegionRecord> candidate;
    const auto error = ReadRegionData(input, file_size, FormatGate{}, candidate, stop, budget);
    if (error == WorldSaveService::kObsoleteWorldMessage) {
        AddError(errors, error);
        return false;
    }
    if (!error.empty())
        return refuse(error);
    SavedInputFile::Version after{};
    if (budget && (!input.version(after) || before != after))
        return refuse("authority member changed during read");
    if (admitted_version)
        *admitted_version = after;
    out_records = std::move(candidate);
    return true;
}

bool AdmitRegionWrite(const std::vector<RegionRecord>& records, std::vector<std::string>* errors) {
    if (records.size() > SavedInputLimits::kRegionRecords) {
        AddError(errors, "region file exceeds the 65535-record compatibility limit");
        return false;
    }
    std::uint64_t work_bytes = 0;
    std::set<std::pair<u8, u64>> keys;
    for (const auto& record : records) {
        if (record.lod_level > 2 || (record.flags & ~3u) != 0u ||
            !keys.emplace(record.lod_level, record.id).second || record.uncompressed_size == 0 ||
            record.uncompressed_size > SavedInputLimits::kRegionRecordBytes ||
            record.compressed_payload.empty() ||
            record.compressed_payload.size() > SavedInputLimits::kRegionCompressedBytes ||
            // Preserved records must obey the same LZ4 writer bound as newly
            // compressed records, keeping aggregate output within its derivation.
            record.compressed_payload.size() >
                record.uncompressed_size + record.uncompressed_size / 255u + 16u ||
            record.uncompressed_size > SavedInputLimits::kRegionWriteWorkBytes - work_bytes) {
            AddError(errors, "region record or aggregate exceeds writer compatibility limit");
            return false;
        }
        work_bytes += record.uncompressed_size;
    }
    return true;
}

bool DigestRegionRecords(const std::filesystem::path& path,
                         const std::vector<RegionRecord>& records,
                         MemberDigest& out,
                         std::string& error);

bool CreatePayloadDirectory(const std::filesystem::path& destination,
                            std::vector<std::string>* errors) {
    std::error_code error;
    if (destination.has_parent_path())
        PublicationFilesystem::create_directories(destination.parent_path(), error);
    if (!error)
        return true;
    AddError(errors, "cannot create publication directory: " + error.message());
    return false;
}

std::string RegionHeader(const std::vector<RegionRecord>& records, FormatGate gate) {
    std::string header;
    header.reserve(gate.prefix_size() + 2 + records.size() * kRecordHeaderSize);
    header.resize(gate.prefix_size());
    AppendU16(header, static_cast<std::uint16_t>(records.size()));
    for (const auto& record : records) {
        AppendU64(header, record.id);
        header.push_back(static_cast<char>(record.lod_level));
        header.push_back(static_cast<char>(record.flags));
        AppendU32(header, record.uncompressed_size);
        AppendU32(header, static_cast<std::uint32_t>(record.compressed_payload.size()));
    }
    Core::Crc32Accumulator crc;
    if (gate.stable()) {
        crc.Update(header.data() + gate.prefix_size(), header.size() - gate.prefix_size());
        for (const auto& record : records)
            crc.Update(record.compressed_payload.data(), record.compressed_payload.size());
    }
    header.replace(0, gate.prefix_size(), gate.Prefix(SaveArtifact::Region, crc.Value()));
    return header;
}

bool SerializeRegion(const std::vector<RegionRecord>& records,
                     FormatGate gate,
                     std::string& bytes) {
    std::size_t total_bytes = gate.prefix_size() + 2 + records.size() * kRecordHeaderSize;
    for (const auto& record : records) {
        if (record.compressed_payload.size() > bytes.max_size() - total_bytes)
            return false;
        total_bytes += record.compressed_payload.size();
    }
    auto candidate = RegionHeader(records, gate);
    candidate.reserve(total_bytes);
    for (const auto& record : records)
        candidate.append(record.compressed_payload);
    bytes = std::move(candidate);
    return true;
}

bool WriteRegionFile(const std::filesystem::path& path,
                     std::vector<RegionRecord>& records,
                     std::vector<std::string>* errors,
                     bool reclaim_staging = true) {
    if (!AdmitRegionWrite(records, errors))
        return false;

    // Deterministic record order: lod_level ascending, then id ascending.
    std::sort(records.begin(), records.end(), [](const RegionRecord& lhs, const RegionRecord& rhs) {
        if (lhs.lod_level != rhs.lod_level) {
            return lhs.lod_level < rhs.lod_level;
        }
        return lhs.id < rhs.id;
    });

    std::string bytes;
    if (!SerializeRegion(records, FormatGate{}, bytes)) {
        AddError(errors,
                 "region file exceeds the serializable size limit: " +
                     Filesystem::GenericUtf8PathString(path));
        return false;
    }
    std::uint64_t owners_rewritten = 0;
    for (const auto& record : records)
        owners_rewritten += record.lod_level == 0 ? 1u : 0u;

    WrittenRegionDigest written;
    std::string admission_error;
    const auto root = path.parent_path().parent_path().parent_path();
    const auto* active = SaveTransaction::active_for(root);
    if (active) {
        written.validation_started = SaveTransaction::written_digest_validation_start();
        written.observation_revision = snapshot_observation_revision();
    }
    const bool admitted =
        active && DigestRegionRecords(path, records, written.digest, admission_error);
    if (admitted)
        written.watch = std::make_shared<detail::RegionWriteWatch>();
    std::filesystem::path temp_path;
    const auto staging = WorldSaveService::region_staging_path(path);
    if (reclaim_staging) {
        if (active)
            ReclaimAbandonedStaging(staging, true);
        else
            ReclaimAbandonedStaging(staging);
    }
    if (!WriteDurableRegionTemp(
            staging, bytes, temp_path, errors, nullptr, nullptr, admitted ? &written : nullptr)) {
        return false;
    }

    // Test-only crash seam: at this point the replacement bytes are complete
    // and durable, while the prior live LMR1 file has not been touched.
    if (InterruptBeforeRegionReplaceForTesting().exchange(false, std::memory_order_acq_rel)) {
        RemoveTemporaryFile(temp_path);
        AddError(errors,
                 "region replacement interrupted by test seam before replacing: " +
                     Filesystem::GenericUtf8PathString(path));
        return false;
    }

    if (!CreatePayloadDirectory(path, errors)) {
        RemoveTemporaryFile(temp_path);
        return false;
    }
    if (!ReplaceMember(temp_path, path, errors, nullptr, nullptr, admitted ? &written : nullptr)) {
        RemoveTemporaryFile(temp_path);
        return false;
    }
    ++SaveWork().regions_rewritten;
    SaveWork().owners_rewritten += owners_rewritten;
    return true;
}

std::atomic<std::uint64_t>& ChunkRecordDecodeCounter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

constexpr std::size_t kAuthorityRecordStructureUnits = 4096;
constexpr std::uint64_t kAuthorityRecordByteFactor = 16;

bool ChunkRecordHasBoundedStructure(std::string_view payload) {
    // Each DOM node/key and plain-array element consumes at least one unit.
    // Encoded array strings consume one, irrespective of their base64 length.
    // Cap structural storage at 4096 * 256 bytes, including vector growth and
    // decoded small arrays. Count outside-string whitespace too: parser error
    // diagnostics expand control characters. No parser allocation.
    std::size_t units = 0;
    bool quoted = false;
    bool escaped = false;
    for (const char character : payload) {
        if (quoted) {
            if (escaped)
                escaped = false;
            else if (character == '\\')
                escaped = true;
            else if (character == '"')
                quoted = false;
        } else {
            if (character == '"')
                quoted = true;
            if (++units > kAuthorityRecordStructureUnits)
                return false;
        }
    }
    return true;
}

// The record header also determines provenance and transient revisions on a retained chunk.
void ApplyRecordFlags(Chunk& chunk, std::uint8_t flags) {
    if ((flags & kRecordFlagEdited) != 0u && !chunk.has_water_authority()) {
        chunk.mark_sdf_loaded_or_edited();
    } else if ((flags & kRecordFlagEdited) == 0u) {
        chunk.mark_sdf_generated_current_params();
    }
}

std::shared_ptr<Chunk> DecodeChunkRecord(const RegionRecord& record,
                                         const std::filesystem::path& path,
                                         std::vector<std::string>* errors,
                                         AuthorityReadBudget* budget = nullptr,
                                         bool strict_water = false,
                                         bool* strict_water_valid = nullptr) {
    ChunkRecordDecodeCounter().fetch_add(1, std::memory_order_acq_rel);
    ++SaveWork().chunk_decodes;
    std::string payload;
    if (!DecompressPayload(record, payload, errors)) {
        return nullptr;
    }
    if (budget && !ChunkRecordHasBoundedStructure(payload)) {
        // General compatibility JSON needs the full DOM envelope (16 + 240).
        budget->charge_storage(record.uncompressed_size, 256 - kAuthorityRecordByteFactor);
    }

    WorldStreamingState single;
    std::vector<std::string> load_errors;
    // The header's edited flag is the durable terrain authority bit: a payload may not claim
    // terrain ownership the header lacks. Owned water under an unflagged header is the one
    // accepted disagreement; the flag repair below keeps it.
    const ChunkAuthorityLoadPolicy record_policy{.strict_water = strict_water,
                                                 .terrain_edited =
                                                     (record.flags & kRecordFlagEdited) != 0u,
                                                 .validate_record_authority = true,
                                                 .allow_unflagged_water = true,
                                                 .strict_water_valid = strict_water_valid};
    if (!LoadWorldStreamingStateSnapshotJson(payload, single, load_errors, record_policy)) {
        for (std::string& error : load_errors) {
            AddError(errors, std::move(error));
        }
        AddError(errors,
                 "failed to decode chunk record payload: " +
                     Filesystem::GenericUtf8PathString(path));
        return nullptr;
    }
    const auto chunks = single.snapshot_chunks();
    if (chunks.size() != 1 || !chunks.front()) {
        AddError(errors,
                 "chunk record payload does not contain exactly one chunk: " +
                     Filesystem::GenericUtf8PathString(path));
        return nullptr;
    }
    if (chunks.front()->get_id() != record.id) {
        AddError(errors,
                 "chunk record id does not match its payload: " +
                     Filesystem::GenericUtf8PathString(path));
        return nullptr;
    }
    // Save-dirty is transient, but the container's sticky edited flag is the
    // durable authority bit. Pristine cached chunks stay regenerable.
    ApplyRecordFlags(*chunks.front(), record.flags);
    return chunks.front();
}

// What admission of one lod-0 record established. DecodeChunkRecord is a pure
// function of the record header and payload bytes, so these facts hold for any
// later record with the same header and exact payload bytes.
struct ChunkRecordFacts {
    IVec3 coords{0};
    bool lattice_ok = false;
    bool loaded_or_edited = false;
    bool strict_water = false;
    bool water_owned = false;
    bool terrain_lattice = false;
};

struct ChunkRecordKey {
    std::uint64_t id = 0;
    std::uint8_t lod_level = 0;
    std::uint8_t flags = 0;
    std::uint32_t uncompressed_size = 0;
    std::string_view compressed_payload;
    friend bool operator==(const ChunkRecordKey&, const ChunkRecordKey&) = default;
};

ChunkRecordKey ChunkRecordKeyOf(const RegionRecord& record) {
    return ChunkRecordKey{record.id,
                          record.lod_level,
                          record.flags,
                          record.uncompressed_size,
                          record.compressed_payload};
}

// Validation still reads the current file and checks region/index identity.
// Only the pure decompression and tile checks are reused, after comparing every
// header and compressed payload byte with a successfully admitted record.
class AdmittedFarLodRecords {
public:
    bool contains(const RegionRecord& record, int rx, int rz) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_records.find(record.id);
        return found != m_records.end() && found->second.rx == rx && found->second.rz == rz &&
               ChunkRecordKeyOf(found->second.record) == ChunkRecordKeyOf(record);
    }

    void remember(const RegionRecord& record, int rx, int rz) {
        const auto bytes = record.compressed_payload.size();
        if (bytes > kMaxBytes)
            return;
        const std::lock_guard lock(m_mutex);
        if (const auto previous = m_records.find(record.id); previous != m_records.end()) {
            m_bytes -= previous->second.record.compressed_payload.size();
            m_records.erase(previous);
        }
        while (!m_records.empty() &&
               (m_records.size() >= kMaxRecords || bytes > kMaxBytes - m_bytes)) {
            m_bytes -= m_records.begin()->second.record.compressed_payload.size();
            m_records.erase(m_records.begin());
        }
        m_records.emplace(record.id, Entry{record, rx, rz});
        m_bytes += bytes;
    }

private:
    struct Entry {
        RegionRecord record;
        int rx;
        int rz;
    };
    static constexpr std::size_t kMaxRecords = 1024;
    static constexpr std::size_t kMaxBytes = std::size_t{64} * 1024 * 1024;
    std::mutex m_mutex;
    std::unordered_map<std::uint64_t, Entry> m_records;
    std::size_t m_bytes = 0;
};

bool AdmitFarLodRecord(const RegionRecord& record,
                       int rx,
                       int rz,
                       std::vector<std::string>* errors) {
    static AdmittedFarLodRecords admitted;
    if (admitted.contains(record, rx, rz))
        return true;
    const auto tier = static_cast<World::FarLodTier>(record.lod_level);
    std::string payload;
    World::FarLodTile tile;
    if (!DecompressPayload(record, payload, errors) ||
        !World::FarLodStore::decode_payload(payload, tier, rx, rz, record.flags, tile, errors))
        return false;
    admitted.remember(record, rx, rz);
    return true;
}

std::atomic<std::size_t>& PendingChunkAdmissionByteLimit() {
    static std::atomic<std::size_t> limit{std::size_t{256} * 1024 * 1024};
    return limit;
}

// Validation decodes held for the retaining read of the same world-read scope. Bounded in
// records and bytes, so a validation that ends in a refusal never holds every decoded chunk
// of a large save; a record past the bound is decoded again if a later read retains it.
class PendingChunkAdmissionMap {
public:
    detail::CheckpointInputs* checkpoint = nullptr;
    struct Admission {
        RegionRecord record;
        ChunkRecordFacts facts;
        std::shared_ptr<Chunk> chunk;
        std::size_t bytes = 0;
    };
    const Admission* find(const ChunkRecordKey& key) const {
        const auto found = m_admissions.find(key.id);
        return found != m_admissions.end() && ChunkRecordKeyOf(found->second.record) == key
                   ? &found->second
                   : nullptr;
    }
    std::shared_ptr<Chunk> take(ChunkID id) {
        const auto found = m_admissions.find(id);
        if (found == m_admissions.end())
            return {};
        m_bytes -= found->second.bytes;
        auto chunk = std::move(found->second.chunk);
        m_admissions.erase(found);
        return chunk;
    }
    // Moves the chunk in only when it fits; otherwise the caller keeps it.
    bool retain(const RegionRecord& record,
                const ChunkRecordFacts& facts,
                std::shared_ptr<Chunk>& chunk) {
        take(record.id);
        const std::size_t limit = PendingChunkAdmissionByteLimit().load(std::memory_order_relaxed);
        const std::size_t bytes =
            record.compressed_payload.size() + sizeof(Chunk) + chunk->estimated_heap_bytes();
        if (m_admissions.size() >= kMaxRecords || bytes > limit || m_bytes > limit - bytes)
            return false;
        m_bytes += bytes;
        m_admissions.emplace(record.id, Admission{record, facts, std::move(chunk), bytes});
        return true;
    }
    [[nodiscard]] std::size_t size() const {
        return m_admissions.size();
    }
    [[nodiscard]] std::size_t bytes() const {
        return m_bytes;
    }
    [[nodiscard]] const std::unordered_map<ChunkID, Admission>& admissions() const {
        return m_admissions;
    }

private:
    static constexpr std::size_t kMaxRecords = 65536;
    std::unordered_map<ChunkID, Admission> m_admissions;
    std::size_t m_bytes = 0;
};

std::optional<PendingChunkAdmissionMap>& PendingChunkAdmissions() {
    static thread_local std::optional<PendingChunkAdmissionMap> pending;
    return pending;
}

class AdmittedChunkRecords {
public:
    std::optional<ChunkRecordFacts> find(const ChunkRecordKey& key) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_facts.find(key.id);
        if (found == m_facts.end() || ChunkRecordKeyOf(found->second.record) != key)
            return std::nullopt;
        return found->second.facts;
    }
    bool matches_serialized(const ChunkRecordKey& key, const std::string& inputs) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_facts.find(key.id);
        return found != m_facts.end() && ChunkRecordKeyOf(found->second.record) == key &&
               found->second.serialization_inputs == inputs;
    }
    std::shared_ptr<Chunk> take_decoded(const ChunkRecordKey& key) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_facts.find(key.id);
        if (found == m_facts.end() || ChunkRecordKeyOf(found->second.record) != key)
            return {};
        m_decoded_bytes -= found->second.decoded_bytes;
        found->second.decoded_bytes = 0;
        return std::move(found->second.decoded);
    }
    void remember_decoded(const ChunkRecordKey& key, const std::shared_ptr<Chunk>& chunk) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_facts.find(key.id);
        const auto bytes = sizeof(Chunk) + chunk->estimated_heap_bytes();
        if (found == m_facts.end() || ChunkRecordKeyOf(found->second.record) != key ||
            found->second.decoded || bytes > kMaxDecodedBytes)
            return;
        if (bytes > kMaxDecodedBytes - m_decoded_bytes) {
            for (auto& [id, entry] : m_facts) {
                (void)id;
                entry.decoded.reset();
                entry.decoded_bytes = 0;
            }
            m_decoded_bytes = 0;
        }
        found->second.decoded = chunk;
        found->second.decoded_bytes = bytes;
        m_decoded_bytes += bytes;
    }
    void remember(const ChunkRecordKey& key,
                  const ChunkRecordFacts& facts,
                  const std::string& inputs = {}) {
        const std::lock_guard lock(m_mutex);
        const auto bytes = key.compressed_payload.size();
        if (bytes > kMaxBytes)
            return;
        if (const auto previous = m_facts.find(key.id); previous != m_facts.end()) {
            if (ChunkRecordKeyOf(previous->second.record) == key &&
                (inputs.empty() || previous->second.serialization_inputs == inputs)) {
                previous->second.facts = facts;
                return;
            }
            m_bytes -= previous->second.record.compressed_payload.size();
            m_input_bytes -= previous->second.serialization_inputs.size();
            m_decoded_bytes -= previous->second.decoded_bytes;
            m_facts.erase(previous);
        }
        if (m_facts.size() >= kMaxRecords || m_bytes + bytes > kMaxBytes) {
            m_facts.clear();
            m_bytes = 0;
            m_input_bytes = 0;
            m_decoded_bytes = 0;
        }
        m_bytes += bytes;
        RegionRecord record;
        record.id = key.id;
        record.lod_level = key.lod_level;
        record.flags = key.flags;
        record.uncompressed_size = key.uncompressed_size;
        record.compressed_payload = key.compressed_payload;
        // Optional serialization reuse must never evict facts needed by commit admission.
        const bool retain_inputs = inputs.size() <= kMaxInputBytes - m_input_bytes;
        if (retain_inputs)
            m_input_bytes += inputs.size();
        m_facts.emplace(
            key.id, Entry{std::move(record), facts, retain_inputs ? inputs : std::string{}, {}, 0});
    }

private:
    struct Entry {
        RegionRecord record;
        ChunkRecordFacts facts;
        std::string serialization_inputs;
        std::shared_ptr<Chunk> decoded;
        std::size_t decoded_bytes = 0;
    };
    static constexpr std::size_t kMaxRecords = 65536;
    static constexpr std::size_t kMaxBytes = std::size_t{256} * 1024 * 1024;
    static constexpr std::size_t kMaxInputBytes = std::size_t{64} * 1024 * 1024;
    static constexpr std::size_t kMaxDecodedBytes = std::size_t{256} * 1024 * 1024;
    std::mutex m_mutex;
    std::size_t m_bytes = 0;
    std::size_t m_input_bytes = 0;
    std::size_t m_decoded_bytes = 0;
    std::unordered_map<ChunkID, Entry> m_facts;
};

AdmittedChunkRecords& AdmittedChunkRecordCache() {
    static AdmittedChunkRecords cache;
    return cache;
}

bool SdfLatticeAdmissible(const Chunk& chunk) {
    constexpr std::size_t kLattice =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    return chunk.sdf_data.empty() || chunk.sdf_data.size() == kLattice;
}

ChunkRecordFacts DecodedChunkRecordFacts(const Chunk& chunk) {
    return ChunkRecordFacts{chunk.get_coords(),
                            SdfLatticeAdmissible(chunk),
                            chunk.has_simulation_authority(),
                            false,
                            chunk.has_water_authority(),
                            chunk.has_terrain_authority() && !chunk.sdf_data.empty()};
}

// Exact record bytes gate both facts and the transfer of a cold validation decode.
// Transferred chunks leave the cache before the caller can mutate them.
bool AdmitChunkRecord(const RegionRecord& record,
                      const std::filesystem::path& path,
                      std::vector<std::string>* errors,
                      ChunkRecordFacts& facts,
                      std::shared_ptr<Chunk>* decoded,
                      bool validation_only = false,
                      bool cache_unretained = false,
                      bool strict_water = false) {
    const ChunkRecordKey key = ChunkRecordKeyOf(record);
    auto& pending = PendingChunkAdmissions();
    if (pending) {
        if (const auto* found = pending->find(key)) {
            if (strict_water && !found->facts.strict_water) {
                AddError(errors, "Saved water authority refused");
                return false;
            }
            facts = found->facts;
            if (decoded)
                *decoded = pending->take(record.id);
            return true;
        }
    }
    const auto cached_facts = AdmittedChunkRecordCache().find(key);
    if (cached_facts) {
        if (strict_water && !cached_facts->strict_water) {
            AddError(errors, "Saved water authority refused");
            return false;
        }
        if (!decoded) {
            facts = *cached_facts;
            return true;
        }
        if (auto admitted = AdmittedChunkRecordCache().take_decoded(key)) {
            facts = *cached_facts;
            *decoded = std::move(admitted);
            return true;
        }
    }
    bool water_valid = false;
    auto chunk = DecodeChunkRecord(record, path, errors, nullptr, strict_water, &water_valid);
    if (!chunk)
        return false;
    facts = DecodedChunkRecordFacts(*chunk);
    facts.strict_water = water_valid;
    // The decode is a pure function of these bytes, so a chunk whose canonical inputs still
    // equal the decoded ones is already stored by this record and needs no new encoding.
    AdmittedChunkRecordCache().remember(key, facts, ChunkSnapshotInputBytes(*chunk));
    if (decoded)
        *decoded = std::move(chunk);
    else if (pending && validation_only && pending->retain(record, facts, chunk))
        return true;
    else if (cache_unretained)
        // Cold admission also visits chunks outside the initial retain set. Transfer those
        // decodes to later activation reads, including reads on the adopting owner thread.
        AdmittedChunkRecordCache().remember_decoded(key, chunk);
    return true;
}

bool RepairOwnedWaterRecordFlag(Chunk& chunk, const RegionRecord& record) {
    if ((record.flags & kRecordFlagEdited) == 0u && chunk.has_water_authority()) {
        chunk.mark_dirty_for_save();
        return true;
    }
    return false;
}

// Legacy containers predate water authority, so evolved water on a generated
// chunk was saved without the edited flag. Keep that water instead of
// regenerating it; the chunk stays save-dirty until an indexed save records it.
bool PromoteLegacyWaterRecord(Chunk& chunk, const RegionRecord& record) {
    if (RepairOwnedWaterRecordFlag(chunk, record))
        return true;
    if ((record.flags & kRecordFlagEdited) != 0u)
        return false;
    if ((record.flags & kRecordFlagWaterPresent) == 0u &&
        !chunk.has_water_sim.load(std::memory_order_acquire))
        return false;
    chunk.set_water_authority();
    chunk.mark_sdf_generated_current_params();
    return true;
}

class WorldPersistenceRefusal : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

bool HasWaterArrays(const Chunk& chunk) {
    return !chunk.water_depth_mm.empty() || !chunk.water_bed_mm.empty() ||
           !chunk.water_edge_flux.empty() || !chunk.water_level_data.empty() ||
           !chunk.water_flow_data.empty() || !chunk.water_sim_terrain_height.empty();
}

bool HasWaterPayload(const Chunk& chunk) {
    return chunk.has_water_sim.load() || HasWaterArrays(chunk);
}

bool HasPersistedWater(const Chunk& chunk) {
    return chunk.has_water_authority() || HasWaterPayload(chunk);
}

bool IsLegacyWaterRetirement(const Chunk& chunk) {
    return chunk.has_pending_water_retirement() && !chunk.has_simulation_authority();
}

bool NeedsLegacyWaterMigration(const Chunk& chunk, bool unowned_legacy, bool legacy_container) {
    if (unowned_legacy || chunk.get_coords().y != 0) {
        return HasPersistedWater(chunk);
    }
    // Empty owned canonical records can validly be dormant. Present incomplete
    // legacy payloads must still reach admission and refuse, even if already owned.
    return legacy_container && HasWaterPayload(chunk) && !chunk.has_complete_water_state();
}

bool EqualLegacyWater(const Chunk& lhs, const Chunk& rhs) {
    // Value-equal signed zeros also coalesce. Mirrors participate because
    // queries, sources and resolution changes consume them after admission.
    return lhs.water_depth_mm == rhs.water_depth_mm && lhs.water_bed_mm == rhs.water_bed_mm &&
           lhs.water_edge_flux == rhs.water_edge_flux &&
           lhs.water_level_data == rhs.water_level_data &&
           lhs.water_flow_data == rhs.water_flow_data &&
           lhs.water_sim_terrain_height == rhs.water_sim_terrain_height &&
           lhs.water_rest_level == rhs.water_rest_level &&
           lhs.current_water_resolution.load() == rhs.current_water_resolution.load() &&
           lhs.has_water_sim.load() == rhs.has_water_sim.load() &&
           lhs.is_water_sleeping.load() == rhs.is_water_sleeping.load() &&
           lhs.ticks_below_threshold == rhs.ticks_below_threshold &&
           lhs.max_water_delta_last_tick == rhs.max_water_delta_last_tick;
}

// Load-time only: at most 4096 legacy sources and one destination per column.
// Encoded input and combined source/destination/copy heap have separate 256 MiB
// budgets; each water grid has at most 1024 cells. No disk writes occur here:
// the next ordinary save transaction publishes these dirty records.
void MigrateLegacyWaterColumns(WorldStreamingState& state,
                               const std::vector<std::shared_ptr<Chunk>>& sources) {
    std::map<ChunkID, std::shared_ptr<Chunk>> columns;
    constexpr std::size_t kMaxMigrationBytes = std::size_t{256} * 1024 * 1024;
    std::size_t migration_bytes = 0;
    for (const auto& source : sources) {
        const auto source_bytes = source->estimated_heap_bytes();
        if (source_bytes > kMaxMigrationBytes - migration_bytes) {
            throw WorldPersistenceRefusal(
                "Saved-input admission refused: legacy water migration storage cap.");
        }
        migration_bytes += source_bytes;
        if (!HasValidWaterColumnState(*source)) {
            throw WorldPersistenceRefusal(
                "Saved-input admission refused: incomplete legacy water record.");
        }
        auto coords = source->get_coords();
        coords.y = 0;
        // Sources arrive in packed-id order. Without surface water, retain the
        // first record verbatim; never average, resample or combine fluxes.
        columns.emplace(Chunk::calculate_id(coords), source);
    }
    // Admission retained every existing destination, including cold Y=0 terrain.
    // A missing staged destination is proven absent from the validated inventory.
    std::map<ChunkID, std::shared_ptr<Chunk>> destinations;
    for (auto& [id, source] : columns) {
        auto destination = state.find_chunk(id);
        if (!destination) {
            destination = std::make_shared<Chunk>(Chunk::decode_id(id));
        }
        if (HasPersistedWater(*destination)) {
            if (!HasValidWaterColumnState(*destination)) {
                throw WorldPersistenceRefusal(
                    "Saved-input admission refused: incomplete legacy water destination.");
            }
            // Enabled frame-water sources resolved to Y=0. On conflict its saved
            // grid is the column authority, including dormant/Off state. Equal
            // records keep the old first representative (including signed zeros),
            // so every previously admitted migration remains byte-identical.
            if (!EqualLegacyWater(*destination, *source)) {
                source = destination;
            }
        }
        // Charge destination terrain plus a second grid before copying. The
        // extra source charge conservatively includes its terrain and mirrors.
        const auto destination_bytes = destination->estimated_heap_bytes();
        const auto copy_bytes = source->estimated_heap_bytes();
        if (destination_bytes > kMaxMigrationBytes - migration_bytes ||
            copy_bytes > kMaxMigrationBytes - migration_bytes - destination_bytes) {
            throw WorldPersistenceRefusal(
                "Saved-input admission refused: legacy water migration storage cap.");
        }
        migration_bytes += destination_bytes + copy_bytes;
        destinations.emplace(id, destination);
    }
    // Only private load staging changes below. A subsequent allocation/read
    // refusal discards the entire staged world; live owners and saved bytes stay intact.
    for (const auto& [id, source] : columns) {
        auto& destination = *destinations.at(id);
        if (&destination != source.get()) {
            destination.water_depth_mm = source->water_depth_mm;
            destination.water_bed_mm = source->water_bed_mm;
            destination.water_edge_flux = source->water_edge_flux;
            destination.water_level_data = source->water_level_data;
            destination.water_flow_data = source->water_flow_data;
            destination.water_sim_terrain_height = source->water_sim_terrain_height;
            destination.water_rest_level = source->water_rest_level;
            destination.current_water_resolution.store(source->current_water_resolution.load());
            destination.has_water_sim.store(source->has_water_sim.load());
            destination.is_water_sleeping.store(source->is_water_sleeping.load());
            destination.max_water_delta_last_tick = source->max_water_delta_last_tick;
            destination.ticks_below_threshold = source->ticks_below_threshold;
            destination.water_mesh_dirty_ticks = source->water_mesh_dirty_ticks;
        }
        destination.set_water_authority();
        destination.mark_dirty_for_save();
        if (!state.contains_chunk(id)) {
            state.insert_chunk(destinations.at(id));
        }
    }
    for (const auto& source : sources) {
        if (source->get_coords().y != 0) {
            source->retire_legacy_water();
            // Preserve terrain ownership. Dirty unowned retirements also stay
            // retained until commit; claiming terrain here could turn a valid
            // water-only layer into an invalid owned record without an SDF.
        }
    }
}

std::uint8_t ChunkRecordFlags(const Chunk& chunk, std::uint8_t previous_flags) {
    std::uint8_t flags = 0;
    // Edited/authoritative is sticky: once a chunk record was persisted with
    // post-generation edits it stays authoritative even after the in-memory
    // dirty flag is cleared by the save.
    // A pending, unowned migration retirement also retires its former
    // water-owned flag, independently of terrain generation and dirty revisions.
    const bool retired_water = IsLegacyWaterRetirement(chunk);
    if (chunk.has_simulation_authority() ||
        ((previous_flags & kRecordFlagEdited) != 0u && !retired_water)) {
        flags |= kRecordFlagEdited;
    }
    if (chunk.has_water_sim.load(std::memory_order_acquire) || !chunk.water_mesh_vertices.empty()) {
        flags |= kRecordFlagWaterPresent;
    }
    return flags;
}

bool ParseRegionFileName(const std::filesystem::path& path, int& rx, int& rz) {
    if (path.extension() != kRegionFileExtension)
        return false;
    const std::string stem = Filesystem::GenericUtf8PathString(path.stem());
    if (stem.rfind("r.", 0) != 0)
        return false;
    const auto split = stem.find('.', 2);
    if (split == std::string::npos)
        return false;
    const char* begin = stem.data();
    const auto x = std::from_chars(begin + 2, begin + split, rx);
    const auto z = std::from_chars(begin + split + 1, begin + stem.size(), rz);
    return x.ec == std::errc{} && x.ptr == begin + split && z.ec == std::errc{} &&
           z.ptr == begin + stem.size() &&
           stem == "r." + std::to_string(rx) + "." + std::to_string(rz);
}

void ChargeInventoryProbe(AuthorityReadBudget* budget) {
    if (budget && !AuthorityReadBudget::Charge(1, budget->limits.probes, budget->probes))
        throw WorldPersistenceRefusal("authority inventory probe limit exceeded");
}

void RefuseObsoleteWorldArtifacts(const std::filesystem::path& save_dir,
                                  AuthorityReadBudget* budget = nullptr) {
    const std::array paths{WorldSaveService::world_state_path(save_dir),
                           save_dir / kChunksDirectoryName / kWorldStateBackupFileName};
    for (const auto& path : paths) {
        ChargeInventoryProbe(budget);
        std::error_code error;
        const auto status = PublicationFilesystem::symlink_status(path, error);
        if (error && error != std::errc::no_such_file_or_directory)
            throw WorldPersistenceRefusal("unreadable world persistence artifact: " +
                                          Filesystem::GenericUtf8PathString(path));
        if (status.type() != std::filesystem::file_type::not_found)
            throw WorldPersistenceRefusal(WorldSaveService::kObsoleteWorldMessage);
    }
}

struct WorldPersistenceInventory {
    bool directories_present = false;
    bool present = false;
    std::vector<std::filesystem::path> region_files;
};

WorldPersistenceInventory ReadWorldPersistenceInventory(const std::filesystem::path& save_dir,
                                                        const std::stop_token& stop,
                                                        bool has_generation,
                                                        AuthorityReadBudget* budget = nullptr) {
    RefuseObsoleteWorldArtifacts(save_dir, budget);
    WorldPersistenceInventory inventory;
    const auto chunks_dir = save_dir / kChunksDirectoryName;
    const auto region_dir = WorldSaveService::region_directory(save_dir);
    ChargeInventoryProbe(budget);
    const auto chunks_status = InspectPersistenceDirectory(chunks_dir, save_dir);
    if (chunks_status == PersistenceDirectory::Missing)
        return inventory;
    if (chunks_status == PersistenceDirectory::Invalid)
        throw WorldPersistenceRefusal("corrupt world persistence directory: " +
                                      Filesystem::GenericUtf8PathString(chunks_dir));
    ChargeInventoryProbe(budget);
    for (const auto& entry : PublicationFilesystem::DirectoryEntries(chunks_dir)) {
        const auto entry_path = PublicationFilesystem::EntryPath(chunks_dir, entry);
        ChargeInventoryProbe(budget);
        if (stop.stop_requested())
            throw WorldPersistenceRefusal("Saved-world validation cancelled.");
        if (entry_path != region_dir ||
            InspectPersistenceDirectory(entry_path, save_dir) != PersistenceDirectory::Present)
            throw WorldPersistenceRefusal("corrupt or unknown world persistence artifact: " +
                                          Filesystem::GenericUtf8PathString(entry_path));
    }
    ChargeInventoryProbe(budget);
    const auto region_status = InspectPersistenceDirectory(region_dir, save_dir);
    if (region_status == PersistenceDirectory::Missing)
        return inventory;
    if (region_status == PersistenceDirectory::Invalid)
        throw WorldPersistenceRefusal("corrupt world persistence directory: " +
                                      Filesystem::GenericUtf8PathString(region_dir));
    inventory.directories_present = true;
    ChargeInventoryProbe(budget);
    for (const auto& entry : PublicationFilesystem::DirectoryEntries(region_dir)) {
        const auto entry_path = PublicationFilesystem::EntryPath(region_dir, entry);
        ChargeInventoryProbe(budget);
        if (stop.stop_requested())
            throw WorldPersistenceRefusal("Saved-world validation cancelled.");
        int rx = 0, rz = 0;
        if (entry_path == snapshot_index_path(save_dir))
            continue;
        if (budget && entry_path.extension() == kRegionFileExtension &&
            !ParseRegionFileName(entry_path, rx, rz))
            throw WorldPersistenceRefusal("unrecognised region file name");
        const std::shared_lock read(detail::RegionFileSyncFor(entry_path).publication);
        // A retired plant file may disappear under its publication lock; a dangling link
        // remains invalid. Payload readers verify type and bytes through the same handle.
        const auto status = PublicationFilesystem::symlink_status(entry_path);
        if (!PublicationFilesystem::exists(status) &&
            entry_path == WorldSaveService::plant_entities_path(save_dir))
            continue;
        if (!PublicationFilesystem::is_regular_file(status))
            throw WorldPersistenceRefusal("corrupt world persistence artifact: " +
                                          Filesystem::GenericUtf8PathString(entry_path));
        if (entry_path == WorldSaveService::world_manifest_path(save_dir) ||
            entry_path == WorldSaveService::plant_entities_path(save_dir) ||
            entry_path == WorldSaveService::plant_identities_path(save_dir) ||
            entry_path == save_dir / kSessionRosterPath ||
            entry_path == save_dir / Luminumbra::Containers::kContainerStatePath ||
            entry_path == save_dir / Luminumbra::Persistence::kTraceFieldStatePath ||
            entry_path == save_dir / Luminumbra::Persistence::kExploredAreaPath ||
            entry_path == save_dir / Luminumbra::Persistence::kDiscoveredPlacesPath ||
            entry_path == save_dir / Luminumbra::Persistence::kComponentStatePath ||
            entry_path == save_dir / SimulationPendingState::kMember ||
            entry_path == WorldSaveService::ground_objects_path(save_dir) ||
            entry_path == WorldSaveService::field_pages_path(save_dir) ||
            entry_path == WorldSaveService::active_regions_path(save_dir)) {
            inventory.present = true;
        } else if (ParseRegionFileName(entry_path, rx, rz)) {
            if (budget && !AuthorityReadBudget::Charge(1, budget->limits.members, budget->members))
                throw WorldPersistenceRefusal("authority member limit exceeded");
            // Authority inventories retain at most limits.members paths, also bounded by probes.
            if (budget) {
                budget->charge_storage(entry_path.native().size() + 1,
                                       64 * sizeof(std::filesystem::path::value_type));
                budget->charge_storage(4, sizeof(std::filesystem::path));
            }
            inventory.region_files.push_back(entry_path);
            inventory.present = true;
        } else {
            throw WorldPersistenceRefusal("corrupt or unknown region file: " +
                                          Filesystem::GenericUtf8PathString(entry_path));
        }
    }
    // An empty destination is a clean miss. Installed snapshot members may
    // never supply an implicit revision, even if both controls were removed.
    if (!has_generation && inventory.present &&
        (!inventory.region_files.empty() || !SaveTransaction::active_for(save_dir)))
        throw WorldPersistenceRefusal(FormatGate{}.stable()
                                          ? kPreStableSaveMessage
                                          : WorldSaveService::kObsoleteTerrainMessage);
    return inventory;
}

bool FileBytesEqual(const std::filesystem::path& path, const std::string& bytes);

// Publishes the manifest inside the active transaction. An unprotected manifest
// with identical bytes stays in place; a changed one is protected before the write.
bool PublishTransactionManifest(const std::filesystem::path& save_dir,
                                const std::string& bytes,
                                std::vector<std::string>* errors) {
    constexpr const char* kManifest = "chunks/region/world-manifest.json";
    auto* transaction = SaveTransaction::active_for(save_dir);
    if (transaction && !transaction->member_is_protected(kManifest)) {
        if (FileBytesEqual(save_dir / kManifest, bytes))
            return true;
        if (!transaction->protect({kManifest}, errors))
            return false;
    }
    return WorldSaveService::write_member_bytes(save_dir, kManifest, bytes, errors);
}

bool EncodeWorldManifest(bool indexed, std::string& bytes) {
    const nlohmann::json manifest = {
        {"schema", indexed ? kIndexedWorldManifestSchema : kWorldManifestSchema},
        {"container", "LMR1"},
        {"container_version", kRegionVersion},
        {"terrainGenerationRevision", WorldSaveService::kTerrainGenerationRevision},
        {"authorityRulesRevision",
         luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision}};
    if constexpr (FormatGate{}.stable())
        return SaveFormatRegistry{}.EncodeManifest(manifest, bytes).empty();
    return BoundedJsonDump(manifest, SavedInputLimits::kManifestBytes, bytes, 4);
}

bool WriteWorldManifest(const std::filesystem::path& manifest_path,
                        std::vector<std::string>* errors) {
    const detail::RegionFileWriteGuard transaction(manifest_path);
    const auto save_dir = manifest_path.parent_path().parent_path().parent_path();
    const auto* active = SaveTransaction::active_for(save_dir);
    std::string bytes;
    if (!EncodeWorldManifest(active != nullptr, bytes)) {
        AddError(errors, "world manifest exceeds 2 MiB compatibility limit");
        return false;
    }
    if (active)
        return PublishTransactionManifest(save_dir, bytes, errors);
    std::filesystem::path temp;
    const auto staging = WorldSaveService::region_staging_path(manifest_path);
    ReclaimAbandonedStaging(staging);
    // An identical manifest is already durable, so it stays in place.
    const bool unchanged = FileBytesEqual(manifest_path, bytes);
    if (!unchanged && !WriteDurableRegionTemp(staging, bytes, temp, errors))
        return false;
    if (!unchanged &&
        InterruptBeforeRegionReplaceForTesting().exchange(false, std::memory_order_acq_rel)) {
        RemoveTemporaryFile(temp);
        AddError(errors, "interrupted before world manifest replacement");
        return false;
    }
    if (!unchanged && !CreatePayloadDirectory(manifest_path, errors)) {
        RemoveTemporaryFile(temp);
        return false;
    }
    if (!unchanged && !ReplaceMember(temp, manifest_path, errors)) {
        RemoveTemporaryFile(temp);
        return false;
    }
    return true;
}

bool MissingWorldControls(const std::filesystem::path& save_dir) {
    return SavedInputFile(save_dir / "world_info.json").missing() &&
           SavedInputFile(WorldSaveService::world_manifest_path(save_dir)).missing();
}

// A validated standalone save can start with a plant roster or an anchor
// ledger, before any chunks exist. Indexed writers finalize their own envelope.
bool EnsureStandaloneManifest(const std::filesystem::path& save_dir,
                              std::vector<std::string>* errors) {
    return !MissingWorldControls(save_dir) ||
           WriteWorldManifest(WorldSaveService::world_manifest_path(save_dir), errors);
}

// Pure value parser shared by admission and clock restoration. Semantic diagnostics precede
// fingerprint comparisons; valid edits still have to match the committed index.
bool ReadWaterCursor(const nlohmann::json& metadata, std::size_t& cursor, std::string& error) {
    cursor = 0;
    if (!metadata.contains("waterSimCursor"))
        return true;
    const auto& value = metadata.at("waterSimCursor");
    if (!value.is_number_unsigned() ||
        value.get<std::uint64_t>() > std::numeric_limits<std::size_t>::max()) {
        error = "Corrupt world metadata: invalid water simulation cursor.";
        return false;
    }
    cursor = value.get<std::size_t>();
    return true;
}

// Optional legacy-save ambient tick. Regions-off saves have no regional clock, so
// this records the simulation tick the ambient fields (wind, weather, Aether)
// were advanced to; absent means the fresh-boot tick 0.
bool ReadLegacyAmbientTick(const nlohmann::json& metadata,
                           std::uint64_t& tick,
                           std::string& error) {
    tick = 0;
    if (!metadata.contains("legacyAmbientTick"))
        return true;
    const auto& value = metadata.at("legacyAmbientTick");
    if (!value.is_number_unsigned()) {
        error = "Corrupt world metadata: invalid legacy ambient tick.";
        return false;
    }
    tick = value.get<std::uint64_t>();
    return true;
}

// The unreleased v4 envelope stores three finite floats within the simulation
// anchor domain, before wind restoration converts horizontal coordinates to cells.
bool ValidWeatherScheduleAnchor(const nlohmann::json& anchor) {
    if (!anchor.is_array() || anchor.size() != 3)
        return false;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto& coordinate = anchor.at(axis);
        if (!coordinate.is_number())
            return false;
        const auto value = coordinate.get<double>();
        if (!ValidSimulationAnchorCoordinate(value, axis != 1))
            return false;
    }
    return world::ActiveRegionLedger::valid_anchor(
        Vec3(anchor.at(0).get<float>(), anchor.at(1).get<float>(), anchor.at(2).get<float>()));
}

// Metadata-only worlds and standalone chunk snapshots each need a generation
// marker. Never infer a revision from the platform that is opening the save.
std::string CheckTerrainGenerationRevision(const nlohmann::json& document) {
    const auto revision = document.find("terrainGenerationRevision");
    if (revision == document.end())
        return WorldSaveService::kObsoleteTerrainMessage;
    if (!revision->is_number_integer() || (!revision->is_number_unsigned() && *revision < 0))
        return "corrupt terrain generation revision";
    const auto value = revision->get<std::uint64_t>();
    if (value < WorldSaveService::kTerrainGenerationRevision)
        return WorldSaveService::kObsoleteTerrainMessage;
    if (value > WorldSaveService::kTerrainGenerationRevision)
        return "unsupported future terrain generation revision " + revision->dump();
    return {};
}

// Either control can be the only one present. Check before fingerprinting
// or decoding any payload, including on writes to an existing destination.
std::string CheckSaveRevisions(const nlohmann::json& document) {
    if (const auto error = CheckTerrainGenerationRevision(document); !error.empty())
        return error;
    constexpr auto current = luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision;
    const auto revision = document.find("authorityRulesRevision");
    if (revision != document.end()) {
        if (!revision->is_number_integer() || (!revision->is_number_unsigned() && *revision < 0))
            return "Saved-input admission refused: corrupt authority rules revision.";
        const auto value = revision->get<std::uint64_t>();
        if (value == current)
            return {};
        if (value > current)
            return "Saved-input admission refused: unsupported future authority rules revision " +
                   revision->dump() + ".";
    }
    return "Saved-input admission refused: this world predates authority rules revision " +
           std::to_string(current) + ". Create a new world. Migration is not supported.";
}

// Metadata gate shared by load_world and member_digest. Returns an empty string when the file is
// absent or valid, else the rejection message. Malformed JSON throws like before.
std::string CheckMetadataValue(const nlohmann::json& metadata,
                               std::int64_t* snapshot_format = nullptr) {
    if (!metadata.is_object())
        return "corrupt world metadata: expected an object";
    if (const auto error = FormatGate{}.CheckMetadata(metadata); !error.empty())
        return error;
    // Old worlds can contain only metadata: no chunk container exists yet
    // to reveal their version. Refuse them before the clean-miss path.
    if (!metadata.contains("container_version"))
        return WorldSaveService::kObsoleteWorldMessage;
    const auto& version = metadata.at("container_version");
    if (!version.is_number_integer())
        return "corrupt world metadata container version";
    if (version != WorldSaveService::kContainerVersion &&
        version != WorldSaveService::kIndexedMetadataVersion &&
        version != kScheduledWeatherMetadataVersion) {
        if (version >= 0 && version < WorldSaveService::kContainerVersion)
            return WorldSaveService::kObsoleteWorldMessage;
        if (version > kScheduledWeatherMetadataVersion)
            return "unsupported future world metadata container version " + version.dump();
        return "corrupt world metadata container version";
    }
    if (const auto error = CheckSaveRevisions(metadata); !error.empty())
        return error;
    const bool scheduled = version == kScheduledWeatherMetadataVersion;
    if (metadata.contains("weatherSchedule") != scheduled ||
        metadata.contains("weatherScheduleTick") != scheduled ||
        metadata.contains("weatherScheduleAnchor") != scheduled)
        return "corrupt world metadata: weather schedule version mismatch";
    if (scheduled) {
        const auto& encoding = metadata.at("weatherSchedule");
        const auto& tick = metadata.at("weatherScheduleTick");
        Systems::WeatherSchedule schedule;
        if (!ValidWeatherScheduleAnchor(metadata.at("weatherScheduleAnchor")) ||
            !encoding.is_string() ||
            !Systems::WeatherSchedule::Decode(encoding.get_ref<const std::string&>(), schedule) ||
            !tick.is_number_integer() || (!tick.is_number_unsigned() && tick < 0) ||
            tick >= world::WorldClock::kTickLimit ||
            // Calendar-bearing saves use the regional clock. No writer emits a
            // nonzero schedule clock without its matching simulation clock.
            (metadata.contains("calendar") && tick != 0 && !metadata.contains("simulationTick")) ||
            (metadata.contains("simulationTick") && metadata.at("simulationTick") != tick))
            return "corrupt world metadata: invalid weather schedule";
    }
    if (const auto seed_error = world::ValidateWorldSeedMetadata(metadata); !seed_error.empty())
        return seed_error;
    if (const auto revision_error = world::ValidateTerrainMesherRevisionMetadata(metadata);
        !revision_error.empty())
        return revision_error;
    if (const auto kit_error = world::ValidateRockKitMetadata(metadata); !kit_error.empty())
        return kit_error;
    if (metadata.contains("simulationTick") || metadata.contains("calendar") ||
        metadata.contains("renderCalendar")) {
        world::WorldClock clock;
        std::string error;
        std::optional<Vec3> anchor;
        std::optional<world::WorldCalendar> render_calendar;
        if (!Persistence::WorldClockAuthority::ReadMetadata(metadata, clock, error) ||
            !ReadAmbientAnchor(metadata, anchor, error) ||
            !world::WorldClock::read_render_calendar(metadata, render_calendar, error))
            return error;
    }
    if (metadata.contains("snapshotFormat") &&
        (!metadata.at("snapshotFormat").is_number_integer() || metadata.at("snapshotFormat") != 1))
        return "inconsistent snapshot: unsupported snapshot format";
    std::size_t cursor = 0;
    std::string cursor_error;
    if (!ReadWaterCursor(metadata, cursor, cursor_error))
        return cursor_error;
    std::uint64_t legacy_ambient_tick = 0;
    if (!ReadLegacyAmbientTick(metadata, legacy_ambient_tick, cursor_error))
        return cursor_error;
    if (snapshot_format != nullptr)
        *snapshot_format = metadata.contains("snapshotFormat") ||
                                   version == WorldSaveService::kIndexedMetadataVersion
                               ? 1
                               : 0;
    return {};
}

// Legacy direct metadata writes retain their opaque-byte contract. Admit new
// schedule fields and explicit unsupported versions before any publication.
std::string CheckMetadataVersionInput(const nlohmann::json& metadata) {
    if constexpr (FormatGate{}.stable())
        return CheckMetadataValue(metadata);
    if (metadata.contains("weatherSchedule") || metadata.contains("weatherScheduleTick") ||
        metadata.contains("weatherScheduleAnchor") ||
        (metadata.contains("container_version") && metadata.at("container_version") != 1 &&
         metadata.at("container_version") != WorldSaveService::kContainerVersion &&
         metadata.at("container_version") != WorldSaveService::kIndexedMetadataVersion))
        return CheckMetadataValue(metadata);
    if (metadata.contains("container_version") && metadata.at("container_version") != 1) {
        if (const auto error = CheckSaveRevisions(metadata); !error.empty())
            return error;
    }
    if (auto seed_error = world::ValidateWorldSeedMetadata(metadata); !seed_error.empty())
        return seed_error;
    if (auto revision_error = world::ValidateTerrainMesherRevisionMetadata(metadata);
        !revision_error.empty())
        return revision_error;
    return world::ValidateRockKitMetadata(metadata);
}

std::string CheckMetadataFile(const std::filesystem::path& save_dir,
                              std::int64_t* snapshot_format = nullptr) {
    const auto metadata_path = save_dir / "world_info.json";
    nlohmann::json metadata;
    bool missing = false;
    if (!ReadSavedJson(metadata_path, SavedInputLimits::kMetadataBytes, metadata, missing, true) ||
        (!missing && !AdmitMetadata(metadata)))
        return "Saved-input admission refused: unreadable or oversized world metadata.";
    if (missing)
        return {};
    return CheckMetadataValue(metadata, snapshot_format);
}

// Manifest gate shared by load_world and member_digest (same contract as CheckMetadataFile).
std::string CheckManifestValue(const nlohmann::json& manifest, std::string_view bytes) {
    if (manifest.is_object() && manifest.contains("schema") && manifest.at("schema").is_string()) {
        const auto schema = manifest.at("schema").get<std::string>();
        const std::string prefix = "luminumbra.persistence.world_manifest.v";
        if (schema.rfind(prefix, 0) == 0 && schema != kWorldManifestSchema &&
            schema != kIndexedWorldManifestSchema) {
            unsigned version = 0;
            const auto parsed = std::from_chars(
                schema.data() + prefix.size(), schema.data() + schema.size(), version);
            if (parsed.ec == std::errc{} && parsed.ptr == schema.data() + schema.size()) {
                if (version > 2)
                    return "unsupported future world manifest schema: " + schema;
                if (version == 0)
                    return WorldSaveService::kObsoleteWorldMessage;
            }
        }
    }
    if (!manifest.is_object() || !manifest.contains("schema") ||
        (manifest.at("schema") != kWorldManifestSchema &&
         manifest.at("schema") != kIndexedWorldManifestSchema) ||
        !manifest.contains("container") || manifest.at("container") != "LMR1" ||
        !manifest.contains("container_version") ||
        !manifest.at("container_version").is_number_integer())
        return "corrupt or unknown world manifest identity/version";
    const auto& version = manifest.at("container_version");
    if (version != kRegionVersion) {
        if (version >= 0 && version < kRegionVersion)
            return WorldSaveService::kObsoleteWorldMessage;
        if (version > kRegionVersion)
            return "unsupported future world manifest container version " + version.dump();
        return "corrupt world manifest container version";
    }
    if constexpr (FormatGate{}.stable()) {
        if (auto error = SaveFormatRegistry{}.CheckManifest(manifest, bytes); !error.empty())
            return error;
    } else if (auto error = FormatGate{}.CheckMetadata(manifest); !error.empty()) {
        return error;
    }
    return CheckSaveRevisions(manifest);
}

// Fingerprint of a region file's lod-0 record stream: records by ascending id, each as
// u64 id | u8 flags | u32 raw_size | u32 compressed_size | compressed payload. Far-LOD records and
// file order never change it. A file without lod-0 records is not a snapshot member
// (present=false).
MemberDigest Lod0Fingerprint(const std::vector<RegionRecord>& records) {
    std::vector<const RegionRecord*> lod0;
    for (const RegionRecord& record : records) {
        if (record.lod_level == 0)
            lod0.push_back(&record);
    }
    MemberDigest digest;
    if (lod0.empty())
        return digest;
    std::sort(lod0.begin(), lod0.end(), [](const RegionRecord* lhs, const RegionRecord* rhs) {
        return lhs->id < rhs->id;
    });
    std::uint64_t hash = 14695981039346656037ull;
    // Pointer loop over a local: every lod-0 payload byte passes here on each validation.
    const auto fold = [&hash](const std::string& bytes) {
        std::uint64_t value = hash;
        const auto* byte = reinterpret_cast<const unsigned char*>(bytes.data());
        for (const auto* const end = byte + bytes.size(); byte != end; ++byte) {
            value ^= *byte;
            value *= 1099511628211ull;
        }
        hash = value;
    };
    for (const RegionRecord* record : lod0) {
        std::string header;
        AppendU64(header, record->id);
        header.push_back(static_cast<char>(record->flags));
        AppendU32(header, record->uncompressed_size);
        AppendU32(header, static_cast<std::uint32_t>(record->compressed_payload.size()));
        fold(header);
        fold(record->compressed_payload);
        digest.bytes += header.size() + record->compressed_payload.size();
    }
    digest.present = true;
    digest.fnv64 = hash;
    return digest;
}

std::atomic<std::uint64_t>& RegionFingerprintCounter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

// Lod0Fingerprint is a pure function of the lod-0 records. A region whose lod-0 records equal,
// byte for byte, the ones last hashed at the same path reuses that digest; any changed header or
// payload byte misses and is hashed again, so tamper evidence is compared on every validation.
class RegionFingerprints {
public:
    MemberDigest fingerprint(const std::filesystem::path& path,
                             const std::vector<RegionRecord>& records) {
        std::vector<const RegionRecord*> lod0;
        std::size_t lod0_bytes = 0;
        for (const RegionRecord& record : records) {
            if (record.lod_level != 0)
                continue;
            lod0.push_back(&record);
            lod0_bytes += record.compressed_payload.size();
        }
        if (const auto known = find(path); known && Matches(*known, lod0))
            return known->digest;
        RegionFingerprintCounter().fetch_add(1, std::memory_order_acq_rel);
        const MemberDigest digest = Lod0Fingerprint(records);
        if (digest.present && lod0_bytes <= kMaxBytes)
            remember(path, lod0, lod0_bytes, digest);
        return digest;
    }

private:
    struct Entry {
        std::vector<RegionRecord> lod0;
        std::size_t bytes = 0;
        MemberDigest digest;
    };
    static constexpr std::size_t kMaxRegions = 32;
    static constexpr std::size_t kMaxBytes = std::size_t{256} * 1024 * 1024;

    static bool Matches(const Entry& entry, const std::vector<const RegionRecord*>& lod0) {
        if (entry.lod0.size() != lod0.size())
            return false;
        for (std::size_t index = 0; index < lod0.size(); ++index) {
            const RegionRecord& known = entry.lod0[index];
            const RegionRecord& current = *lod0[index];
            if (known.id != current.id || known.flags != current.flags ||
                known.uncompressed_size != current.uncompressed_size ||
                known.compressed_payload != current.compressed_payload)
                return false;
        }
        return true;
    }

    std::shared_ptr<const Entry> find(const std::filesystem::path& path) {
        const std::lock_guard lock(m_mutex);
        const auto found = m_entries.find(path);
        return found == m_entries.end() ? nullptr : found->second;
    }

    void remember(const std::filesystem::path& path,
                  const std::vector<const RegionRecord*>& lod0,
                  std::size_t lod0_bytes,
                  const MemberDigest& digest) {
        auto entry = std::make_shared<Entry>();
        entry->lod0.reserve(lod0.size());
        for (const RegionRecord* record : lod0)
            entry->lod0.push_back(*record);
        entry->bytes = lod0_bytes;
        entry->digest = digest;
        const std::lock_guard lock(m_mutex);
        if (const auto previous = m_entries.find(path); previous != m_entries.end()) {
            m_bytes -= previous->second->bytes;
            m_entries.erase(previous);
        }
        while (!m_entries.empty() &&
               (m_entries.size() >= kMaxRegions || m_bytes + lod0_bytes > kMaxBytes)) {
            m_bytes -= m_entries.begin()->second->bytes;
            m_entries.erase(m_entries.begin());
        }
        m_bytes += lod0_bytes;
        m_entries.emplace(path, std::move(entry));
    }

    std::mutex m_mutex;
    std::size_t m_bytes = 0;
    std::map<std::filesystem::path, std::shared_ptr<const Entry>> m_entries;
};

MemberDigest RegionLod0Fingerprint(const std::filesystem::path& path,
                                   const std::vector<RegionRecord>& records) {
    static RegionFingerprints fingerprints;
    return fingerprints.fingerprint(path, records);
}

bool DigestRegionRecords(const std::filesystem::path& path,
                         const std::vector<RegionRecord>& records,
                         MemberDigest& out,
                         std::string& error) {
    int rx = 0, rz = 0;
    if (!ParseRegionFileName(path, rx, rz)) {
        error = "unrecognised region file name";
        return false;
    }
    std::vector<std::string> diagnostics;
    const auto first_error = [&diagnostics](const char* fallback) {
        return diagnostics.empty() ? std::string(fallback) : diagnostics.front();
    };
    for (const RegionRecord& record : records) {
        if (record.lod_level == 0) {
            ChunkRecordFacts facts;
            if (!AdmitChunkRecord(record, path, &diagnostics, facts, nullptr, false, false, true)) {
                error = first_error("corrupt chunk record");
                return false;
            }
            if (!facts.lattice_ok) {
                error = "corrupt world chunk SDF lattice";
                return false;
            }
            int chunk_rx = 0;
            int chunk_rz = 0;
            WorldSaveService::region_coords_for_chunk(facts.coords, chunk_rx, chunk_rz);
            if (chunk_rx != rx || chunk_rz != rz) {
                error = "corrupt chunk region identity";
                return false;
            }
        } else {
            const auto tier = static_cast<World::FarLodTier>(record.lod_level);
            if (record.id != World::FarLodStore::tile_record_id(tier, rx, rz)) {
                error = "corrupt far-LOD region identity";
                return false;
            }
            if (!AdmitFarLodRecord(record, rx, rz, &diagnostics)) {
                error = first_error("corrupt far-LOD record");
                return false;
            }
        }
    }
    out = RegionLod0Fingerprint(path, records);
    return true;
}

bool FileBytesEqual(const std::filesystem::path& path, const std::string& bytes) {
    const SavedInputFile input(path);
    SavedInputFile::Version before{}, after{};
    std::uint64_t length = 0;
    if (!input.version(before) || !input.length(length) || length != bytes.size())
        return false;
    std::array<char, 65536> buffer{};
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = std::min(buffer.size(), bytes.size() - offset);
        if (!input.read_exact(buffer.data(), count) ||
            std::memcmp(buffer.data(), bytes.data() + offset, count) != 0)
            return false;
        offset += count;
    }
    return input.at_end() && input.version(after) && before == after;
}

// Joins the active transaction for save_dir, else (indexed directory or pending journal) runs an
// implicit one-writer transaction, else is inert and the caller keeps its legacy code path.
// Owner thread only. Construct BEFORE the first member write; call commit() after the last one.
class TransactionScope {
public:
    TransactionScope(const std::filesystem::path& save_dir,
                     const std::vector<std::string>& relative_paths,
                     std::vector<std::string>* errors,
                     bool require_index = false,
                     CreatedWorldArtifacts* artifacts = nullptr)
        : m_artifacts(artifacts) {
        if (SaveTransaction* active = SaveTransaction::active_for(save_dir)) {
            m_engaged = true;
            m_ok = active->protect(relative_paths, errors);
            return;
        }
        if (const char* error = PublicationFilesystem::SaveVolumeError(save_dir)) {
            m_ok = false;
            AddError(errors, error);
            return;
        }
        WorldSaveService::SaveFormat format;
        if (!journal_pending(save_dir) &&
            !WorldSaveService::read_save_format(save_dir, format, errors)) {
            m_engaged = true;
            m_ok = false;
            return;
        }
        if (!require_index && !format.indexed && !journal_pending(save_dir))
            return;
        // Refuse a known invalid baseline before begin() creates journal/region directories.
        // Pending recovery must still run first: installed metadata may be a partial new member.
        if (!journal_pending(save_dir)) {
            std::string metadata_error;
            try {
                metadata_error = CheckMetadataFile(save_dir);
            } catch (const std::exception& error) {
                metadata_error =
                    std::string("corrupt or unreadable world metadata: ") + error.what();
            }
            if (!metadata_error.empty()) {
                m_engaged = true;
                m_ok = false;
                AddError(errors, metadata_error);
                return;
            }
        }
        SnapshotIndex previous;
        read_snapshot_index(save_dir, previous, nullptr);
        m_facts = std::make_unique<WorldSaveService::SaveFactsScope>(save_dir);
        m_transaction = std::make_unique<SaveTransaction>(
            save_dir, previous.tick, previous.anchors, &WorldSaveService::member_digest, artifacts);
        m_engaged = true;
        // Recover first (begin), then refuse to bless a corrupt baseline: an implicit writer must
        // not overwrite a checksum-mismatched member and publish an index that conceals it.
        m_ok = m_transaction->begin(errors) && m_facts->validate(errors) &&
               m_transaction->protect(relative_paths, errors);
    }
    TransactionScope(const TransactionScope&) = delete;
    TransactionScope& operator=(const TransactionScope&) = delete;
    ~TransactionScope() {
        m_transaction.reset(); // rolls back an uncommitted owned transaction first
        if (m_facts)
            m_facts->discard_deferred();
        m_facts.reset();
    }

    // False when protecting the members failed; the writer must return false.
    [[nodiscard]] bool ok() const {
        return m_ok;
    }
    // True when the writer participates in a transaction (joined or owned).
    [[nodiscard]] bool engaged() const {
        return m_engaged;
    }
    [[nodiscard]] bool owns_transaction() const {
        return static_cast<bool>(m_transaction);
    }
    [[nodiscard]] bool owns_indexed_baseline() const {
        return m_transaction && m_transaction->was_indexed();
    }
    // Owned scopes commit here; joined and inert scopes succeed trivially.
    bool commit(std::vector<std::string>* errors) {
        if (!m_transaction)
            return true;
        const bool committed = WorldSaveService::finalize_indexed_envelope(
                                   m_transaction->save_dir(), errors, m_artifacts) &&
                               m_transaction->commit(errors);
        if (committed)
            m_facts->run_deferred();
        else
            m_facts->discard_deferred();
        return committed;
    }

private:
    bool m_ok = true;
    bool m_engaged = false;
    CreatedWorldArtifacts* m_artifacts = nullptr;
    std::unique_ptr<WorldSaveService::SaveFactsScope> m_facts;
    std::unique_ptr<SaveTransaction> m_transaction;
};

std::string RelativeRegionMember(int rx, int rz) {
    return "chunks/region/r." + std::to_string(rx) + "." + std::to_string(rz) +
           kRegionFileExtension;
}

// Close the input before transaction preparation can take a publication lock.
bool HasPendingMember(const std::filesystem::path& directory) {
    return !SavedInputFile(directory / SimulationPendingState::kMember).missing();
}

bool RequiresPendingIndex(const std::filesystem::path& directory, std::string_view member) {
    return member == SimulationPendingState::kMember ||
           (member == "chunks/region/active-regions.arl" && HasPendingMember(directory));
}

// Digest the exact bounded bytes that were decoded. Commit uses the same
// reader after all siblings have been installed, independent of baseline mode.
bool ReadPendingMember(const std::filesystem::path& directory,
                       SimulationPendingState& pending,
                       MemberDigest& digest,
                       std::string& error,
                       const std::stop_token& stop) {
    digest = {};
    std::string bytes;
    {
        const SavedInputFile input(directory / SimulationPendingState::kMember);
        if (input.missing())
            return true;
        if (!input.read(bytes, SimulationPendingState::kMaxFileBytes, stop)) {
            error = "Unreadable or oversized pending simulation state";
            return false;
        }
    }
    if (!SimulationPendingState::decode(bytes, pending, error))
        return false;
    // Earlier saves store the shared cursor with ground deliveries. If both
    // are present they must describe disjoint sequences under the same cursor.
    const SavedInputFile ground(WorldSaveService::ground_objects_path(directory));
    if (!ground.missing()) {
        std::string json;
        world::GroundObjectStore store;
        world::GroundNotifications notifications;
        if (!ground.read(json, world::GroundObjectStore::kMaxFileBytes, stop) ||
            !world::GroundObjectStore::parse(
                json, std::numeric_limits<std::uint64_t>::max(), store, error, &notifications))
            return false;
        if (notifications.next_sequence != 0 &&
            notifications.next_sequence != pending.next_sequence) {
            error = "Conflicting pending simulation sequence";
            return false;
        }
        for (const auto& event : pending.events) {
            if (std::ranges::binary_search(notifications.events,
                                           event.sequence,
                                           {},
                                           &luminumbra::simulation::SimulationEvent::sequence)) {
                error = "Duplicate pending simulation sequence";
                return false;
            }
        }
    }
    digest = {true, bytes.size(), fnv1a64_bytes(bytes.data(), bytes.size())};
    return true;
}

// Reads the simulation-pending member for a load. Returns an empty string when the member is
// absent or admitted, otherwise the refusal message.
std::string AdmitPendingMember(const std::filesystem::path& save_dir,
                               const SnapshotIndex& snapshot_index,
                               bool indexed,
                               bool requested,
                               SimulationPendingState& staged_pending,
                               MemberDigest& pending_digest,
                               const std::stop_token& stop) {
    // Legacy saves without a ledger may contain an unrelated unindexed file.
    // An enabled session explicitly requests pending authority even before
    // the first region has been scheduled.
    if (!requested && SavedInputFile(WorldSaveService::active_regions_path(save_dir)).missing() &&
        !std::ranges::any_of(snapshot_index.members, [](const SnapshotMember& member) {
            return member.path == SimulationPendingState::kMember && member.present;
        }))
        return {};
    std::string error;
    if (!ReadPendingMember(save_dir, staged_pending, pending_digest, error, stop) ||
        (pending_digest.present && !indexed))
        return "Saved-input admission refused: simulation-pending.spn " + error;
    return {};
}

// Compares every index member with the directory. Returns the offending relative path, or an
// empty string when the directory matches the index exactly. Region digests come from the records
// load_world already read; singleton members are hashed as raw bytes.
std::string VerifySnapshotIndex(const std::filesystem::path& save_dir,
                                const SnapshotIndex& index,
                                const std::map<std::string, MemberDigest>& region_digests,
                                const MemberDigest& pending,
                                const std::stop_token& stop) {
    static const char* const kSingletons[] = {"world_info.json",
                                              "aether_state.efs",
                                              "chunks/region/world-manifest.json",
                                              "chunks/region/plant-entities.json",
                                              "chunks/region/plant-identities.json",
                                              "chunks/region/ground-objects.json",
                                              kSessionRosterPath,
                                              Luminumbra::Containers::kContainerStatePath,
                                              Luminumbra::Persistence::kTraceFieldStatePath,
                                              Luminumbra::Persistence::kExploredAreaPath,
                                              Luminumbra::Persistence::kDiscoveredPlacesPath,
                                              Luminumbra::Persistence::kComponentStatePath,
                                              "chunks/region/field-pages.fpg",
                                              "chunks/region/active-regions.arl"};
    std::set<std::string> listed;
    for (const SnapshotMember& member : index.members) {
        if (stop.stop_requested())
            return "Saved-world validation cancelled.";
        // The directory check validates present derived files, including files
        // outside the index. Missing tiles are recoverable from their LOD-0 inputs.
        if (member.path.starts_with("far/"))
            continue;
        listed.insert(member.path);
        MemberDigest actual;
        const auto region = region_digests.find(member.path);
        const bool is_region = member.path.rfind("chunks/region/r.", 0) == 0;
        if (member.path == SimulationPendingState::kMember) {
            actual = pending;
        } else if (is_region) {
            if (region != region_digests.end())
                actual = region->second;
        } else {
            std::uint64_t bytes = 0;
            std::uint64_t fnv64 = 0;
            bool exists = false;
            if (!hash_file(save_dir / member.path, bytes, fnv64, exists, nullptr, stop))
                return member.path;
            actual.present = exists;
            actual.bytes = bytes;
            actual.fnv64 = fnv64;
            if (member.path == "aether_state.efs" && actual.present) {
                if (stop.stop_requested())
                    return "Saved-world validation cancelled.";
                std::string error;
                if (!WorldSaveService::member_digest_cancellable(
                        save_dir, member.path, actual, error, stop))
                    return stop.stop_requested() ? "Saved-world validation cancelled."
                                                 : member.path + ": " + error;
            }
        }
        if (member.present != actual.present)
            return member.path;
        if (member.present && (member.bytes != actual.bytes || member.fnv64 != actual.fnv64))
            return member.path;
    }
    if (pending.present && !listed.contains(SimulationPendingState::kMember))
        return SimulationPendingState::kMember;
    for (const auto& [path, digest] : region_digests) {
        if (digest.present && listed.count(path) == 0)
            return path;
    }
    for (const char* single : kSingletons) {
        if (stop.stop_requested())
            return "Saved-world validation cancelled.";
        if (listed.count(single) != 0)
            continue;
        const SavedInputFile input(save_dir / single);
        if (!input.missing())
            return single;
    }
    return {};
}

// Maps <save>/chunks/region/r.<x>.<z>.lmr to (save_dir, relative member path).
bool SnapshotMemberForRegionFile(const std::filesystem::path& region_file,
                                 std::filesystem::path& save_dir,
                                 std::string& relative) {
    int rx = 0;
    int rz = 0;
    if (!ParseRegionFileName(region_file.filename(), rx, rz))
        return false;
    const std::filesystem::path region_dir = region_file.parent_path();
    const std::filesystem::path chunks_dir = region_dir.parent_path();
    if (region_dir.filename() != kRegionDirectoryName ||
        chunks_dir.filename() != kChunksDirectoryName)
        return false;
    save_dir = chunks_dir.parent_path();
    relative = RelativeRegionMember(rx, rz);
    return true;
}

// Admit the save before opening a region, even for direct region readers.
bool ReadVerifiedRegionFile(const std::filesystem::path& region_file,
                            std::vector<RegionRecord>& records,
                            std::vector<std::string>* errors,
                            const SnapshotIndex* admitted_index = nullptr,
                            bool* strict_water = nullptr,
                            bool missing_allowed = true) {
    if (strict_water)
        *strict_water = false;
    std::filesystem::path save_dir;
    std::string relative;
    if (!SnapshotMemberForRegionFile(region_file, save_dir, relative))
        return ReadRegionFile(region_file, records, errors, {}, missing_allowed);
    SnapshotIndex loaded;
    if (!admitted_index) {
        WorldSaveService::SaveFormat format;
        if (!WorldSaveService::read_save_format(save_dir, format, errors, {}, &loaded))
            return false;
        admitted_index = &loaded;
    }
    if (!ReadRegionFile(region_file, records, errors, {}, missing_allowed))
        return false;
    if (admitted_index->generation == 0)
        return true;
    if (strict_water)
        *strict_water = true;
    const auto& index = *admitted_index;
    const auto member = std::lower_bound(
        index.members.begin(),
        index.members.end(),
        relative,
        [](const SnapshotMember& value, const std::string& path) { return value.path < path; });
    const bool listed = member != index.members.end() && member->path == relative;
    const auto digest = RegionLod0Fingerprint(region_file, records);
    if ((!listed && digest.present) ||
        (listed &&
         (member->present != digest.present ||
          (digest.present && (member->bytes != digest.bytes || member->fnv64 != digest.fnv64))))) {
        AddError(errors, "inconsistent snapshot: " + relative);
        return false;
    }
    return true;
}

std::string CheckFarPayload(const SaveFormatRegistry& registry,
                            const RegionRecord& record,
                            std::string_view payload) {
    World::FarLodTile tile;
    if (auto error = registry.DecodeFar(payload, tile); !error.empty())
        return error;
    if (record.lod_level != static_cast<u8>(tile.tier) ||
        record.id != World::FarLodStore::tile_record_id(tile.tier, tile.rx, tile.rz) ||
        tile.edited != ((record.flags & kRecordFlagEdited) != 0))
        return "far-LOD record identity mismatch";
    return {};
}

std::string CheckRegionPayloads(const SaveFormatRegistry& registry,
                                const std::vector<RegionRecord>& records) {
    std::string payload;
    std::vector<std::string> errors;
    for (const auto& record : records) {
        if (!DecompressPayload(record, payload, &errors))
            return errors.front();
        if (record.lod_level == 0)
            continue;
        if (auto error = CheckFarPayload(registry, record, payload); !error.empty())
            return error;
    }
    return {};
}

} // namespace

struct detail::CheckpointInputs {
    CheckpointInputs* previous = nullptr;
    std::optional<WorldStreamingState> chunks{std::in_place};
    std::unordered_map<ChunkID, std::string_view> payloads;
    std::string_view plant_bytes, creature_bytes;
    std::shared_ptr<Ecs::EntityRegistrySnapshot> plants;
    std::shared_ptr<SessionRoster> creatures;
};

namespace {
detail::CheckpointInputs* CurrentCheckpoint() {
    auto& pending = PendingChunkAdmissions();
    return pending ? pending->checkpoint : nullptr;
}
} // namespace

WorldSaveService::CheckpointReadScope::CheckpointReadScope(std::string_view plants,
                                                           std::string_view creatures)
    : m_data(std::make_unique<detail::CheckpointInputs>()) {
    m_data->plant_bytes = plants;
    m_data->creature_bytes = creatures;
    if (auto& pending = PendingChunkAdmissions()) {
        m_data->previous = std::exchange(pending->checkpoint, m_data.get());
    }
}

WorldSaveService::CheckpointReadScope::~CheckpointReadScope() {
    if (auto& pending = PendingChunkAdmissions()) {
        pending->checkpoint = m_data->previous;
    }
}

std::size_t WorldSaveService::CheckpointReadScope::add_chunk(ChunkID id,
                                                             bool owned,
                                                             std::string_view payload,
                                                             std::size_t remaining) {
    WorldStreamingSnapshotDecoder decoder;
    WorldStreamingState singleton;
    std::vector<std::string> errors;
    const ChunkAuthorityLoadPolicy policy{
        .strict_water = true, .terrain_edited = owned, .validate_record_authority = true};
    // The decoder checks nesting before either JSON parser sees the bounded record.
    if (!m_data->chunks || payload.size() > SavedInputLimits::kRegionRecordBytes ||
        !decoder.load(payload, singleton, errors, policy) || singleton.size() != 1) {
        throw std::runtime_error("Invalid checkpoint terrain or water");
    }
    auto chunk = singleton.find_chunk(id);
    bool valid_water = false;
    if (!chunk || chunk->has_simulation_authority() != owned ||
        SerializeChunkRecordPayloadJson(*chunk, &valid_water) != payload || !valid_water) {
        throw std::runtime_error("Noncanonical checkpoint chunk");
    }
    const auto size = sizeof(Chunk) + ChunkSnapshotInputByteCount(*chunk);
    if (size > remaining) {
        throw std::runtime_error("Decoded checkpoint byte limit");
    }
    auto& chunks = m_data->chunks;
    if (!chunks || !chunks->insert_chunk(std::move(chunk))) {
        throw std::runtime_error("Duplicate checkpoint chunk");
    }
    m_data->payloads.emplace(id, payload);
    return size;
}

bool WorldSaveService::CheckpointReadScope::save_chunks(const std::filesystem::path& directory,
                                                        std::vector<std::string>* errors) {
    auto& chunks = m_data->chunks;
    const bool saved = chunks && WorldSaveService{}.save_world(*chunks, directory, errors);
    chunks.reset();
    m_data->payloads.clear();
    return saved;
}

std::string SaveFormatRegistry::DecodeRegion(std::string_view bytes,
                                             std::vector<RegionRecord>& records) const {
    struct RegionInput {
        mutable std::string_view remaining;
        bool read_exact(char* destination, std::size_t size, const std::stop_token&) const {
            if (size > remaining.size())
                return false;
            if (size != 0)
                std::memcpy(destination, remaining.data(), size);
            remaining.remove_prefix(size);
            return true;
        }
        bool at_end(const std::stop_token&) const {
            return remaining.empty();
        }
    };
    if (!SavedInputLimits::RegionFileLengthAllowed(bytes.size()))
        return "region exceeds compatibility limit";
    std::vector<RegionRecord> candidate;
    if (auto error =
            ReadRegionData(RegionInput{bytes}, bytes.size(), gate_, candidate, {}, nullptr);
        !error.empty())
        return error;
    if (auto error = CheckRegionPayloads(*this, candidate); !error.empty())
        return error;
    records = std::move(candidate);
    return {};
}

std::string SaveFormatRegistry::EncodeRegion(const std::vector<RegionRecord>& records,
                                             std::string& bytes) const {
    if (auto error = gate_.CheckVersion(gate_.version); !error.empty())
        return error;
    std::vector<std::string> errors;
    if (!AdmitRegionWrite(records, &errors))
        return errors.front();
    if (auto error = CheckRegionPayloads(*this, records); !error.empty())
        return error;
    if (!SerializeRegion(records, gate_, bytes))
        return "region exceeds serializable size limit";
    return {};
}

bool ReadFarEditRegion(const std::filesystem::path& path,
                       const SnapshotIndex* committed,
                       const std::set<ChunkID>& edits,
                       std::vector<std::shared_ptr<const Chunk>>& chunks,
                       std::vector<std::string>& errors) {
    std::vector<RegionRecord> records;
    if (committed ? !ReadVerifiedRegionFile(path, records, &errors, committed, nullptr, false)
                  : !ReadRegionFile(path, records, &errors))
        return false;
    for (const auto& record : records) {
        if (record.lod_level != 0 || !edits.contains(record.id))
            continue;
        auto chunk = DecodeChunkRecord(record, path, &errors, nullptr, true);
        if (!chunk || !chunk->has_terrain_authority() || chunk->sdf_data.empty())
            return false;
        chunk->normalize_for_park();
        chunks.push_back(std::move(chunk));
    }
    return true;
}

bool SavedInputFile::is_within_save_root() const {
    const auto directory = m_path.parent_path();
    if (directory.filename() != kRegionDirectoryName ||
        directory.parent_path().filename() != kChunksDirectoryName)
        return true;
    if (m_path.native().size() > 32767)
        return false;
    std::error_code error;
    const auto save_root = directory.parent_path().parent_path();
    const auto root = Filesystem::WeaklyCanonicalPath(
        save_root.empty() ? std::filesystem::path(".") : save_root, error);
    if (error || root.native().size() > 32767)
        return false;
#if defined(_WIN32)
    // Final names come from this payload's owning handle, including junctions
    // and short-name aliases. The fixed buffer covers the extended-path bound.
    std::array<wchar_t, 32768> buffer{};
    const DWORD resolved_length = ::GetFinalPathNameByHandleW(
        m_handle, buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED);
    if (resolved_length == 0 || resolved_length >= buffer.size())
        return false;
    std::wstring spelling(buffer.data(), resolved_length);
    if (spelling.starts_with(LR"(\\?\UNC\)"))
        spelling = LR"(\\)" + spelling.substr(8);
    else if (spelling.starts_with(LR"(\\?\)"))
        spelling.erase(0, 4);
    const std::filesystem::path resolved(std::move(spelling));
#else
    struct stat actual {};
    if (::fstat(m_descriptor, &actual) != 0 || !S_ISREG(actual.st_mode))
        return false;
    const auto resolved = Filesystem::CanonicalPath(m_path, error);
    if (error || resolved.native().size() > 32767 || !IsSaveDescendant(resolved, root))
        return false;
    // The canonical spelling alone cannot authorize a read. Open its components
    // without links and compare identities to the original payload descriptor.
    const int checked = OpenResolvedSavedInput(resolved);
    if (checked < 0)
        return false;
    struct stat expected {};
    const bool matches = ::fstat(checked, &expected) == 0 && S_ISREG(expected.st_mode) &&
                         actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino;
    ::close(checked);
    if (!matches)
        return false;
#endif
    return IsSaveDescendant(resolved, root);
}

namespace {
std::shared_mutex& SnapshotPublicationMutex() {
    static std::shared_mutex mutex;
    return mutex;
}
std::size_t& SnapshotReadDepth() {
    static thread_local std::size_t depth = 0;
    return depth;
}
std::size_t& SnapshotWriteDepth() {
    static thread_local std::size_t depth = 0;
    return depth;
}
} // namespace

detail::SnapshotReadOwnership::SnapshotReadOwnership() {
    if (SnapshotReadDepth() == 0 && SnapshotWriteDepth() == 0) {
        if (!SnapshotPublicationMutex().try_lock_shared()) {
            const WorldSaveService::WriterWait waiting;
            SnapshotPublicationMutex().lock_shared();
        }
        m_locked = true;
    }
    ++SnapshotReadDepth();
}
detail::SnapshotReadOwnership::~SnapshotReadOwnership() {
    --SnapshotReadDepth();
    if (m_locked)
        SnapshotPublicationMutex().unlock_shared();
}
detail::SnapshotWriteOwnership::SnapshotWriteOwnership()
    : m_lock(SnapshotPublicationMutex(), std::defer_lock) {
    if (SnapshotWriteDepth() == 0 && !m_lock.try_lock()) {
        const WorldSaveService::WriterWait waiting;
        m_lock.lock();
    }
    ++SnapshotWriteDepth();
}
detail::SnapshotWriteOwnership::~SnapshotWriteOwnership() {
    --SnapshotWriteDepth();
}

WorldSaveService::WriterWait::WriterWait() {
    WaitingSaveWriters().fetch_add(1, std::memory_order_release);
}

WorldSaveService::WriterWait::~WriterWait() {
    WaitingSaveWriters().fetch_sub(1, std::memory_order_release);
}

WorldSaveService::LiveSaveOwnership::LiveSaveOwnership()
    : m_live(LiveSaveMutex(), std::defer_lock) {
    if (!m_live.try_lock()) {
        const WorldSaveService::WriterWait waiting;
        m_live.lock();
    }
}

WorldSaveService::DetachedWriterScope::DetachedWriterScope() {
    ++DetachedWriterDepth();
}

WorldSaveService::DetachedWriterScope::~DetachedWriterScope() {
    --DetachedWriterDepth();
}

WorldSaveService::SaveOwnership::SaveOwnership()
    : m_lock(SaveMutex(), std::defer_lock) {
    if (!m_lock.try_lock()) {
        const WorldSaveService::WriterWait waiting;
        m_lock.lock();
    }
    if (DetachedWriterDepth() == 0)
        m_live.emplace();
}

std::filesystem::path
WorldSaveService::region_staging_path(const std::filesystem::path& destination) {
    // Every region member lives at save/chunks/region/<filename>. Stage on the
    // save filesystem outside both strictly scanned directories, like the ledger.
    const auto directory = destination.parent_path();
    if (directory.filename() == kRegionDirectoryName &&
        directory.parent_path().filename() == kChunksDirectoryName)
        // Remove layout components without traversing a region symlink's parents
        // or collapsing symlink/.. components in the caller's save-root prefix.
        return directory.parent_path().parent_path() / destination.filename();
    // Raw container access also supports standalone files outside a world save.
    return destination;
}

bool WorldSaveService::admit_metadata_bytes(const std::string& bytes,
                                            std::vector<std::string>* errors) {
    if (bytes.size() > SavedInputLimits::kMetadataBytes) {
        AddError(errors,
                 "Saved-input admission refused: metadata exceeds 2 MiB compatibility limit.");
        return false;
    }
    if (!SavedInputLimits::JsonDepthAllowed(bytes)) {
        AddError(errors,
                 "Saved-input admission refused: JSON nesting depth exceeds compatibility limit.");
        return false;
    }
    if (!AdmitMetadataText(bytes)) {
        AddError(
            errors,
            "Saved-input admission refused: world name or seed exceeds 4 KiB compatibility limit.");
        return false;
    }
    auto metadata = nlohmann::json::parse(bytes, nullptr, false);
    if (!AdmitMetadata(metadata)) {
        AddError(
            errors,
            "Saved-input admission refused: world name or seed exceeds 4 KiB compatibility limit.");
        return false;
    }
    // Only new writer input can lack the format marker. Installed metadata always
    // passes the read gate before publication, including metadata-only worlds.
    if (metadata.is_object() && !metadata.contains("format_major") &&
        !metadata.contains("format_minor"))
        FormatGate{}.Stamp(metadata);
    if (const auto seed_error = CheckMetadataVersionInput(metadata); !seed_error.empty()) {
        AddError(errors, seed_error);
        return false;
    }
    std::size_t cursor = 0;
    std::string cursor_error;
    if (!ReadWaterCursor(metadata, cursor, cursor_error)) {
        AddError(errors, cursor_error);
        return false;
    }
    std::uint64_t legacy_ambient_tick = 0;
    if (!ReadLegacyAmbientTick(metadata, legacy_ambient_tick, cursor_error)) {
        AddError(errors, cursor_error);
        return false;
    }
    const bool has_clock = metadata.contains("simulationTick") || metadata.contains("calendar");
    const bool has_render_calendar = metadata.contains("renderCalendar");
    if (FormatGate{}.stable() || has_clock || has_render_calendar) {
        // Match save_metadata's normalization before a paired writer can publish
        // its ledger. Even adding an absent simulationTick can cross the byte cap.
        world::WorldClock clock;
        std::string error;
        std::optional<Vec3> anchor;
        std::optional<world::WorldCalendar> calendar;
        if (!Persistence::WorldClockAuthority::ReadMetadata(metadata, clock, error) ||
            !ReadAmbientAnchor(metadata, anchor, error) ||
            !world::WorldClock::read_render_calendar(metadata, calendar, error)) {
            AddError(errors, error);
            return false;
        }
        if (has_clock)
            Persistence::WorldClockAuthority::WriteMetadata(clock, metadata);
        if (calendar)
            metadata["renderCalendar"] = world::WorldClock(0, *calendar).calendar_metadata();
        std::string normalized;
        if (!BoundedJsonDump(
                metadata, SavedInputLimits::kMetadataBytes - 1, normalized, 4, false)) {
            AddError(errors,
                     "Saved-input admission refused: normalized metadata exceeds 2 MiB "
                     "compatibility limit.");
            return false;
        }
    }
    return true;
}

bool WorldSaveService::read_save_format(const std::filesystem::path& save_dir,
                                        SaveFormat& format,
                                        std::vector<std::string>* errors,
                                        const std::stop_token& stop,
                                        SnapshotIndex* admitted_index) {
    const detail::SnapshotReadOwnership ownership;
    SavedJsonFailure json_failure = SavedJsonFailure::None;
    if constexpr (!FormatGate{}.stable())
        format = {};
    nlohmann::json metadata;
    nlohmann::json manifest;
    bool metadata_missing = false;
    bool manifest_missing = false;
    if (!ReadSavedJson(save_dir / "world_info.json",
                       SavedInputLimits::kMetadataBytes,
                       metadata,
                       metadata_missing,
                       true,
                       &json_failure,
                       stop) ||
        (!metadata_missing && !AdmitMetadata(metadata))) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                 : json_failure == SavedJsonFailure::Limit
                     ? "Saved-input admission refused: world metadata compatibility limit."
                     : "corrupt or unreadable world metadata");
        return false;
    }
    std::int64_t marker = 0;
    if (!metadata_missing) {
        const auto error = CheckMetadataValue(metadata, &marker);
        if (!error.empty()) {
            AddError(errors, error);
            return false;
        }
    }
    std::string manifest_bytes;
    if (!ReadSavedJson(world_manifest_path(save_dir),
                       SavedInputLimits::kManifestBytes,
                       manifest,
                       manifest_missing,
                       false,
                       &json_failure,
                       stop,
                       FormatGate{}.stable() ? &manifest_bytes : nullptr)) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                 : json_failure == SavedJsonFailure::Limit
                     ? "Saved-input admission refused: world manifest compatibility limit."
                     : "corrupt or unreadable world manifest");
        return false;
    }
    if (!manifest_missing) {
        const auto error = CheckManifestValue(manifest, manifest_bytes);
        if (!error.empty()) {
            AddError(errors, error);
            return false;
        }
    }
    if (manifest_missing) {
        try {
            if (metadata_missing)
                ReadWorldPersistenceInventory(save_dir, stop, false);
            else
                RefuseObsoleteWorldArtifacts(save_dir);
        } catch (const std::exception& error) {
            AddError(errors, error.what());
            return false;
        }
    }
    SnapshotIndex index;
    if (!read_snapshot_index(save_dir, index, errors, stop))
        return false;
    const bool indexed = index.generation != 0;
    const bool requires_index =
        marker != 0 || (!manifest_missing && manifest.at("schema") == kIndexedWorldManifestSchema);
    if (!indexed && requires_index) {
        if constexpr (!FormatGate{}.stable())
            format = {indexed, requires_index};
        AddError(errors, "inconsistent snapshot: index missing");
        return false;
    }
    format = {indexed, requires_index};
    if (admitted_index)
        *admitted_index = std::move(index);
    return true;
}

bool WorldSaveService::initialize_plant_member(SaveTransaction& transaction,
                                               const std::filesystem::path& save_dir,
                                               std::vector<std::string>* errors,
                                               CreatedWorldArtifacts* artifacts) {
    // A newly created world may have no gameplay projection yet. Never
    // synthesize a replacement for a missing committed or staged member.
    if (!transaction.was_indexed() && !transaction.member_is_protected(kPlantPath) &&
        SavedInputFile(plant_entities_path(save_dir)).missing()) {
        world::ActiveRegionLedger ledger;
        if (!load_active_regions(ledger, save_dir, errors))
            return false;
        Ecs::EntityRegistrySnapshot empty;
        empty.next_id = ledger.next_persistent_id();
        std::string payload;
        if (!prepare_plant_entities(empty, payload, errors) ||
            !transaction.protect({kPlantPath}, errors) ||
            !WriteFileDurably(plant_entities_path(save_dir),
                              payload,
                              save_dir / "plant-entities.json",
                              errors,
                              nullptr,
                              artifacts))
            return false;
    }
    return true;
}

bool WorldSaveService::finalize_indexed_envelope(const std::filesystem::path& save_dir,
                                                 std::vector<std::string>* errors,
                                                 CreatedWorldArtifacts* artifacts) {
    const SaveOwnership ownership;
    auto* transaction = SaveTransaction::active_for(save_dir);
    if (!transaction) {
        AddError(errors, "indexed envelope requires an open save transaction");
        return false;
    }
    nlohmann::json metadata;
    bool missing = false;
    if (!ReadSavedJson(save_dir / "world_info.json",
                       SavedInputLimits::kMetadataBytes,
                       metadata,
                       missing,
                       true) ||
        (!missing && !AdmitMetadata(metadata))) {
        AddError(errors, "corrupt or unreadable world metadata");
        return false;
    }
    if (!missing) {
        const auto error = CheckMetadataValue(metadata);
        if (!error.empty()) {
            AddError(errors, error);
            return false;
        }
        const auto metadata_version = metadata.contains("weatherSchedule")
                                          ? kScheduledWeatherMetadataVersion
                                          : kIndexedMetadataVersion;
        if (metadata.at("container_version") != metadata_version ||
            !metadata.contains("snapshotFormat")) {
            metadata["container_version"] = metadata_version;
            metadata["snapshotFormat"] = 1;
            std::string bytes;
            if (!BoundedJsonDump(metadata, SavedInputLimits::kMetadataBytes - 1, bytes, 4, false) ||
                !transaction->protect({"world_info.json"}, errors) ||
                !write_file_durably(save_dir / "world_info.json", bytes + "\n", errors, artifacts))
                return false;
        }
    }
    std::string bytes;
    if (!EncodeWorldManifest(true, bytes))
        return false;
    const auto destination = world_manifest_path(save_dir);
    if (artifacts) {
        for (const auto& directory : {save_dir / "chunks", destination.parent_path()})
            if (!PublicationFilesystem::exists(directory))
                artifacts->create_directory(directory);
    }
    if (!initialize_plant_member(*transaction, save_dir, errors, artifacts))
        return false;
    if (artifacts) {
        // Initial creation reserves each destination once. A payload writer may already have
        // published this identical manifest, in which case no second replacement is needed.
        std::string existing;
        {
            const SavedInputFile input(destination);
            if (!input.missing() && input.read(existing, SavedInputLimits::kManifestBytes) &&
                existing == bytes)
                return true;
        }
        return transaction->protect({"chunks/region/world-manifest.json"}, errors) &&
               write_file_durably(destination, bytes, errors, artifacts);
    }
    PublicationFilesystem::create_directories(destination.parent_path());
    return PublishTransactionManifest(save_dir, bytes, errors);
}

namespace {
bool SaveInitialComponents(const std::filesystem::path& save_dir,
                           const std::string& bytes,
                           std::vector<std::string>* errors,
                           CreatedWorldArtifacts* artifacts) {
    if (bytes.empty())
        return true;
    if (auto* transaction = SaveTransaction::active_for(save_dir);
        transaction && !transaction->protect({kComponentStatePath}, errors))
        return false;
    if (!artifacts)
        return WorldSaveService::write_member_bytes(save_dir, kComponentStatePath, bytes, errors);
    const auto destination = save_dir / kComponentStatePath;
    for (const auto& directory : {save_dir / "chunks", destination.parent_path()})
        if (!PublicationFilesystem::exists(directory))
            artifacts->create_directory(directory);
    return WorldSaveService::write_file_durably(destination, bytes, errors, artifacts);
}
} // namespace

bool WorldSaveService::save_metadata(const std::string& bytes,
                                     const std::filesystem::path& save_dir,
                                     std::vector<std::string>* errors,
                                     CreatedWorldArtifacts* artifacts,
                                     const std::string& initial_components) {
    const SaveGuard guard;
    if (!admit_metadata_bytes(bytes, errors) || !validate_save(save_dir, errors))
        return false;
    world::WorldClock clock;
    std::string clock_error;
    auto metadata = nlohmann::json::parse(bytes, nullptr, false);
    // Legacy metadata is opaque input to this helper. Clock or marker input
    // opts into calendar validation; the existing destination is still validated.
    const bool has_clock = metadata.contains("simulationTick") || metadata.contains("calendar");
    std::optional<Vec3> ambient_anchor;
    const bool has_render_calendar = metadata.contains("renderCalendar");
    if ((has_clock || has_render_calendar) &&
        (!Persistence::WorldClockAuthority::ReadMetadata(metadata, clock, clock_error) ||
         !ReadAmbientAnchor(metadata, ambient_anchor, clock_error))) {
        AddError(errors, clock_error);
        return false;
    }
    TransactionScope scope(save_dir,
                           {"world_info.json"},
                           errors,
                           metadata.contains("snapshotFormat") ||
                               (metadata.contains("container_version") &&
                                metadata.at("container_version") == kIndexedMetadataVersion),
                           artifacts);
    if (!scope.ok())
        return false;
    if (!validate_save(save_dir, errors))
        return false;
    world::WorldClock previous_clock;
    bool requires_active_regions = false;
    if (!read_clock_metadata(save_dir, previous_clock, requires_active_regions, errors))
        return false;
    if (requires_active_regions && !has_clock) {
        AddError(errors, "Incompatible configuration: this world requires sim.active_regions.");
        return false;
    }
    // Explicit writes normalize supported calendar encodings; reads never rewrite.
    if (has_clock)
        Persistence::WorldClockAuthority::WriteMetadata(clock, metadata);
    if (has_render_calendar) {
        std::optional<world::WorldCalendar> calendar;
        if (!world::WorldClock::read_render_calendar(metadata, calendar, clock_error)) {
            AddError(errors, clock_error);
            return false;
        }
        if (!calendar.has_value()) {
            AddError(errors, "Corrupt world metadata: missing renderCalendar.");
            return false;
        }
        metadata["renderCalendar"] = world::WorldClock(0, *calendar).calendar_metadata();
    }
    if (scope.engaged()) {
        metadata["container_version"] = metadata.contains("weatherSchedule")
                                            ? kScheduledWeatherMetadataVersion
                                            : kIndexedMetadataVersion;
        metadata["snapshotFormat"] = 1;
    }
    FormatGate{}.Stamp(metadata);
    const std::string output_bytes =
        (FormatGate{}.stable() || scope.engaged() || has_clock || has_render_calendar)
            ? detail::dump_json_guarded(metadata, 4) + "\n"
            : bytes;
    if (!admit_metadata_bytes(output_bytes, errors))
        return false;
    if (!SaveInitialComponents(save_dir, initial_components, errors, artifacts))
        return false;
    const auto destination = save_dir / "world_info.json";
    if (artifacts)
        artifacts->reserve_file(destination);
    else if (scope.engaged())
        ReclaimAbandonedStaging(destination, true);
    else
        ReclaimAbandonedStaging(destination);
    if (!artifacts && FileBytesEqual(destination, output_bytes))
        return SaveTransaction::check_publication_target(destination, errors) &&
               scope.commit(errors);
    std::filesystem::path temp;
    if (!WriteDurableRegionTemp(destination, output_bytes, temp, errors, artifacts))
        return false;
    if (InterruptBeforeRegionReplaceForTesting().exchange(false)) {
        RemoveTemporaryFile(temp, artifacts);
        AddError(errors, "interrupted before metadata replacement");
        return false;
    }
    if (!ReplaceMember(temp, destination, errors, artifacts)) {
        RemoveTemporaryFile(temp, artifacts);
        return false;
    }
    return scope.commit(errors);
}

namespace {
// Every object must lie in a region the ledger records and must not be spawned after the clock.
bool GroundObjectsMatchLedger(const world::GroundObjectStore& store,
                              const world::ActiveRegionLedger& ledger,
                              std::uint64_t tick,
                              std::vector<std::string>* errors) {
    for (const auto& entry : store.objects()) {
        const world::GroundObject& object = entry.second;
        if (ledger.records().count(world::GroundObjectStore::region_of(object)) == 0) {
            AddError(errors, "corrupt ground objects: orphaned object");
            return false;
        }
        if (object.spawn_tick > tick) {
            AddError(errors, "corrupt ground objects: spawn tick is ahead of the clock");
            return false;
        }
    }
    return true;
}
} // namespace

bool WorldSaveService::save_metadata_active_regions_and_ground_objects(
    const std::string& bytes,
    const world::ActiveRegionLedger& ledger,
    const world::GroundObjectStore& store,
    const world::GroundNotifications& notifications,
    const std::filesystem::path& save_dir,
    std::vector<std::string>* errors,
    CreatedWorldArtifacts* artifacts,
    const std::string& initial_components) {
    const SaveGuard guard;
    // Refuse what the next load would reject: orphaned objects or spawns ahead of the saved clock.
    if (!admit_metadata_bytes(bytes, errors))
        return false;
    {
        world::WorldClock clock;
        std::string clock_error;
        if (!Persistence::WorldClockAuthority::ReadMetadata(
                nlohmann::json::parse(bytes, nullptr, false), clock, clock_error)) {
            AddError(errors, clock_error);
            return false;
        }
        if (ledger.header_tick() != clock.tick()) {
            AddError(errors, world::ActiveRegionLedger::kCorruptMessage);
            return false;
        }
        if (!GroundObjectsMatchLedger(store, ledger, clock.tick(), errors))
            return false;
    }
    TransactionScope scope(save_dir,
                           {world::GroundObjectStore::kRelativePath,
                            "world_info.json",
                            "chunks/region/active-regions.arl"},
                           errors,
                           true,
                           artifacts);
    if (!scope.ok())
        return false;
    // A standalone ground save may issue persistent IDs without changing any
    // plants. Keep the committed roster and advance its shared cursor atomically.
    // A full save stages its own roster, and a new world initializes it at commit.
    if (scope.owns_indexed_baseline()) {
        Ecs::EntityRegistrySnapshot plants;
        if (!load_plant_entities(plants, save_dir, errors))
            return false;
        if (plants.next_id < ledger.next_persistent_id()) {
            plants.next_id = ledger.next_persistent_id();
            if (!save_plant_entities(plants, save_dir, errors))
                return false;
        }
    }
    if (!save_ground_objects(store, save_dir, errors, notifications))
        return false;
    auto saved_ledger = ledger;
    return save_metadata_and_active_regions(bytes, saved_ledger, save_dir, errors, artifacts) &&
           SaveInitialComponents(save_dir, initial_components, errors, artifacts) &&
           scope.commit(errors);
}

bool WorldSaveService::save_metadata_and_active_regions(const std::string& bytes,
                                                        world::ActiveRegionLedger& ledger,
                                                        const std::filesystem::path& save_dir,
                                                        std::vector<std::string>* errors,
                                                        CreatedWorldArtifacts* artifacts) {
    const SaveGuard guard;
    if (!admit_metadata_bytes(bytes, errors))
        return false;
    const auto metadata = nlohmann::json::parse(bytes, nullptr, false);
    world::WorldClock clock;
    std::optional<Vec3> ambient_anchor;
    std::string error;
    if (!Persistence::WorldClockAuthority::ReadMetadata(metadata, clock, error) ||
        !ReadAmbientAnchor(metadata, ambient_anchor, error)) {
        AddError(errors, error);
        return false;
    }
    if (!metadata.contains("simulationTick") && !metadata.contains("calendar")) {
        AddError(errors, "Corrupt world metadata: active regions require clock metadata.");
        return false;
    }
    // Empty ledgers have no record stamps for decode to compare with the clock.
    if (ledger.header_tick() != clock.tick()) {
        AddError(errors, world::ActiveRegionLedger::kCorruptMessage);
        return false;
    }
    auto saved = ledger;
    saved.mark_saved(clock);
    std::string encoded;
    if (!EncodeActiveRegionsForSave(saved, encoded, errors))
        return false;
    world::ActiveRegionLedger checked;
    if (!world::ActiveRegionLedger::decode(encoded, checked, error) ||
        ledger.header_tick() > clock.tick()) {
        AddError(errors, world::ActiveRegionLedger::kCorruptMessage);
        return false;
    }
    TransactionScope scope(save_dir,
                           {"world_info.json",
                            "chunks/region/active-regions.arl",
                            world::GroundObjectStore::kRelativePath},
                           errors,
                           HasPendingMember(save_dir) || metadata.contains("snapshotFormat") ||
                               (metadata.contains("container_version") &&
                                metadata.at("container_version") == kIndexedMetadataVersion),
                           artifacts);
    if (!scope.ok())
        return false;
    world::WorldClock previous_clock;
    bool requires_active_regions = false;
    if (!read_clock_metadata(save_dir, previous_clock, requires_active_regions, errors))
        return false;
    // Each writer validates the installed pair. On rewind, replace the ledger
    // first so it cannot be newer than the clock, even if metadata writing fails.
    const bool written = clock.tick() < previous_clock.tick()
                             ? (save_active_regions(ledger, clock, save_dir, errors, artifacts) &&
                                save_metadata(bytes, save_dir, errors, artifacts))
                             : (save_metadata(bytes, save_dir, errors, artifacts) &&
                                save_active_regions(ledger, clock, save_dir, errors, artifacts));
    const bool joined = scope.engaged() && !scope.owns_transaction();
    if (!written || !scope.commit(errors))
        return false;
    if (!joined)
        ledger = std::move(saved);
    return true;
}

bool ReadWeatherSchedule(const std::filesystem::path& save_dir,
                         std::shared_ptr<const Systems::WeatherSchedule>& schedule,
                         std::uint64_t& tick,
                         std::vector<std::string>* errors,
                         const std::stop_token& stop,
                         Vec3* anchor) {
    nlohmann::json metadata;
    bool missing = false;
    SavedJsonFailure failure = SavedJsonFailure::None;
    if (!ReadSavedJson(save_dir / "world_info.json",
                       SavedInputLimits::kMetadataBytes,
                       metadata,
                       missing,
                       true,
                       &failure,
                       stop) ||
        (!missing && !AdmitMetadata(metadata))) {
        AddError(errors,
                 failure == SavedJsonFailure::Cancelled   ? "Saved-world validation cancelled."
                 : failure == SavedJsonFailure::Malformed ? "Corrupt world metadata: invalid JSON."
                 : failure == SavedJsonFailure::Unreadable
                     ? "Corrupt world metadata: unreadable or non-regular input."
                     : "Saved-input admission refused: unreadable or oversized world metadata.");
        return false;
    }
    if (!missing) {
        const auto error = CheckMetadataValue(metadata);
        if (!error.empty()) {
            AddError(errors,
                     error != WorldSaveService::kObsoleteTerrainMessage &&
                             error != kPreStableSaveMessage &&
                             !error.starts_with("Saved-input admission refused:") &&
                             (metadata.contains("weatherSchedule") ||
                              metadata.contains("weatherScheduleTick") ||
                              metadata.contains("weatherScheduleAnchor"))
                         ? "Corrupt weather schedule metadata: " + error
                         : error);
            return false;
        }
    }
    std::shared_ptr<const Systems::WeatherSchedule> decoded;
    std::uint64_t decoded_tick = 0;
    Vec3 decoded_anchor(0.0f);
    if (!missing && metadata.contains("weatherSchedule")) {
        Systems::WeatherSchedule value;
        if (!Systems::WeatherSchedule::Decode(
                metadata.at("weatherSchedule").get_ref<const std::string&>(), value))
            return false;
        decoded = std::make_shared<const Systems::WeatherSchedule>(std::move(value));
        decoded_tick = metadata.at("weatherScheduleTick").get<std::uint64_t>();
        const auto& coordinates = metadata.at("weatherScheduleAnchor");
        decoded_anchor = Vec3(coordinates.at(0).get<float>(),
                              coordinates.at(1).get<float>(),
                              coordinates.at(2).get<float>());
    }
    schedule = std::move(decoded);
    tick = decoded_tick;
    if (anchor)
        *anchor = decoded_anchor;
    return true;
}

bool WorldSaveService::read_clock_metadata(const std::filesystem::path& save_dir,
                                           world::WorldClock& clock,
                                           bool& requires_active_regions,
                                           std::vector<std::string>* errors,
                                           std::optional<Vec3>* ambient_anchor,
                                           std::optional<world::WorldCalendar>* render_calendar,
                                           std::size_t* water_sim_cursor,
                                           const std::stop_token& stop,
                                           std::uint64_t* legacy_ambient_tick) {
    LUMIN_PROFILE_ZONE_N("File clock metadata load");
    clock = world::WorldClock{0, world::WorldCalendar::Legacy()};
    if (water_sim_cursor)
        *water_sim_cursor = 0;
    if (legacy_ambient_tick)
        *legacy_ambient_tick = 0;
    if (render_calendar)
        render_calendar->reset();
    requires_active_regions = false;
    if (ambient_anchor)
        ambient_anchor->reset();
    try {
        // The installed ledger is simulation authority even without clock
        // metadata, including empty and anchor-only ledgers of either version.
        // Root-level .tmp.* siblings are uncommitted staging, never authority.
        requires_active_regions = PublicationFilesystem::exists(active_regions_path(save_dir));
        const auto path = save_dir / "world_info.json";
        nlohmann::json metadata;
        bool missing = false;
        SavedJsonFailure json_failure = SavedJsonFailure::None;
        if (!ReadSavedJson(path,
                           SavedInputLimits::kMetadataBytes,
                           metadata,
                           missing,
                           true,
                           &json_failure,
                           stop) ||
            (!missing && !AdmitMetadata(metadata))) {
            AddError(
                errors,
                json_failure == SavedJsonFailure::Cancelled ? "Saved-world validation cancelled."
                : json_failure == SavedJsonFailure::Malformed ||
                        json_failure == SavedJsonFailure::Unreadable
                    ? (json_failure == SavedJsonFailure::Malformed
                           ? "Corrupt world metadata: invalid JSON."
                           : "Corrupt world metadata: unreadable or non-regular input.")
                    : "Saved-input admission refused: unreadable or oversized world metadata.");
            return false;
        }
        if (missing)
            return true;
        if (const auto seed_error = CheckMetadataVersionInput(metadata); !seed_error.empty()) {
            AddError(errors, seed_error);
            return false;
        }
        std::string error;
        std::optional<Vec3> anchor;
        if (!Persistence::WorldClockAuthority::ReadMetadata(metadata, clock, error) ||
            !ReadAmbientAnchor(metadata, anchor, error)) {
            AddError(errors, error);
            return false;
        }
        std::optional<world::WorldCalendar> rendering;
        if (!world::WorldClock::read_render_calendar(metadata, rendering, error)) {
            AddError(errors, error);
            return false;
        }
        if (rendering && requires_active_regions) {
            AddError(errors,
                     "Corrupt world metadata: renderCalendar conflicts with active regions.");
            return false;
        }
        std::size_t cursor = 0;
        if (!ReadWaterCursor(metadata, cursor, error)) {
            AddError(errors, error);
            return false;
        }
        std::uint64_t ambient_tick = 0;
        if (!ReadLegacyAmbientTick(metadata, ambient_tick, error)) {
            AddError(errors, error);
            return false;
        }
        if (water_sim_cursor)
            *water_sim_cursor = cursor;
        if (legacy_ambient_tick)
            *legacy_ambient_tick = ambient_tick;
        if (render_calendar)
            *render_calendar = rendering;
        requires_active_regions = requires_active_regions || metadata.contains("simulationTick") ||
                                  metadata.contains("calendar");
        if (ambient_anchor)
            *ambient_anchor = anchor;
        return true;
    } catch (const std::exception& e) {
        AddError(errors, std::string("Corrupt world metadata: ") + e.what());
        return false;
    }
}

std::filesystem::path WorldSaveService::world_state_path(const std::filesystem::path& save_dir) {
    return save_dir / kChunksDirectoryName / kWorldStateFileName;
}

std::filesystem::path WorldSaveService::region_directory(const std::filesystem::path& save_dir) {
    return save_dir / kChunksDirectoryName / kRegionDirectoryName;
}

std::filesystem::path
WorldSaveService::region_file_path(const std::filesystem::path& save_dir, int rx, int rz) {
    return region_directory(save_dir) /
           ("r." + std::to_string(rx) + "." + std::to_string(rz) + kRegionFileExtension);
}

std::filesystem::path WorldSaveService::world_manifest_path(const std::filesystem::path& save_dir) {
    return region_directory(save_dir) / kWorldManifestFileName;
}

std::filesystem::path WorldSaveService::plant_entities_path(const std::filesystem::path& save_dir) {
    return region_directory(save_dir) / "plant-entities.json";
}

std::filesystem::path
WorldSaveService::plant_identities_path(const std::filesystem::path& save_dir) {
    return region_directory(save_dir) / "plant-identities.json";
}

bool WorldSaveService::prepare_plant_entities(const Ecs::EntityRegistrySnapshot& snapshot,
                                              std::string& bytes,
                                              std::vector<std::string>* errors) {
    std::string error;
    if (EncodeSessionPlants(snapshot, bytes, error))
        return true;
    AddError(errors, error);
    return false;
}

bool WorldSaveService::save_plant_entities(const Luminumbra::Ecs::EntityRegistrySnapshot& snapshot,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors) {
    const SaveGuard guard;
    PreparedPlantWrite prepared;
    return prepared.prepare(snapshot, errors) && prepared.publish(save_dir, errors);
}

bool WorldSaveService::PreparedPlantWrite::prepare(const Ecs::EntityRegistrySnapshot& snapshot,
                                                   std::vector<std::string>* errors) {
    m_prepared = false;
    m_prepared = prepare_plant_entities(snapshot, m_bytes, errors);
    return m_prepared;
}

bool WorldSaveService::PreparedPlantWrite::publish(const std::filesystem::path& save_dir,
                                                   std::vector<std::string>* errors) const {
    const SaveGuard guard;
    LUMIN_PROFILE_ZONE_N("File plant entities save");
    if (!m_prepared) {
        AddError(errors, "plant write has not been prepared");
        return false;
    }
    if (!validate_save(save_dir, errors))
        return false;
    const auto path = plant_entities_path(save_dir);
    const detail::RegionFileWriteGuard transaction(path);
    const auto staging = save_dir / path.filename();
    // A fresh standalone transaction has no previous staging in its inventory.
    // Reclaim the old standalone prefix before opening it. An enclosing journal
    // may remove only its own staging.
    if (!journal_pending(save_dir) || SaveTransaction::active_for(save_dir))
        ReclaimAbandonedStaging(staging, true);
    // Even an unchanged member needs a transaction entry for the file-version
    // check. A retry after a clean save must retain the original member generation.
    TransactionScope scope(save_dir, {kPlantPath}, errors, true);
    if (!scope.ok())
        return false;
    if (!SavedInputFile(plant_identities_path(save_dir)).missing()) {
        AddError(errors, "Corrupt plant authority: unsupported plant identity sidecar.");
        return false;
    }
    if (FileBytesEqual(path, m_bytes))
        return SaveTransaction::check_publication_target(path, errors) && scope.commit(errors);
    return WriteFileDurably(path, m_bytes, staging, errors) && scope.commit(errors);
}

namespace {
// Only the pure decode travels between readers. Each still opens and bounds the member,
// and validates its index, identities and ownership against the current siblings.
using PlantSnapshot = Ecs::EntityRegistrySnapshot;

std::shared_ptr<PlantSnapshot> ReadPlants(const std::string& bytes, std::string& error) {
    auto* checkpoint = CurrentCheckpoint();
    const bool matches = checkpoint && checkpoint->plant_bytes == bytes;
    if (matches && checkpoint->plants) {
        return checkpoint->plants;
    }
    auto plants = std::make_shared<PlantSnapshot>();
    ++SaveWork().plant_decodes;
    if (!DecodeSessionPlants(bytes, *plants, error)) {
        return {};
    }
    if (matches) {
        checkpoint->plants = plants;
    }
    return plants;
}

std::shared_ptr<SessionRoster> ReadCreatures(const std::string& bytes, std::string& error) {
    auto* checkpoint = CurrentCheckpoint();
    const bool matches = checkpoint && checkpoint->creature_bytes == bytes;
    // A nested retaining read must never move from another caller's active validation.
    if (matches && checkpoint->creatures.use_count() == 1) {
        return checkpoint->creatures;
    }
    auto creatures = std::make_shared<SessionRoster>();
    ++SaveWork().creature_decodes;
    if (!creatures->Load(bytes, error)) {
        return {};
    }
    if (matches) {
        checkpoint->creatures = creatures;
    }
    return creatures;
}

bool ReadPlantMember(std::shared_ptr<PlantSnapshot>& out,
                     const std::filesystem::path& save_dir,
                     std::vector<std::string>* errors,
                     const std::stop_token& stop,
                     bool committed) {
    const auto refuse = [errors, &stop](const std::string& reason) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                                       : "Corrupt plant authority: " + reason);
        return false;
    };
    if (stop.stop_requested())
        return refuse({});
    // A committed roster belongs to the admitted world. Preserve control-file
    // refusals even if its plant member is also missing or corrupt. Staged bytes
    // are checked against the new generation by validate_plant_commit instead.
    SnapshotIndex index;
    WorldSaveService::SaveFormat format;
    if (committed && !WorldSaveService::read_save_format(save_dir, format, errors, stop, &index))
        return false;
    const SavedInputFile input(WorldSaveService::plant_entities_path(save_dir));
    if (!SavedInputFile(WorldSaveService::plant_identities_path(save_dir)).missing())
        return refuse("unsupported plant identity sidecar.");
    if (input.missing()) {
        if (!committed || format.indexed ||
            !SavedInputFile(save_dir / "world_info.json").missing() ||
            !SavedInputFile(WorldSaveService::world_manifest_path(save_dir)).missing() ||
            !SavedInputFile(WorldSaveService::active_regions_path(save_dir)).missing() ||
            !SavedInputFile(save_dir / "aether_state.efs").missing())
            return refuse("unsupported save format, missing luminumbra.plants.v2.");
        out = std::make_shared<PlantSnapshot>();
        return true;
    }
    std::string bytes, error;
    if (!input.read(bytes, SavedInputLimits::kPlantFileBytes, stop))
        return refuse("unreadable or oversized plant payload.");
    auto candidate = ReadPlants(bytes, error);
    if (!candidate) {
        AddError(errors, error);
        return false;
    }
    if (committed) {
        bool matched = false;
        for (const auto& member : index.members) {
            if (member.path == WorldSaveService::kRetiredPlantPath)
                return refuse("unsupported indexed plant identity sidecar.");
            if (member.path == WorldSaveService::kPlantPath)
                matched = member.present && member.bytes == bytes.size() &&
                          member.fnv64 == fnv1a64_bytes(bytes.data(), bytes.size());
        }
        if (!matched)
            return refuse("missing or inconsistent indexed plant member.");
    }
    if (stop.stop_requested())
        return refuse({});
    out = std::move(candidate);
    return true;
}
} // namespace

bool WorldSaveService::load_plant_entities(Luminumbra::Ecs::EntityRegistrySnapshot& out,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors,
                                           const std::stop_token& stop) {
    const detail::SnapshotReadOwnership ownership;
    LUMIN_PROFILE_ZONE_N("File plant entities load");
    std::shared_ptr<PlantSnapshot> plants;
    if (!ReadPlantMember(plants, save_dir, errors, stop, true)) {
        return false;
    }
    // Only the adopting caller needs a mutable copy. Validation borrows the original.
    if (plants.use_count() == 1) {
        out = std::move(*plants);
    } else {
        out = *plants;
    }
    return true;
}

bool WorldSaveService::read_plant_cursor(const std::filesystem::path& save_dir,
                                         std::uint64_t& next_id,
                                         std::vector<std::string>* errors) {
    Ecs::EntityRegistrySnapshot plants;
    if (!load_plant_entities(plants, save_dir, errors))
        return false;
    next_id = plants.next_id;
    return true;
}

std::filesystem::path WorldSaveService::ground_objects_path(const std::filesystem::path& save_dir) {
    return region_directory(save_dir) / "ground-objects.json";
}

bool WorldSaveService::save_ground_objects(const world::GroundObjectStore& store,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors,
                                           const world::GroundNotifications& notifications) {
    const SaveGuard guard;
    std::string bytes;
    try {
        std::size_t rejected_payloads = 0;
        bytes = store.serialize(notifications, &rejected_payloads);
        if (rejected_payloads != 0) {
            // Dropping an accepted event would lose it on reload, so the save is refused.
            AddError(errors,
                     "Ground objects save refused: " + std::to_string(rejected_payloads) +
                         " pending notification(s) have non-UTF-8 payloads");
            return false;
        }
        if (!bytes.empty()) {
            world::GroundObjectStore parsed;
            std::string error;
            if (!world::GroundObjectStore::parse(
                    bytes, std::numeric_limits<std::uint64_t>::max(), parsed, error)) {
                AddError(errors, "Ground objects save failed: " + error);
                return false;
            }
        }
    } catch (const std::exception& error) {
        AddError(errors,
                 std::string("Ground objects save failed: serialization exception: ") +
                     error.what());
        return false;
    } catch (...) {
        AddError(errors, "Ground objects save failed: serialization exception");
        return false;
    }
    TransactionScope scope(save_dir, {world::GroundObjectStore::kRelativePath}, errors, true);
    if (!scope.ok() || !validate_save(save_dir, errors))
        return false;
    if (bytes.empty()) {
        bool missing = false;
        {
            const SavedInputFile input(ground_objects_path(save_dir));
            missing = input.missing();
        }
        return (missing ||
                remove_member(save_dir, world::GroundObjectStore::kRelativePath, errors)) &&
               scope.commit(errors);
    }
    return write_member_bytes(save_dir, world::GroundObjectStore::kRelativePath, bytes, errors) &&
           scope.commit(errors);
}

bool WorldSaveService::load_ground_objects(world::GroundObjectStore& out,
                                           const std::filesystem::path& save_dir,
                                           std::uint64_t next_id,
                                           std::vector<std::string>* errors,
                                           const std::stop_token& stop,
                                           world::GroundNotifications* notifications) {
    const detail::SnapshotReadOwnership ownership;
    const std::filesystem::path path = ground_objects_path(save_dir);
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    bool present = false;
    std::string bytes;
    {
        const SavedInputFile input(path);
        present = !input.missing();
        if (present && !input.read(bytes, world::GroundObjectStore::kMaxFileBytes, stop)) {
            AddError(errors,
                     stop.stop_requested()
                         ? "Saved-world validation cancelled."
                         : "Corrupt ground objects: unreadable or oversized file.");
            return false;
        }
    }
    if (!SaveTransaction::active_for(save_dir)) {
        if (snapshot_index_exists(save_dir)) {
            SnapshotIndex index;
            if (!read_snapshot_index(save_dir, index, errors, stop))
                return false;
            const auto member = std::find_if(
                index.members.begin(), index.members.end(), [](const SnapshotMember& value) {
                    return value.path == "chunks/region/ground-objects.json";
                });
            const auto fingerprint = fnv1a64_bytes(bytes.data(), bytes.size());
            if ((member == index.members.end() && present) ||
                (member != index.members.end() &&
                 (member->present != present ||
                  (present && (member->bytes != bytes.size() || member->fnv64 != fingerprint))))) {
                AddError(errors, "inconsistent snapshot: chunks/region/ground-objects.json");
                return false;
            }
        } else if (present) {
            AddError(errors, "inconsistent snapshot: ground authority without index");
            return false;
        }
    }
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    if (!present) {
        out.clear();
        if (notifications)
            *notifications = {};
        return true; // A verified absent member is a clean miss.
    }
    world::GroundObjectStore parsed;
    world::GroundNotifications pending;
    std::string error;
    if (!world::GroundObjectStore::parse(bytes, next_id, parsed, error, &pending)) {
        AddError(errors, "Ground objects load failed: " + error);
        return false;
    }
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    out = std::move(parsed);
    if (notifications)
        *notifications = std::move(pending);
    return true;
}

bool WorldSaveService::validate_ground_objects(const std::filesystem::path& save_dir,
                                               const world::ActiveRegionLedger& ledger,
                                               std::vector<std::string>* errors,
                                               const std::stop_token& stop) {
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    bool has_objects = false;
    {
        const SavedInputFile input(ground_objects_path(save_dir));
        has_objects = !input.missing();
    }
    if (!has_objects)
        return true;
    bool has_ledger = false;
    {
        const SavedInputFile input(active_regions_path(save_dir));
        has_ledger = !input.missing();
    }
    if (!has_ledger) {
        // A ledger-less save has no records, so every ground object is orphaned.
        AddError(errors, "corrupt ground objects: orphaned object");
        return false;
    }
    world::GroundObjectStore store;
    if (!load_ground_objects(store, save_dir, ledger.next_persistent_id(), errors, stop))
        return false;
    world::WorldClock clock;
    bool required = false;
    if (!read_clock_metadata(save_dir, clock, required, errors, nullptr, nullptr, nullptr, stop))
        return false;
    return GroundObjectsMatchLedger(store, ledger, clock.tick(), errors);
}

std::filesystem::path WorldSaveService::field_pages_path(const std::filesystem::path& save_dir) {
    return save_dir / world::FieldPageState::kRelativePath;
}

bool WorldSaveService::PreparedFieldWrite::prepare(const world::FieldPageState& state,
                                                   std::vector<std::string>* errors) {
    m_prepared = false;
    m_bytes.clear();
    try {
        std::string bytes = state.serialize();
        world::FieldPageState parsed;
        std::string error;
        if (!bytes.empty() && !world::FieldPageState::parse(bytes, parsed, error)) {
            AddError(errors, "Field pages save failed: " + error);
            return false;
        }
        m_bytes = std::move(bytes);
        m_prepared = true;
        return true;
    } catch (const std::exception& error) {
        AddError(errors, std::string("Field pages save failed: ") + error.what());
        return false;
    }
}

bool WorldSaveService::PreparedFieldWrite::publish(const std::filesystem::path& save_dir,
                                                   std::vector<std::string>* errors) const {
    const SaveGuard guard;
    if (!m_prepared) {
        AddError(errors, "field write has not been prepared");
        return false;
    }
    TransactionScope scope(save_dir, {world::FieldPageState::kRelativePath}, errors);
    if (!scope.ok())
        return false;
    if (!m_bytes.empty() && !scope.engaged()) {
        AddError(errors,
                 "Field pages save refused: nonempty state requires an indexed transaction");
        return false;
    }
    if (!validate_save(save_dir, errors))
        return false;
    if (m_bytes.empty()) {
        bool missing = false;
        {
            const SavedInputFile input(field_pages_path(save_dir));
            missing = input.missing();
        }
        return (missing || remove_member(save_dir, world::FieldPageState::kRelativePath, errors)) &&
               scope.commit(errors);
    }
    return write_member_bytes(save_dir, world::FieldPageState::kRelativePath, m_bytes, errors) &&
           scope.commit(errors);
}

bool WorldSaveService::save_field_pages(const world::FieldPageState& state,
                                        const std::filesystem::path& save_dir,
                                        std::vector<std::string>* errors) {
    PreparedFieldWrite prepared;
    return prepared.prepare(state, errors) && prepared.publish(save_dir, errors);
}

bool WorldSaveService::load_field_pages(world::FieldPageState& out,
                                        const std::filesystem::path& save_dir,
                                        std::vector<std::string>* errors,
                                        const std::stop_token& stop) {
    const detail::SnapshotReadOwnership ownership;
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    bool present = false;
    std::string bytes;
    {
        const SavedInputFile input(field_pages_path(save_dir));
        present = !input.missing();
        if (present && !input.read(bytes, world::FieldPageState::kMaxFileBytes, stop)) {
            AddError(errors,
                     stop.stop_requested()
                         ? "Saved-world validation cancelled."
                         : "Field pages load failed: unreadable or oversized file (64 MiB cap)");
            return false;
        }
    }
    if (!SaveTransaction::active_for(save_dir)) {
        if (snapshot_index_exists(save_dir)) {
            SnapshotIndex index;
            if (!read_snapshot_index(save_dir, index, errors, stop))
                return false;
            const auto member = std::find_if(
                index.members.begin(), index.members.end(), [](const SnapshotMember& value) {
                    return value.path == world::FieldPageState::kRelativePath;
                });
            const auto fingerprint = fnv1a64_bytes(bytes.data(), bytes.size());
            if ((member == index.members.end() && present) ||
                (member != index.members.end() &&
                 (member->present != present ||
                  (present && (member->bytes != bytes.size() || member->fnv64 != fingerprint))))) {
                AddError(errors, "inconsistent snapshot: chunks/region/field-pages.fpg");
                return false;
            }
        } else if (present) {
            AddError(errors, "inconsistent snapshot: field authority without index");
            return false;
        }
    }
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    if (!present) {
        out.clear();
        return true;
    }
    world::FieldPageState parsed;
    std::string error;
    if (!world::FieldPageState::parse(bytes, parsed, error)) {
        AddError(errors, "Field pages load failed: " + error);
        return false;
    }
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    out = std::move(parsed);
    return true;
}

namespace {
// Called only on parsed state: initialized coordinates are bounded before narrowing.
world::ScentCellKey FieldCellAt(const world::FieldPageKey& key, std::size_t index) {
    return {static_cast<std::int32_t>(static_cast<std::int64_t>(key.x) * 16 +
                                      static_cast<std::int64_t>(index % 16)),
            static_cast<std::int32_t>(static_cast<std::int64_t>(key.z) * 16 +
                                      static_cast<std::int64_t>(index / 16))};
}

template<typename Pages, typename Owner>
bool FieldPageOwnersRecorded(const Pages& pages,
                             const world::ActiveRegionLedger& ledger,
                             const Owner& owner) {
    for (const auto& [key, page] : pages) {
        for (std::size_t index = 0; index < world::FieldPage::kCells; ++index) {
            if (((page.mask[index / 64] >> (index % 64)) & std::uint64_t{1}) != 0 &&
                !ledger.records().contains(owner(FieldCellAt(key, index))))
                return false;
        }
    }
    return true;
}

constexpr const char* kRegionalEnergyError =
    "Corrupt regional energy record: expected EFS1 cadence offset 0 with matching ARL energy ages.";

bool RegionalEnergyMatchesLedger(const std::string& bytes,
                                 const world::ActiveRegionLedger& ledger) {
    luminumbra::fields::EnergyFieldState energy;
    if (bytes.empty() || energy.DeserializeRegionalRecord(bytes))
        return energy.ValidateRegionalOwners(ledger.records(), ledger.energy_ages());
    // Legacy cadence is self-contained; regional ages make that phase ambiguous.
    return ledger.energy_ages().empty() &&
           luminumbra::fields::EnergyFieldState::AdmitRecord(bytes, true) &&
           energy.DeserializeRecord(bytes, 0);
}

bool ValidateRegionalEnergy(const std::filesystem::path& save_dir,
                            const world::ActiveRegionLedger& ledger,
                            std::vector<std::string>* errors,
                            const std::stop_token& stop) {
    // Each open is cancellation work: stop before the next file once a stop is requested.
    const auto cancelled = [&] {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    };
    if (stop.stop_requested())
        return cancelled();
    if (SavedInputFile(WorldSaveService::active_regions_path(save_dir)).missing())
        return true;
    if (stop.stop_requested())
        return cancelled();
    const SavedInputFile input(save_dir / "aether_state.efs");
    std::string bytes;
    const auto maximum = ledger.energy_ages().empty()
                             ? luminumbra::fields::kEnergyReadRecordBytes
                             : luminumbra::fields::EnergyFieldState::kMaxRegionalRecordBytes;
    if ((!input.missing() && (!input.read(bytes, maximum, stop) || bytes.empty())) ||
        !RegionalEnergyMatchesLedger(bytes, ledger)) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                                       : kRegionalEnergyError);
        return false;
    }
    return true;
}

bool FieldPagesMatchLedger(const world::FieldPageState& state,
                           const world::ActiveRegionLedger& ledger) {
    const auto has_owner = [&ledger](world::RegionKey key) {
        return ledger.records().contains(key);
    };
    const auto ambient_owner = [](world::ScentCellKey cell) {
        return world::FieldPageState::region_of_cell(cell.x, cell.z);
    };
    const auto metre_owner = world::FieldPageState::region_of_scent_cell;
    return FieldPageOwnersRecorded(state.pages(), ledger, ambient_owner) &&
           FieldPageOwnersRecorded(state.soil().pages(), ledger, metre_owner) &&
           FieldPageOwnersRecorded(state.irrigation().pages(), ledger, metre_owner) &&
           std::all_of(state.storms().begin(),
                       state.storms().end(),
                       [&has_owner](const auto& storm) { return has_owner(storm.owner); }) &&
           std::all_of(state.strikes().begin(),
                       state.strikes().end(),
                       [&has_owner](const auto& strike) { return has_owner(strike.owner); }) &&
           std::all_of(state.weather_clocks().begin(),
                       state.weather_clocks().end(),
                       [&has_owner](const auto& clock) { return has_owner(clock.first); }) &&
           std::all_of(state.scent_cells().begin(),
                       state.scent_cells().end(),
                       [&has_owner, metre_owner](const auto& cell) {
                           return has_owner(metre_owner(cell.first));
                       }) &&
           std::all_of(state.scent_floors().begin(),
                       state.scent_floors().end(),
                       [&has_owner, metre_owner](const auto& block) {
                           // Aligned 8 m blocks never cross a 512 m owner boundary.
                           return has_owner(metre_owner(block.first));
                       });
}
} // namespace

bool WorldSaveService::validate_field_pages(const std::filesystem::path& save_dir,
                                            const world::ActiveRegionLedger& ledger,
                                            std::vector<std::string>* errors,
                                            const std::stop_token& stop) {
    world::FieldPageState state;
    if (!load_field_pages(state, save_dir, errors, stop))
        return false;
    if (state.empty())
        return true;
    const SavedInputFile input(active_regions_path(save_dir));
    if (input.missing() || !FieldPagesMatchLedger(state, ledger)) {
        AddError(errors, "corrupt field pages: orphaned owner");
        return false;
    }
    return true;
}

std::filesystem::path WorldSaveService::active_regions_path(const std::filesystem::path& save_dir) {
    return region_directory(save_dir) / "active-regions.arl";
}

bool WorldSaveService::load_active_regions(world::ActiveRegionLedger& ledger,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors,
                                           const world::WorldClock& absent_clock,
                                           const std::stop_token& stop) {
    LUMIN_PROFILE_ZONE_N("File active regions load");
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    try {
        const auto path = active_regions_path(save_dir);
        const SavedInputFile input(path);
        if (stop.stop_requested()) {
            AddError(errors, "Saved-world validation cancelled.");
            return false;
        }
        if (input.missing()) {
            ledger = world::ActiveRegionLedger(ledger.config(), absent_clock);
            return true;
        }
        std::string bytes;
        if (!input.read(bytes, world::ActiveRegionLedger::kMaxFileBytes, stop)) {
            AddError(errors,
                     stop.stop_requested() ? "Saved-world validation cancelled."
                                           : world::ActiveRegionLedger::kCorruptMessage);
            return false;
        }
        std::string error;
        world::ActiveRegionLedger candidate(ledger.config(), absent_clock);
        if (!world::ActiveRegionLedger::decode(bytes, candidate, error)) {
            AddError(errors, error.empty() ? world::ActiveRegionLedger::kCorruptMessage : error);
            return false;
        }
        if (stop.stop_requested()) {
            AddError(errors, "Saved-world validation cancelled.");
            return false;
        }
        ledger = std::move(candidate);
        return true;
    } catch (const std::exception&) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                                       : world::ActiveRegionLedger::kCorruptMessage);
        return false;
    }
}

bool WorldSaveService::save_active_regions(world::ActiveRegionLedger& ledger,
                                           const world::WorldClock& clock,
                                           const std::filesystem::path& save_dir,
                                           std::vector<std::string>* errors,
                                           CreatedWorldArtifacts* artifacts) {
    const SaveGuard guard;
    if (ledger.header_tick() != clock.tick()) {
        AddError(errors, world::ActiveRegionLedger::kCorruptMessage);
        return false;
    }
    bool has_ledger = !ledger.records().empty() || ledger.local_anchor() ||
                      ledger.next_persistent_id() != 1 || !ledger.creature_content().empty();
    {
        // Close the admitted reader before transaction publication takes its lock.
        const SavedInputFile input(active_regions_path(save_dir));
        has_ledger = has_ledger || !input.missing();
    }
    const bool has_pending = has_ledger && HasPendingMember(save_dir);
    TransactionScope scope(
        save_dir, {"chunks/region/active-regions.arl"}, errors, has_pending, artifacts);
    if (!scope.ok() || !validate_save(save_dir, errors))
        return false;
    world::WorldClock previous_clock;
    bool required = false;
    std::optional<world::WorldCalendar> render_calendar;
    if (!read_clock_metadata(save_dir, previous_clock, required, errors, nullptr, &render_calendar))
        return false;
    if (render_calendar) {
        AddError(errors, "Corrupt world metadata: renderCalendar conflicts with active regions.");
        return false;
    }
    const auto staging = save_dir / active_regions_path(save_dir).filename();
    if (!artifacts)
        ReclaimAbandonedStaging(staging);
    // Keep an anchor-only ledger: it restores last walking feet before activation.
    if (!has_ledger)
        return true;
    auto saved = ledger;
    saved.mark_saved(clock);
    std::string bytes;
    if (!EncodeActiveRegionsForSave(saved, bytes, errors))
        return false;
    world::ActiveRegionLedger checked;
    std::string error;
    if (!world::ActiveRegionLedger::decode(bytes, checked, error) ||
        ledger.header_tick() > clock.tick()) {
        AddError(errors, world::ActiveRegionLedger::kCorruptMessage);
        return false;
    }
    try {
        if (!artifacts && !scope.engaged() && !EnsureStandaloneManifest(save_dir, errors))
            return false;
        const auto path = active_regions_path(save_dir);
        if (artifacts) {
            artifacts->create_directory(path.parent_path().parent_path());
            artifacts->create_directory(path.parent_path());
            artifacts->reserve_file(path);
        } else {
            PublicationFilesystem::create_directories(path.parent_path());
        }
        // Exclusive creation skips unknown payload or sidecar occupants. The
        // bounded retry also handles a substituted file observed before use.
        bool hook_called = false;
        bool replaced = false;
        for (int attempt = 0; attempt < 128; ++attempt) {
            LedgerStaging temporary(staging);
            if (!temporary.available(errors))
                continue;
            if (!temporary.prepare(bytes, errors)) {
                if (temporary.occupied())
                    continue;
                AddError(errors, "Cannot durably record active-region staging ownership");
                return false;
            }
            if (!hook_called) {
                hook_called = true;
                if (const auto hook = BeforeActiveRegionsReplaceForTesting(); hook && !hook()) {
                    AddError(errors, "interrupted before active-region ledger replacement");
                    return false;
                }
            }
            if (!temporary.valid(errors))
                continue;
            if (artifacts)
                temporary.record_payload(*artifacts);
            try {
                replaced =
                    ReplaceMember(temporary.path(), path, errors, artifacts, &temporary.payload());
            } catch (...) {
                // Windows recovery can retain both verified publication links.
                // The journal owns those links; retire the scoped sidecar too.
                if (artifacts && temporary.installed_at(path, 2))
                    temporary.published(errors);
                throw;
            }
            // A failed final directory flush can leave the complete new ledger
            // installed. Retiring the sidecar never removes that live file.
            if (temporary.installed_at(path))
                temporary.published(errors);
            if (!replaced)
                return false;
            break;
        }
        if (!replaced) {
            AddError(errors, "Cannot allocate unique active-region staging");
            return false;
        }
        // An outer transaction cannot retain a caller-local ledger reference. The owner can
        // acknowledge through its own lifetime-safe callback at outer commit.
        const bool joined = scope.engaged() && !scope.owns_transaction();
        if (!scope.commit(errors))
            return false;
        if (!joined)
            ledger = std::move(saved);
        return true;
    } catch (const std::exception& e) {
        AddError(errors, std::string("Cannot save active-region ledger: ") + e.what());
        return false;
    }
}

namespace {
bool HasIncompleteAuthority(const std::vector<std::shared_ptr<Chunk>>& chunks) {
    return std::any_of(chunks.begin(), chunks.end(), [](const auto& chunk) {
        return chunk && chunk->has_simulation_authority() &&
               chunk->get_state() == ChunkState::Loading;
    });
}

bool NeedsRegionalAuthority(AuthorityCaptureParts parts) {
    return parts == AuthorityCaptureParts::All || parts == AuthorityCaptureParts::Composite ||
           parts == AuthorityCaptureParts::Chunk;
}

void CheckNextRegionKey(std::optional<world::RegionKey>& previous, world::RegionKey key) {
    ValidateRegionDigestKey(key);
    if (previous && !(*previous < key)) {
        throw std::invalid_argument("Unordered or duplicate authority region");
    }
    previous = key;
}

std::string HashAuthorityRegions(const AuthorityRegionDigests& regions, std::uint64_t cursor) {
    std::string projection = "authoritative_chunks:v2:" + std::to_string(cursor) + ":";
    std::optional<world::RegionKey> previous;
    for (const auto& [key, digest] : regions) {
        CheckNextRegionKey(previous, key);
        projection += std::to_string(key.x) + "," + std::to_string(key.z) + ":" +
                      std::to_string(digest) + ";";
    }
    return StableChecksum(projection);
}

PreparedRegionDigest PrepareRegionDigest(const std::filesystem::path& save_dir,
                                         world::RegionKey key,
                                         const RegionDigestInputs& inputs,
                                         const SnapshotIndex* admitted_index);
std::uint64_t HashRegionDigestChunks(const std::vector<std::shared_ptr<Chunk>>& chunks,
                                     const std::string& ground_object_bytes,
                                     const std::string& field_page_bytes);
} // namespace

namespace {

// Borrow the immutable state for the duration of the composite capture.
class RuntimeContributor final : public IAuthorityStateContributor {
public:
    RuntimeContributor(std::string_view id, std::string_view state)
        : m_id(id)
        , m_state(state) {}
    [[nodiscard]] std::string_view contributor_id() const noexcept override {
        return m_id;
    }
    [[nodiscard]] std::string_view canonical_state() const noexcept override {
        return m_state;
    }

private:
    std::string_view m_id;
    std::string_view m_state;
};

// The composite and the session digest cover exactly the same contributors: both extend
// the caller's registry through this one function, so a contributor added here reaches both.
template<class Consume>
auto WithCompositeContributors(const AuthorityRuntimeHashes& runtime, Consume&& consume) {
    const RuntimeContributor containers(Containers::ContainerAuthorityContributor::kId,
                                        runtime.containers);
    const RuntimeContributor destruction("destruction", runtime.destruction);
    const RuntimeContributor trace_fields(TraceFieldAuthorityContributor::kId,
                                          runtime.trace_fields);
    const RuntimeContributor components("components", runtime.components);
    // Extend a copy so the borrowed runtime views never escape this capture.
    auto contributors = runtime.contributors;
    if (!contributors.Register(containers) || !contributors.Register(destruction) ||
        !contributors.Register(trace_fields) || !contributors.Register(components)) {
        throw std::logic_error("authority contributor registration refused");
    }
    return consume(std::as_const(contributors));
}

// Empty contributor state reproduces the seven-slot legacy composite byte for byte.
std::string ComposeCompositeWorldHash(const std::string& chunk,
                                      const AuthorityRuntimeHashes& runtime,
                                      ContributorHashes* named) {
    return WithCompositeContributors(runtime,
                                     [&](const AuthorityContributorRegistry& contributors) {
                                         return ComposeWorldHash(chunk,
                                                                 runtime.wind,
                                                                 runtime.weather,
                                                                 runtime.aether,
                                                                 runtime.scent,
                                                                 runtime.ecology,
                                                                 runtime.plant,
                                                                 contributors,
                                                                 named);
                                     });
}

} // namespace

AuthorityCaptureResult
CaptureAuthorityHashes(const WorldStreamingState& state,
                       std::optional<std::uint64_t> water_sim_cursor,
                       const std::optional<AuthorityRegionDigests>& regional_digests,
                       const std::string& entity_snapshot_json,
                       const AuthorityRuntimeHashes& runtime,
                       AuthorityCaptureParts parts,
                       AuthoritySubHashMask requested,
                       AuthorityHashWork* work) try {
    if (!IsValidSubHashMask(requested)) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    if (!water_sim_cursor.has_value()) {
        return {AuthorityCaptureStatus::MissingCursor, std::nullopt};
    }
    if (HasIncompleteAuthority(state.snapshot_chunks())) {
        return {AuthorityCaptureStatus::IncompleteOwner, std::nullopt};
    }
    const bool want_chunk = NeedsRegionalAuthority(parts);
    const bool want_streamed = want_chunk || parts == AuthorityCaptureParts::StreamedAndSubHashes;
    const bool want_composite =
        parts == AuthorityCaptureParts::All || parts == AuthorityCaptureParts::Composite;
    const bool want_sub = parts == AuthorityCaptureParts::All ||
                          parts == AuthorityCaptureParts::SubHashes ||
                          parts == AuthorityCaptureParts::StreamedAndSubHashes;
    if (!want_streamed && !want_sub) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    const auto cursor = water_sim_cursor.value();
    WorldStreamingStateSubHashes sub;
    std::string streamed;
    if (want_streamed && want_sub) {
        sub = ComputeWorldStreamingStateSubHashes(state, cursor, requested, work, &streamed);
    } else {
        streamed =
            want_streamed ? ComputeWorldStreamingStateHash(state, cursor, work) : std::string();
        if (want_sub)
            sub = ComputeWorldStreamingStateSubHashes(state, cursor, requested, work);
    }
    const std::string chunk =
        want_chunk ? (regional_digests ? HashAuthorityRegions(*regional_digests, cursor) : streamed)
                   : std::string();
    if (want_sub) {
        if (RequestsSubHash(requested, AuthoritySubHashMask::Entities) &&
            !entity_snapshot_json.empty()) {
            sub.entities = StableChecksum(entity_snapshot_json);
        }
        if (RequestsSubHash(requested, AuthoritySubHashMask::Wind)) {
            sub.wind = runtime.wind;
        }
        if (RequestsSubHash(requested, AuthoritySubHashMask::Weather)) {
            sub.weather = runtime.weather;
        }
        if (RequestsSubHash(requested, AuthoritySubHashMask::Aether)) {
            sub.aether = runtime.aether;
        }
        if (RequestsSubHash(requested, AuthoritySubHashMask::AetherState)) {
            sub.aether_state = runtime.aether_state;
        }
    }
    std::string composite;
    if (want_composite) {
        composite =
            ComposeCompositeWorldHash(chunk, runtime, want_sub ? &sub.contributors : nullptr);
    }
    return {AuthorityCaptureStatus::Ready,
            AuthorityHashCapture{streamed, chunk, std::move(composite), std::move(sub)}};
} catch (const std::exception&) {
    return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
}

AuthorityCaptureResult CaptureAuthorityHashes(const WorldStreamingState& state,
                                              std::optional<std::uint64_t> water_sim_cursor,
                                              const AuthorityRegionalInputs& regional,
                                              const std::string& entity_snapshot_json,
                                              const AuthorityRuntimeHashes& runtime,
                                              AuthorityCaptureParts parts,
                                              AuthoritySubHashMask requested,
                                              AuthorityHashWork* work) try {
    if (!IsValidSubHashMask(requested)) {
        return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
    }
    if (!water_sim_cursor.has_value()) {
        return {AuthorityCaptureStatus::MissingCursor, std::nullopt};
    }
    if (!NeedsRegionalAuthority(parts)) {
        return CaptureAuthorityHashes(state,
                                      water_sim_cursor,
                                      std::nullopt,
                                      entity_snapshot_json,
                                      runtime,
                                      parts,
                                      requested,
                                      work);
    }
    if (HasIncompleteAuthority(state.snapshot_chunks())) {
        return {AuthorityCaptureStatus::IncompleteOwner, std::nullopt};
    }
    std::optional<world::RegionKey> previous;
    // Work is bounded by the caller's participating regions and their grouped owner inputs;
    // there is no world inventory scan. Durable decode retains at most one prepared region.
    for (const auto& region : regional.regions) {
        CheckNextRegionKey(previous, region.key);
        if (!region.frozen_digest && (HasIncompleteAuthority(region.inputs.live) ||
                                      HasIncompleteAuthority(region.inputs.parked))) {
            return {AuthorityCaptureStatus::IncompleteOwner, std::nullopt};
        }
    }
    // One read-ownership scope spans index admission and every region: an indexed save cannot
    // publish between regions, so the projection folds a single publication generation.
    const detail::SnapshotReadOwnership capture_ownership;
    RegionDigestOperation operation(regional.save_dir, regional.require_index);
    AuthorityRegionDigests projection;
    projection.reserve(regional.regions.size());
    for (const auto& region : regional.regions) {
        std::uint64_t digest = 0;
        if (region.frozen_digest.has_value()) {
            digest = region.frozen_digest.value();
        } else {
            // The regional index setting is the single source of truth for every region;
            // copy the inputs only when a region's own default disagrees with it.
            std::optional<RegionDigestInputs> adjusted;
            if (region.inputs.require_index != regional.require_index) {
                adjusted = region.inputs;
                adjusted->require_index = regional.require_index;
            }
            const std::optional<PreparedRegionDigest> prepared =
                operation.prepare(region.key, adjusted ? *adjusted : region.inputs);
            if (!prepared.has_value()) {
                return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
            }
            digest = HashPreparedRegionDigest(*prepared);
        }
        // The checked local prepared value has been released before the next owner read.
        projection.push_back({region.key, digest});
    }
    return CaptureAuthorityHashes(state,
                                  water_sim_cursor,
                                  std::optional{std::move(projection)},
                                  entity_snapshot_json,
                                  runtime,
                                  parts,
                                  requested,
                                  work);
} catch (const std::exception&) {
    return {AuthorityCaptureStatus::PreparationRefused, std::nullopt};
}

RegionDigestOperation::RegionDigestOperation(const std::filesystem::path& save_dir,
                                             bool require_index)
    : m_save_dir(save_dir)
    , m_publication_revision(PublicationRevision().load(std::memory_order_relaxed))
    , m_require_index(require_index) {
    const detail::SnapshotReadOwnership ownership;
    if (save_dir.empty())
        return;
    WorldSaveService::SaveFormat format;
    std::vector<std::string> errors;
    ++m_index_reads;
    if (!WorldSaveService::read_save_format(save_dir, format, &errors, {}, &m_index) ||
        (require_index && !format.indexed))
        throw std::runtime_error(errors.empty() ? "inconsistent snapshot: index missing"
                                                : errors.front());
}

std::uint64_t RegionDigestOperation::digest(world::RegionKey key,
                                            const RegionDigestInputs& inputs) {
    const detail::SnapshotReadOwnership ownership;
    const auto prepared = PrepareChunks(key, inputs);
    return HashRegionDigestChunks(
        prepared.chunks, inputs.ground_object_bytes, inputs.field_page_bytes);
}

PreparedRegionDigest RegionDigestOperation::prepare(world::RegionKey key,
                                                    const RegionDigestInputs& inputs) {
    auto prepared = PrepareChunks(key, inputs);
    prepared.ground_object_bytes = inputs.ground_object_bytes;
    prepared.field_page_bytes = inputs.field_page_bytes;
    return prepared;
}

PreparedRegionDigest RegionDigestOperation::PrepareChunks(world::RegionKey key,
                                                          const RegionDigestInputs& inputs) {
    const detail::SnapshotReadOwnership ownership;
    const auto revision = PublicationRevision().load(std::memory_order_relaxed);
    if (!m_save_dir.empty() && revision != m_publication_revision) {
        WorldSaveService::SaveFormat format;
        std::vector<std::string> errors;
        ++m_index_reads;
        if (!WorldSaveService::read_save_format(m_save_dir, format, &errors, {}, &m_index) ||
            (m_require_index && !format.indexed))
            throw std::runtime_error(errors.empty() ? "inconsistent snapshot: index missing"
                                                    : errors.front());
        m_publication_revision = revision;
    }
    m_input_items += inputs.live.size() + inputs.parked.size() + inputs.durable.size();
    return PrepareRegionDigest(m_save_dir, key, inputs, &m_index);
}

namespace {
using DigestVersions = std::array<SavedInputFile::Version, 4>;

bool ReadDigestVersions(const std::filesystem::path& save_dir,
                        const std::filesystem::path& region_path,
                        DigestVersions& versions) {
    const std::array paths{region_path,
                           save_dir / "world_info.json",
                           WorldSaveService::world_manifest_path(save_dir),
                           snapshot_index_path(save_dir)};
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const SavedInputFile input(paths[i]);
        if (input.missing())
            versions[i] = {};
        else if (!input.version(versions[i]))
            return false;
    }
    return true;
}

std::array<std::uint64_t, 5> DigestMembership(const SnapshotIndex* index,
                                              const world::RegionKey& key) {
    if (!index)
        return {};
    const auto relative = RelativeRegionMember(key.x, key.z);
    const auto found = std::lower_bound(
        index->members.begin(),
        index->members.end(),
        relative,
        [](const SnapshotMember& member, const std::string& path) { return member.path < path; });
    if (found == index->members.end() || found->path != relative)
        return {1, index->generation, 0, 0, 0};
    return {1, index->generation, found->present ? 2u : 1u, found->bytes, found->fnv64};
}

struct DigestAuthorityCache {
    struct Entry {
        DigestVersions versions;
        std::array<std::uint64_t, 5> membership;
        std::vector<std::shared_ptr<Chunk>> chunks;
        std::size_t bytes = 0;
        bool require_region = false;
    };
    std::uint64_t revision = 0;
    std::size_t bytes = 0;
    std::map<std::filesystem::path, Entry> regions;
};

bool ReadAuthoritativeRegionChunks(const std::filesystem::path& region_file,
                                   int min_chunk_x,
                                   int max_chunk_x,
                                   int min_chunk_z,
                                   int max_chunk_z,
                                   std::vector<std::shared_ptr<Chunk>>& out_chunks,
                                   std::vector<std::string>* errors,
                                   const SnapshotIndex* admitted_index,
                                   bool missing_allowed);

bool ReadDigestAuthority(const std::filesystem::path& save_dir,
                         const world::RegionKey& key,
                         std::vector<std::shared_ptr<Chunk>>& chunks,
                         std::vector<std::string>* errors,
                         const SnapshotIndex* admitted_index,
                         bool require_region) {
    static thread_local DigestAuthorityCache cache;
    constexpr std::size_t kMaxRegions = 16;
    constexpr std::size_t kMaxBytes = std::size_t{256} * 1024 * 1024;
    const auto revision = PublicationRevision().load(std::memory_order_relaxed);
    if (cache.revision != revision) {
        cache = {};
        cache.revision = revision;
    }
    const auto path = WorldSaveService::region_file_path(save_dir, key.x, key.z);
    DigestVersions versions{};
    const bool versioned = ReadDigestVersions(save_dir, path, versions);
    const auto membership = DigestMembership(admitted_index, key);
    if (const auto found = cache.regions.find(path); found != cache.regions.end()) {
        if (versioned && found->second.versions == versions &&
            found->second.membership == membership &&
            found->second.require_region == require_region) {
            chunks = found->second.chunks;
            return true;
        }
        cache.bytes -= found->second.bytes;
        cache.regions.erase(found);
    }
    constexpr auto span = WorldSaveService::kRegionChunkSpan;
    if (!ReadAuthoritativeRegionChunks(path,
                                       key.x * span,
                                       key.x * span + span - 1,
                                       key.z * span,
                                       key.z * span + span - 1,
                                       chunks,
                                       errors,
                                       admitted_index,
                                       !require_region))
        return false;
    DigestVersions after{};
    if (!versioned || !ReadDigestVersions(save_dir, path, after) || versions != after)
        return true;
    std::size_t bytes = 0;
    for (const auto& chunk : chunks)
        bytes += sizeof(Chunk) + chunk->estimated_heap_bytes();
    if (bytes > kMaxBytes)
        return true;
    while (!cache.regions.empty() &&
           (cache.regions.size() >= kMaxRegions || cache.bytes + bytes > kMaxBytes)) {
        cache.bytes -= cache.regions.begin()->second.bytes;
        cache.regions.erase(cache.regions.begin());
    }
    cache.bytes += bytes;
    cache.regions.emplace(
        path, DigestAuthorityCache::Entry{versions, membership, chunks, bytes, require_region});
    return true;
}
} // namespace

namespace {
PreparedRegionDigest PrepareRegionDigest(const std::filesystem::path& save_dir,
                                         world::RegionKey key,
                                         const RegionDigestInputs& inputs,
                                         const SnapshotIndex* admitted_index) {
    const detail::SnapshotReadOwnership ownership;
    ValidateRegionDigestKey(key);
    // A known durable participant must be read even for legacy saves without an index.
    // Regions with only live or parked owners may legitimately have no file yet.
    const bool require_region =
        std::any_of(inputs.durable.begin(), inputs.durable.end(), [&key](const IVec3& coords) {
            int rx = 0, rz = 0;
            WorldSaveService::region_coords_for_chunk(coords, rx, rz);
            return rx == key.x && rz == key.z;
        });
    if (require_region && save_dir.empty())
        throw std::runtime_error("Cannot read durable region records without a save directory");
    WorldStreamingState region;
    // A pending migration retirement shadows its old durable water until commit.
    // Terrain-only Loading caches still cannot shadow edited records.
    // insert_chunk preserves the first record per id.
    const auto qualifies = [&key](const std::shared_ptr<Chunk>& chunk) {
        if (!chunk || (!chunk->has_simulation_authority() && !IsLegacyWaterRetirement(*chunk)))
            return false;
        int rx = 0, rz = 0;
        WorldSaveService::region_coords_for_chunk(chunk->get_coords(), rx, rz);
        return rx == key.x && rz == key.z;
    };
    const auto readable_projection = [](const Chunk& chunk) {
        // In-place terrain backfill never writes water. Its owned water and
        // pending retirement remain visible without reading worker terrain.
        return chunk.get_state() != ChunkState::Loading ||
               (!chunk.has_terrain_authority() &&
                (chunk.has_water_authority() || chunk.has_pending_water_retirement()));
    };
    for (const auto& chunk : inputs.live) {
        if (qualifies(chunk) && readable_projection(*chunk))
            region.insert_chunk(chunk);
    }
    for (const auto& chunk : inputs.parked) {
        if (qualifies(chunk) && readable_projection(*chunk))
            region.insert_chunk(chunk);
    }
    if (!save_dir.empty()) {
        if (inputs.require_index && !inputs.durable.empty() &&
            (admitted_index ? admitted_index->generation == 0 : !snapshot_index_exists(save_dir)))
            throw std::runtime_error("inconsistent snapshot: index missing");
        std::vector<std::shared_ptr<Chunk>> durable_chunks;
        std::vector<std::string> errors;
        if (!ReadDigestAuthority(
                save_dir, key, durable_chunks, &errors, admitted_index, require_region))
            throw std::runtime_error(errors.empty() ? "Cannot read durable region records"
                                                    : errors.front());
        for (const auto& chunk : durable_chunks) {
            // Durable edited content is complete even if its saved lifecycle was Loading.
            if (qualifies(chunk))
                region.insert_chunk(chunk);
        }
    }
    auto chunks = region.snapshot_chunks();
    std::sort(chunks.begin(), chunks.end(), [](const auto& lhs, const auto& rhs) {
        return lhs->get_id() < rhs->get_id();
    });
    return {.chunks = std::move(chunks), .ground_object_bytes = {}, .field_page_bytes = {}};
}
} // namespace

namespace {
std::uint64_t HashRegionDigestChunks(const std::vector<std::shared_ptr<Chunk>>& chunks,
                                     const std::string& ground_object_bytes,
                                     const std::string& field_page_bytes) {
    RegionContentHasher hasher;
    for (const auto& chunk : chunks) {
        hasher.append(*chunk);
    }
    std::ostringstream stream;
    stream << std::hex << std::setw(16) << std::setfill('0') << hasher.value();
    std::string composed = stream.str();
    if (!ground_object_bytes.empty()) {
        composed = StableChecksum(composed + "|ground:" + ground_object_bytes);
    }
    if (!field_page_bytes.empty()) {
        composed = StableChecksum(composed + "|pages:" + field_page_bytes);
    }
    return std::stoull(composed, nullptr, 16);
}

} // namespace

std::uint64_t HashPreparedRegionDigest(const PreparedRegionDigest& prepared) {
    return HashRegionDigestChunks(
        prepared.chunks, prepared.ground_object_bytes, prepared.field_page_bytes);
}

std::uint64_t HashPreparedRegionSessionDigest(const PreparedRegionDigest& prepared,
                                              AuthorityHashWork* work) {
    return ComputeRegionSessionDigest(
        prepared.chunks, prepared.ground_object_bytes, prepared.field_page_bytes, work);
}

std::uint64_t ComputeSessionDigest(const WorldStreamingState& state,
                                   std::uint64_t water_sim_cursor,
                                   const std::optional<SessionRegionDigests>& regions,
                                   const AuthorityRuntimeHashes& runtime,
                                   AuthorityHashWork* work) {
    Core::SessionDigest digest;
    digest.Label("session2");
    // World slot. Regional worlds fold the per-region digests, exactly like the composite's
    // chunk slot; others fold every streamed chunk. The cursor binds the water window.
    if (regions.has_value()) {
        digest.Label("regions");
        digest.U64(water_sim_cursor);
        digest.U64(regions->size());
        std::optional<world::RegionKey> previous;
        for (const auto& region : *regions) {
            CheckNextRegionKey(previous, region.key);
            digest.I32(region.key.x);
            digest.I32(region.key.z);
            // A frozen region folds its ledger stamp and a live one its live digest, and the
            // flag says which. The stamp is projected from the ledger when the region freezes
            // and is not the live digest (see SessionDigestFrozen in SessionDigest_test.cpp),
            // so the flag is needed, and it is safe because peers always agree on it: the
            // ledger decides every transition from replicated inputs only (work units,
            // replicated anchors, hold counters; ActiveRegionLedger::schedule), the scheduler
            // config is part of the boot descriptor that a join refuses on mismatch, a joining
            // guest receives the ledger and the stamps in the runtime checkpoint
            // (RuntimeCheckpoint::Capture), and the freeze digest is computed synchronously at
            // the freeze, not on a worker. The ledger itself is also in the ecology slot below.
            digest.Bool(region.frozen);
            digest.U64(region.digest);
        }
    } else {
        digest.Label("streamed");
        digest.U64(ComputeWorldStreamingStateSessionDigest(state, water_sim_cursor, work));
    }
    // Runtime slots. The structured binding names every member of AuthorityRuntimeHashes:
    // adding one without deciding how it is covered stops this from compiling.
    const auto& [wind,
                 weather,
                 aether,
                 scent,
                 ecology,
                 plant,
                 aether_state,
                 containers,
                 trace_fields,
                 destruction,
                 contributors,
                 components] = runtime;
    // aether_state is folded into aether by the capture, as in the composite; containers,
    // trace fields, destruction and components travel as registered contributors below.
    static_cast<void>(aether_state);
    static_cast<void>(containers);
    static_cast<void>(trace_fields);
    static_cast<void>(destruction);
    static_cast<void>(contributors);
    static_cast<void>(components);
    digest.Label("wind");
    digest.String(wind);
    digest.Label("weather");
    digest.String(weather);
    digest.Label("aether");
    digest.String(aether);
    digest.Label("scents");
    digest.String(scent);
    digest.Label("ecology");
    digest.String(ecology);
    digest.Label("plants");
    digest.String(plant);
    digest.Label("contrib");
    WithCompositeContributors(runtime, [&](const AuthorityContributorRegistry& registry) {
        const auto state_bytes = registry.SerializeCanonicalState();
        digest.String(state_bytes);
        if (work) {
            work->digested_elements += state_bytes.size();
        }
        return 0;
    });
    if (work) {
        work->digest_bytes += digest.Length();
        ++work->digest_calls;
    }
    return digest.Finish();
}

std::uint64_t WorldSaveService::region_simulation_digest(const std::filesystem::path& save_dir,
                                                         world::RegionKey key,
                                                         const RegionDigestInputs& inputs,
                                                         const SnapshotIndex* admitted_index) {
    const detail::SnapshotReadOwnership ownership;
    const auto prepared = PrepareRegionDigest(save_dir, key, inputs, admitted_index);
    return HashRegionDigestChunks(
        prepared.chunks, inputs.ground_object_bytes, inputs.field_page_bytes);
}

std::uint64_t
WorldSaveService::region_simulation_digest(const std::filesystem::path& save_dir,
                                           world::RegionKey key,
                                           const std::vector<std::shared_ptr<Chunk>>& live_chunks) {
    ValidateRegionDigestKey(key);
    // This compatibility overload projects chunks only. Durable chunks are read from save_dir;
    // callers with live ground objects or field pages supply those projections explicitly.
    return region_simulation_digest(
        save_dir,
        key,
        RegionDigestInputs{
            .live = live_chunks, .parked = {}, .durable = {}, .ground_object_bytes = {}});
}

std::uint64_t WorldSaveService::region_simulation_digest(
    const std::filesystem::path& save_dir,
    world::RegionKey key,
    std::initializer_list<std::shared_ptr<Chunk>> live_chunks) {
    ValidateRegionDigestKey(key);
    return region_simulation_digest(
        save_dir, key, std::vector<std::shared_ptr<Chunk>>(live_chunks));
}

void WorldSaveService::region_coords_for_chunk(const IVec3& chunk_coords,
                                               int& out_rx,
                                               int& out_rz) {
    out_rx = FloorDiv(chunk_coords.x, kRegionChunkSpan);
    out_rz = FloorDiv(chunk_coords.z, kRegionChunkSpan);
}

namespace {
bool SameSaveDirectory(const std::filesystem::path& lhs, const std::filesystem::path& rhs) {
    std::error_code ec;
    const auto a = Filesystem::WeaklyCanonicalPath(lhs, ec);
    if (ec)
        return false;
    ec.clear();
    const auto b = Filesystem::WeaklyCanonicalPath(rhs, ec);
    if (ec)
        return false;
    return Filesystem::PathSpellingEqual(a, b);
}
} // namespace

WorldSaveService::WorldReadScope::WorldReadScope() {
    if (!PendingChunkAdmissions()) {
        PendingChunkAdmissions().emplace();
        m_owner = true;
    }
}

WorldSaveService::WorldReadScope::~WorldReadScope() {
    if (m_owner) {
        auto& pending = PendingChunkAdmissions();
        if (pending) {
            for (const auto& [id, admission] : pending->admissions()) {
                (void)id;
                AdmittedChunkRecordCache().remember_decoded(ChunkRecordKeyOf(admission.record),
                                                            admission.chunk);
            }
        }
        pending.reset();
    }
}

WorldSaveService::SaveFactsScope::SaveFactsScope(const std::filesystem::path& save_dir)
    : m_save_dir(save_dir)
    , m_previous(ActiveFacts()) {
    if (auto* previous = active_for(save_dir)) {
        m_far_edits = previous->m_far_edits;
        m_validated = previous->m_validated;
        m_validated_ok = previous->m_validated_ok;
        m_diagnostics = previous->m_diagnostics;
        m_presence_known = previous->m_presence_known;
        m_snapshot_present = previous->m_snapshot_present;
        m_chunk_snapshot_present = previous->m_chunk_snapshot_present;
    }
    ActiveFacts() = this;
}

WorldSaveService::SaveFactsScope::~SaveFactsScope() {
    ActiveFacts() = m_previous;
}

WorldSaveService::SaveFactsScope*
WorldSaveService::SaveFactsScope::active_for(const std::filesystem::path& save_dir) {
    for (SaveFactsScope* scope = ActiveFacts(); scope != nullptr; scope = scope->m_previous) {
        if (SameSaveDirectory(scope->m_save_dir, save_dir))
            return scope;
    }
    return nullptr;
}

bool WorldSaveService::SaveFactsScope::validate(std::vector<std::string>* errors) {
    if (!m_validated) {
        WorldStreamingState state;
        m_diagnostics.clear();
        m_chunk_snapshot_present = false;
        const std::unordered_set<ChunkID> retain_none;
        std::size_t decoded_chunks = 0;
        m_snapshot_present = WorldSaveService{}.load_world_impl(state,
                                                                m_save_dir,
                                                                m_diagnostics,
                                                                {},
                                                                &retain_none,
                                                                false,
                                                                nullptr,
                                                                &decoded_chunks,
                                                                false,
                                                                nullptr,
                                                                nullptr,
                                                                nullptr,
                                                                &m_far_edits);
        m_chunk_snapshot_present = m_snapshot_present && decoded_chunks != 0;
        m_validated_ok = m_diagnostics.empty();
        m_validated = true;
        m_presence_known = true;
    }
    for (const auto& message : m_diagnostics)
        AddError(errors, message);
    return m_validated_ok;
}

void WorldSaveService::SaveFactsScope::defer_until_commit(std::function<void()> action) {
    if (auto* transaction = SaveTransaction::active_for(m_save_dir)) {
        transaction->defer_until_commit(std::move(action));
        return;
    }
    m_deferred.push_back(std::move(action));
}

void WorldSaveService::SaveFactsScope::run_deferred() {
    auto actions = std::move(m_deferred);
    m_deferred.clear();
    for (auto& action : actions)
        action();
}

void WorldSaveService::SaveFactsScope::discard_deferred() {
    m_deferred.clear();
}

void WorldSaveService::SaveFactsScope::invalidate_presence_facts() {
    m_presence_known = false;
}

bool WorldSaveService::has_world_save(const std::filesystem::path& save_dir) {
    if (SaveFactsScope* facts = SaveFactsScope::active_for(save_dir)) {
        facts->validate(nullptr);
        if (facts->presence_known())
            return facts->snapshot_present();
    }
    WorldStreamingState state;
    std::vector<std::string> errors;
    const std::unordered_set<ChunkID> retain_none;
    return WorldSaveService{}.load_world(state, save_dir, errors, {}, &retain_none);
}

bool WorldSaveService::has_chunk_snapshot(const std::filesystem::path& save_dir) {
    if (SaveFactsScope* facts = SaveFactsScope::active_for(save_dir)) {
        facts->validate(nullptr);
        if (facts->presence_known())
            return facts->chunk_snapshot_present();
    }
    WorldStreamingState state;
    std::vector<std::string> errors;
    const std::unordered_set<ChunkID> retain_none;
    std::size_t decoded_chunks = 0;
    return WorldSaveService{}.load_world(
               state, save_dir, errors, {}, &retain_none, nullptr, &decoded_chunks) &&
           decoded_chunks != 0;
}

bool WorldSaveService::validate_save(const std::filesystem::path& save_dir,
                                     std::vector<std::string>* errors,
                                     const std::stop_token& stop) {
    if (SaveFactsScope* facts = SaveFactsScope::active_for(save_dir))
        return facts->validate(errors);
    WorldStreamingState state;
    std::vector<std::string> diagnostics;
    const std::unordered_set<ChunkID> retain_none;
    WorldSaveService{}.load_world(state, save_dir, diagnostics, stop, &retain_none);
    for (const auto& message : diagnostics)
        AddError(errors, message);
    return diagnostics.empty();
}

bool WorldSaveService::inspect_save(const std::filesystem::path& save_dir,
                                    std::vector<std::string>* errors,
                                    const std::stop_token& stop,
                                    bool* payloads_verified) {
    WorldStreamingState state;
    std::vector<std::string> diagnostics;
    const std::unordered_set<ChunkID> retain_none;
    WorldSaveService{}.load_world_impl(state,
                                       save_dir,
                                       diagnostics,
                                       stop,
                                       &retain_none,
                                       false,
                                       nullptr,
                                       nullptr,
                                       true,
                                       payloads_verified);
    for (const auto& message : diagnostics)
        AddError(errors, message);
    return diagnostics.empty();
}

bool WorldSaveService::read_container_records(const std::filesystem::path& region_file,
                                              std::vector<ContainerRecord>& out_records,
                                              std::vector<std::string>* errors) {
    const detail::SnapshotReadOwnership ownership;
    if constexpr (!FormatGate{}.stable())
        out_records.clear();
    std::vector<RegionRecord> raw_records;
    if (!ReadVerifiedRegionFile(region_file, raw_records, errors))
        return false;
    std::vector<ContainerRecord> candidate;
    candidate.reserve(raw_records.size());
    for (const RegionRecord& raw : raw_records) {
        ContainerRecord record;
        record.id = raw.id;
        record.lod_level = raw.lod_level;
        record.flags = raw.flags;
        if (!DecompressPayload(raw, record.payload, errors))
            return false;
        if (FormatGate{}.stable() && record.lod_level != 0) {
            const auto error = CheckFarPayload(SaveFormatRegistry{}, raw, record.payload);
            if (!error.empty()) {
                AddError(errors, error);
                return false;
            }
        }
        candidate.push_back(std::move(record));
    }
    out_records = std::move(candidate);
    return true;
}

bool WorldSaveService::read_region_chunks(const std::filesystem::path& region_file,
                                          std::vector<std::shared_ptr<Chunk>>& out_chunks,
                                          std::vector<std::string>* errors) {
    const detail::SnapshotReadOwnership ownership;
    out_chunks.clear();
    bool strict_water = false;
    std::vector<RegionRecord> raw_records;
    if (!ReadVerifiedRegionFile(region_file, raw_records, errors, nullptr, &strict_water)) {
        return false;
    }
    for (const RegionRecord& record : raw_records) {
        if (record.lod_level != 0u)
            continue;
        std::shared_ptr<Chunk> chunk =
            DecodeChunkRecord(record, region_file, errors, nullptr, strict_water);
        if (!chunk) {
            out_chunks.clear();
            return false;
        }
        out_chunks.push_back(std::move(chunk));
    }
    std::sort(out_chunks.begin(),
              out_chunks.end(),
              [](const std::shared_ptr<Chunk>& lhs, const std::shared_ptr<Chunk>& rhs) {
                  return lhs->get_id() < rhs->get_id();
              });
    return true;
}

namespace {
bool ReadAuthoritativeRegionChunks(const std::filesystem::path& region_file,
                                   int min_chunk_x,
                                   int max_chunk_x,
                                   int min_chunk_z,
                                   int max_chunk_z,
                                   std::vector<std::shared_ptr<Chunk>>& out_chunks,
                                   std::vector<std::string>* errors,
                                   const SnapshotIndex* admitted_index,
                                   bool missing_allowed) {
    const detail::SnapshotReadOwnership ownership;
    out_chunks.clear();
    if (min_chunk_x > max_chunk_x || min_chunk_z > max_chunk_z) {
        AddError(errors, "authoritative chunk read bounds are invalid");
        return false;
    }
    bool strict_water = false;
    std::vector<RegionRecord> raw_records;
    if (!ReadVerifiedRegionFile(
            region_file, raw_records, errors, admitted_index, &strict_water, missing_allowed)) {
        return false;
    }
    for (const RegionRecord& record : raw_records) {
        if (record.lod_level != 0u)
            continue;
        const IVec3 indexed_coords = Chunk::decode_id(record.id);
        if (indexed_coords.x < min_chunk_x || indexed_coords.x > max_chunk_x ||
            indexed_coords.z < min_chunk_z || indexed_coords.z > max_chunk_z) {
            continue;
        }
        std::shared_ptr<Chunk> chunk;
        if ((record.flags & kRecordFlagEdited) != 0u) {
            chunk = DecodeChunkRecord(record, region_file, errors, nullptr, strict_water);
        } else {
            ChunkRecordFacts facts;
            if (!AdmitChunkRecord(
                    record, region_file, errors, facts, nullptr, false, true, strict_water)) {
                out_chunks.clear();
                return false;
            }
            if (!facts.loaded_or_edited)
                continue;
            if (!AdmitChunkRecord(
                    record, region_file, errors, facts, &chunk, false, false, strict_water) ||
                !chunk) {
                out_chunks.clear();
                return false;
            }
            if (!chunk->has_water_authority())
                continue;
        }
        if (!chunk) {
            out_chunks.clear();
            return false;
        }
        out_chunks.push_back(std::move(chunk));
    }
    std::sort(out_chunks.begin(),
              out_chunks.end(),
              [](const std::shared_ptr<Chunk>& lhs, const std::shared_ptr<Chunk>& rhs) {
                  return lhs->get_id() < rhs->get_id();
              });
    return true;
}
} // namespace

bool WorldSaveService::read_authoritative_region_chunks(
    const std::filesystem::path& region_file,
    int min_chunk_x,
    int max_chunk_x,
    int min_chunk_z,
    int max_chunk_z,
    std::vector<std::shared_ptr<Chunk>>& out_chunks,
    std::vector<std::string>* errors,
    const SnapshotIndex* admitted_index) {
    return ReadAuthoritativeRegionChunks(region_file,
                                         min_chunk_x,
                                         max_chunk_x,
                                         min_chunk_z,
                                         max_chunk_z,
                                         out_chunks,
                                         errors,
                                         admitted_index,
                                         true);
}

bool WorldSaveService::upsert_container_records(const std::filesystem::path& region_file,
                                                const std::vector<ContainerRecord>& records,
                                                std::vector<std::string>* errors) {
    const SaveGuard guard;
    return upsert_container_records(guard, region_file, records, errors);
}

bool WorldSaveService::upsert_container_records(const SaveOwnership&,
                                                const std::filesystem::path& region_file,
                                                const std::vector<ContainerRecord>& records,
                                                std::vector<std::string>* errors) {
    // A conventional region destination belongs to a save; validate its calendar
    // before creating directories or replacing raw far-LOD records.
    const auto parent = region_file.parent_path();
    if (parent.filename() == kRegionDirectoryName &&
        parent.parent_path().filename() == kChunksDirectoryName) {
        world::WorldClock clock;
        bool required = false;
        if (!read_clock_metadata(parent.parent_path().parent_path(), clock, required, errors))
            return false;
    }
    try {
        std::unique_ptr<TransactionScope> scope;
        std::filesystem::path scoped_save_dir;
        std::string scoped_member;
        const bool has_lod0 = std::any_of(records.begin(), records.end(), [](const auto& record) {
            return record.lod_level == 0;
        });
        const bool world_region =
            SnapshotMemberForRegionFile(region_file, scoped_save_dir, scoped_member);
        // Far-only records bypass TransactionScope, but still belong to the
        // same world and must never recreate a missing generation marker.
        if (!has_lod0 && world_region && !SaveTransaction::active_for(scoped_save_dir)) {
            SaveFormat format;
            if (!read_save_format(scoped_save_dir, format, errors))
                return false;
        }
        if (has_lod0 && world_region) {
            scope = std::make_unique<TransactionScope>(
                scoped_save_dir, std::vector<std::string>{scoped_member}, errors);
            if (!scope->ok())
                return false;
        }
        std::vector<RegionRecord> raw_records;
        if (!ReadRegionFile(region_file, raw_records, errors, {}, true))
            return false;

        std::map<std::pair<std::uint8_t, std::uint64_t>, std::size_t> record_index;
        for (std::size_t i = 0; i < raw_records.size(); ++i) {
            record_index[{raw_records[i].lod_level, raw_records[i].id}] = i;
        }

        bool changed = raw_records.empty() ||
                       !std::is_sorted(raw_records.begin(),
                                       raw_records.end(),
                                       [](const RegionRecord& lhs, const RegionRecord& rhs) {
                                           return std::pair{lhs.lod_level, lhs.id} <
                                                  std::pair{rhs.lod_level, rhs.id};
                                       });
        for (const ContainerRecord& record : records) {
            RegionRecord raw;
            raw.id = record.id;
            raw.lod_level = record.lod_level;
            raw.flags = record.flags;
            if (FormatGate{}.stable() && record.lod_level != 0) {
                const auto error = CheckFarPayload(SaveFormatRegistry{}, raw, record.payload);
                if (!error.empty()) {
                    AddError(errors, error);
                    return false;
                }
            }
            if (!CompressPayload(record.payload, raw, errors, SaveWork().bytes_compressed)) {
                return false;
            }
            const auto existing = record_index.find({raw.lod_level, raw.id});
            if (existing != record_index.end()) {
                changed = changed ||
                          ChunkRecordKeyOf(raw_records[existing->second]) != ChunkRecordKeyOf(raw);
                raw_records[existing->second] = std::move(raw);
            } else {
                changed = true;
                record_index[{raw.lod_level, raw.id}] = raw_records.size();
                raw_records.push_back(std::move(raw));
            }
        }

        if (!AdmitRegionWrite(raw_records, errors))
            return false;
        if (!changed) {
            ReclaimAbandonedStaging(region_staging_path(region_file), true);
            return !scope || scope->commit(errors);
        }
        if (world_region && !EnsureStandaloneManifest(scoped_save_dir, errors))
            return false;
        return WriteRegionFile(region_file, raw_records, errors) &&
               (!scope || scope->commit(errors));
    } catch (const std::exception& e) {
        AddError(errors, std::string("failed to upsert region records: ") + e.what());
        return false;
    }
}

namespace {
std::atomic<std::uint64_t>& DecodeCounter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}
} // namespace

namespace detail {
std::uint64_t decode_count_for_testing() {
    return DecodeCounter().load(std::memory_order_acquire);
}
} // namespace detail

std::uint64_t WorldSaveService::record_compression_count_for_testing() {
    return RecordCompressionCounter().load(std::memory_order_relaxed);
}

std::uint64_t WorldSaveService::chunk_record_decode_count_for_testing() {
    return ChunkRecordDecodeCounter().load(std::memory_order_acquire);
}

std::uint64_t WorldSaveService::publication_revision() noexcept {
    return PublicationRevision().load(std::memory_order_relaxed);
}

SaveWorkCounts WorldSaveService::work_counts() {
    return SaveWork();
}

std::uint64_t WorldSaveService::region_fingerprint_count_for_testing() {
    return RegionFingerprintCounter().load(std::memory_order_acquire);
}

std::uint64_t WorldSaveService::region_read_count_for_testing() {
    return RegionReadCounter().load(std::memory_order_relaxed);
}

std::size_t WorldSaveService::pending_chunk_admission_count_for_testing() {
    const auto& pending = PendingChunkAdmissions();
    return pending ? pending->size() : 0;
}

std::size_t WorldSaveService::pending_chunk_admission_bytes_for_testing() {
    const auto& pending = PendingChunkAdmissions();
    return pending ? pending->bytes() : 0;
}

void WorldSaveService::set_pending_chunk_admission_byte_limit_for_testing(std::size_t bytes) {
    PendingChunkAdmissionByteLimit().store(bytes, std::memory_order_relaxed);
}

bool WorldSaveService::audit_admitted_chunk_records_for_testing(
    const std::filesystem::path& region_file, AdmittedChunkRecordAudit& audit) {
    audit = {};
    std::vector<RegionRecord> records;
    std::vector<std::string> errors;
    if (!ReadRegionFile(region_file, records, &errors))
        return false;
    for (const RegionRecord& record : records) {
        if (record.lod_level != 0)
            continue;
        ++audit.records;
        const auto admitted = AdmittedChunkRecordCache().find(ChunkRecordKeyOf(record));
        bool water_valid = false;
        const auto chunk =
            DecodeChunkRecord(record, region_file, &errors, nullptr, false, &water_valid);
        if (!admitted)
            continue;
        ++audit.admitted;
        if (!chunk) {
            ++audit.mismatched;
            continue;
        }
        const ChunkRecordFacts decoded = DecodedChunkRecordFacts(*chunk);
        if (admitted->coords != decoded.coords || admitted->lattice_ok != decoded.lattice_ok ||
            admitted->loaded_or_edited != decoded.loaded_or_edited ||
            admitted->terrain_lattice != decoded.terrain_lattice ||
            admitted->strict_water != water_valid || admitted->water_owned != decoded.water_owned)
            ++audit.mismatched;
    }
    return true;
}

bool WorldSaveService::durable_flush_directory(const std::filesystem::path& directory,
                                               std::vector<std::string>* errors) {
#if defined(_WIN32)
    // Windows has no supported FlushFileBuffers operation on an ordinary directory
    // handle. Protected publications flush the bound published file after linking;
    // other replacements use write-through moves. Undo bytes are flushed first. Native power-loss
    // qualification remains a separate requirement for each supported filesystem/storage stack.
    (void)directory;
    (void)errors;
    return true;
#else
    if (detail::DirectoryFlushBatch::defer(directory))
        return true;
    const auto observation_revision = snapshot_observation_revision();
    ++DurabilityCounters().directory_flushes;
    int flags = O_RDONLY;
#if defined(O_DIRECTORY)
    flags |= O_DIRECTORY;
#endif
    const int fd = ::open(directory.c_str(), flags);
    if (fd < 0) {
        const int error = errno;
        AddError(errors,
                 "failed to open directory for durable flush: " +
                     Filesystem::GenericUtf8PathString(directory) + ": " +
                     PosixErrorMessage(error));
        return false;
    }
    while (SyncSavedFile(fd) != 0) {
        if (errno == EINTR)
            continue;
        const int error = errno;
        ::close(fd);
        AddError(errors,
                 "directory flush failed: " + Filesystem::GenericUtf8PathString(directory) + ": " +
                     PosixErrorMessage(error));
        return false;
    }
    if (::close(fd) != 0) {
        const int error = errno;
        AddError(errors,
                 "directory close failed: " + Filesystem::GenericUtf8PathString(directory) + ": " +
                     PosixErrorMessage(error));
        return false;
    }
    if (auto* batch = detail::AncestorFlushBatch::current())
        batch->remember(directory, observation_revision);
    return true;
#endif
}

bool WorldSaveService::durable_write_file(const std::filesystem::path& destination,
                                          const std::string& bytes,
                                          std::vector<std::string>* errors,
                                          const std::filesystem::path& staging,
                                          ArtifactIdentity* published_identity) {
    std::filesystem::path temp;
    if (!WriteDurableRegionTemp(staging.empty() ? destination : staging,
                                bytes,
                                temp,
                                errors,
                                nullptr,
                                published_identity))
        return false;
    if (!CreatePayloadDirectory(destination, errors)) {
        RemoveTemporaryFile(temp);
        return false;
    }
    if (!ReplaceMember(temp, destination, errors)) {
        RemoveTemporaryFile(temp);
        return false;
    }
    return true;
}

bool WorldSaveService::append_journal_record(const std::filesystem::path& path,
                                             const std::string& record,
                                             ArtifactIdentity& expected,
                                             std::vector<std::string>* errors,
                                             std::size_t rollback_reserve,
                                             detail::NamespaceFlushObservation* observation,
                                             std::array<std::uint64_t, 8>* version,
                                             const std::string* expected_bytes) {
    ++DurabilityCounters().journal_appends;
    const SaveOwnership ownership;
    const auto expected_version = version ? *version : SavedInputFile::Version{};
    if (version)
        *version = {};
    if (observation)
        *observation = {};
    if (record.empty() || record.back() != '\n' || rollback_reserve > kMaxSnapshotIndexBytes ||
        record.size() > kMaxSnapshotIndexBytes - rollback_reserve ||
        (expected_bytes && expected_bytes->size() > kMaxSnapshotIndexBytes) ||
        (expected_version != SavedInputFile::Version{} && !expected_bytes)) {
        AddError(errors, "invalid snapshot journal record");
        return false;
    }
    if (expected == ArtifactIdentity{}) {
        // The initial header has no published prefix to fall back to. Stage it
        // in neutral root staging and publish only the complete, flushed file.
        std::filesystem::path temporary;
        ArtifactIdentity identity{};
        if (!prepare_restoration(path.parent_path().parent_path() / path.filename(),
                                 record,
                                 temporary,
                                 identity,
                                 errors))
            return false;
        report_snapshot_step("crash-control-staged", temporary);
        ArtifactIdentity staging_directory{};
        bool missing = false;
        if (!artifact_identity(temporary.parent_path(), staging_directory, missing, true) ||
            missing)
            return false;
        const BoundPublicationStage stage{
            .directory = temporary.parent_path(),
            .name = temporary.filename(),
            .directory_identity = staging_directory,
            .report = +[](const char* step, const std::filesystem::path& target) {
                report_snapshot_step(std::string_view(step) == "publication-quarantined"
                                         ? "crash-control-bound"
                                         : step,
                                     target);
            }};
        expected = identity;
        bool installed = false;
        {
            const auto publication = LockPublication(path);
            StagingFile source(temporary, StagingFile::Mode::Inspect);
            StagingIdentity actual{};
            installed = source.identity(actual) &&
                        std::equal(identity.begin(), identity.end(), actual.begin()) &&
                        source.publish_bound(path, &stage);
        }
        if (!installed) {
            AddError(errors, "cannot publish initial snapshot journal");
            return false;
        }
        const bool flushed = durable_flush_directory(path.parent_path(), errors) &&
                             durable_flush_directory(temporary.parent_path(), errors);
        if (flushed)
            report_snapshot_step("crash-control-published", path);
        return flushed;
    }
    const auto publish = LockPublication(path);
    // Fixed 64 KiB tail buffer; both existing bytes and appends share the 16 MiB bound.
    std::array<char, 65536> tail{};
#if defined(_WIN32)
    const HANDLE file = ::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                      GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ,
                                      nullptr,
                                      OPEN_EXISTING,
                                      // Both body and delimiter retain explicit flush barriers.
                                      FILE_FLAG_OPEN_REPARSE_POINT,
                                      nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        AddError(errors, "cannot open owned snapshot journal");
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER length{};
    bool ok =
        ::GetFileInformationByHandle(file, &info) &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
        ::GetFileSizeEx(file, &length) && length.QuadPart >= 0;
    const ArtifactIdentity actual{
        info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    ok = ok && (actual[1] != 0 || actual[2] != 0) && actual == expected;
    const auto size =
        ok ? static_cast<std::uint64_t>(length.QuadPart) : kMaxSnapshotIndexBytes + 1ull;
    const auto seek = [&](std::uint64_t offset) {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        return ::SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != 0;
    };
    const auto read_tail = [&](std::uint64_t offset, std::size_t count) {
        DWORD received = 0;
        return seek(offset) &&
               ::ReadFile(file, tail.data(), static_cast<DWORD>(count), &received, nullptr) &&
               received == count;
    };
    const auto truncate_tail = [&](std::uint64_t offset) {
        return seek(offset) && ::SetEndOfFile(file);
    };
    const auto write_bytes = [&](const char* bytes, std::size_t count) {
        std::size_t offset = 0;
        while (offset < count) {
            DWORD written = 0;
            const auto requested = static_cast<DWORD>(std::min<std::size_t>(65536, count - offset));
            if (!::WriteFile(file, bytes + offset, requested, &written, nullptr) || written == 0)
                return false;
            offset += written;
        }
        return true;
    };
    const auto flush = [&]() {
        ++DurabilityCounters().journal_file_flushes;
        return Detail::FlushSavedFile(file);
    };
    const auto close = [&]() {
        return ::CloseHandle(file) != 0;
    };
#else
    const int file = ::open(path.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (file < 0) {
        AddError(errors, "cannot open owned snapshot journal");
        return false;
    }
    struct stat info {};
    bool ok =
        ::fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0 && info.st_ino != 0;
    const ArtifactIdentity actual{
        static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0};
    ok = ok && actual == expected;
    const auto size = ok ? static_cast<std::uint64_t>(info.st_size) : kMaxSnapshotIndexBytes + 1ull;
    const auto read_tail = [&](std::uint64_t offset, std::size_t count) {
        std::size_t received = 0;
        while (received < count) {
            const auto result = ::pread(file,
                                        tail.data() + received,
                                        count - received,
                                        static_cast<off_t>(offset + received));
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                return false;
            received += static_cast<std::size_t>(result);
        }
        return true;
    };
    const auto truncate_tail = [&](std::uint64_t offset) {
        return ::ftruncate(file, static_cast<off_t>(offset)) == 0;
    };
    const auto seek = [&](std::uint64_t offset) {
        return ::lseek(file, static_cast<off_t>(offset), SEEK_SET) >= 0;
    };
    const auto write_bytes = [&](const char* bytes, std::size_t count) {
        std::size_t offset = 0;
        while (offset < count) {
            const auto written =
                ::write(file, bytes + offset, std::min<std::size_t>(65536, count - offset));
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return false;
            offset += static_cast<std::size_t>(written);
        }
        return true;
    };
    const auto flush = [&]() {
        ++DurabilityCounters().file_flushes;
        ++DurabilityCounters().journal_file_flushes;
        int result = -1;
        do {
            result = SyncSavedFile(file);
        } while (result != 0 && errno == EINTR);
        return result == 0;
    };
    const auto close = [&]() {
        return ::close(file) == 0;
    };
#endif
    const auto report = [&](const char* step) {
        try {
            report_snapshot_step(step, path);
        } catch (...) {
            close();
            throw;
        }
    };
    if (ok && expected_version != SavedInputFile::Version{}) {
        SavedInputFile::Version current{};
        ok = SavedInputFile::native_version(file, current) && current == expected_version;
    }
    ok = ok && size <= kMaxSnapshotIndexBytes;
    // Metadata can remain identical across an immediate same-size rewrite on
    // ext4, tmpfs or NTFS. Compare every cached byte on this writable handle;
    // the fixed 64 KiB buffer and 16 MiB control limit bound work and storage.
    if (expected_bytes) {
        ok = ok && size == expected_bytes->size();
        for (std::size_t offset = 0; ok && offset < expected_bytes->size();) {
            const auto count = std::min(tail.size(), expected_bytes->size() - offset);
            ok = read_tail(offset, count) &&
                 std::memcmp(tail.data(), expected_bytes->data() + offset, count) == 0;
            offset += count;
        }
    }
    std::uint64_t published = 0;
    if (ok && size != 0) {
        ok = read_tail(size - 1, 1);
        if (ok && tail.front() == '\n')
            published = size;
    }
    for (std::uint64_t end = size; ok && end != 0 && published == 0;) {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(end, tail.size()));
        const auto begin = end - count;
        ok = read_tail(begin, count);
        if (ok) {
            for (auto position = count; position != 0; --position) {
                if (tail[position - 1] == '\n') {
                    published = begin + position;
                    break;
                }
            }
        }
        end = begin;
    }
    // Never append past an unpublished tail, including during interrupted rollback.
    ok = ok && published != 0 && rollback_reserve <= kMaxSnapshotIndexBytes - published &&
         record.size() <= kMaxSnapshotIndexBytes - published - rollback_reserve;
    if (ok && published != size) {
        ok = truncate_tail(published);
        if (ok)
            report("crash-record-tail-truncated");
    }
    ok = ok && seek(published);
    // A batch contains the same single-entry lines as separate appends. Before
    // any dependent mutation, one flush makes the entire batch durable. A torn
    // append exposes only complete prefix lines and an ignored partial tail.
    const bool batch = record.find('\n') != record.size() - 1;
    if (batch) {
        ok = ok && write_bytes(record.data(), record.size()) && flush();
        if (ok)
            report("crash-record-body-flushed");
    } else {
        // Receipt/recovery callers retain their delimiter publication barrier.
        ok = ok && write_bytes(record.data(), record.size() - 1) && flush();
        if (ok)
            report("crash-record-body-flushed");
        ok = ok && write_bytes("\n", 1) && flush();
    }
    detail::NamespaceFlushObservation completed_flush{};
    if (ok && observation) {
        completed_flush.succeeded = true;
#if defined(_WIN32)
        // Query the SAME verified handle as FlushFileBuffers above. A local GUID
        // excludes remote NTFS reports and survives drive-letter remounts.
        completed_flush.stable_volume = detail::VolumeIdentityFromHandle(file);
        // The filesystem name has its own fixed bound, independent of volume labels.
        std::array<wchar_t, 64> filesystem_name{};
        DWORD serial = 0;
        if (completed_flush.stable_volume.known() &&
            ::GetVolumeInformationByHandleW(file,
                                            nullptr,
                                            0,
                                            &serial,
                                            nullptr,
                                            nullptr,
                                            filesystem_name.data(),
                                            static_cast<DWORD>(filesystem_name.size())) &&
            serial == actual.front()) {
            completed_flush.volume_known = true;
            completed_flush.volume = serial;
            completed_flush.ntfs = std::wstring_view(filesystem_name.data()) == L"NTFS";
        }
#else
        completed_flush.volume_known = true;
        completed_flush.volume = actual.front();
        completed_flush.stable_volume = {.words = {actual.front(), 1}};
#endif
    }
    SavedInputFile::Version appended_version{};
#if defined(_WIN32)
    // Last-write times can settle at the last writer close. Bind a non-writing
    // handle to the same object first, then query it after that close, never by path.
    const HANDLE version_file =
        ok && version ? ::ReOpenFile(file,
                                     FILE_READ_ATTRIBUTES,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     FILE_FLAG_OPEN_REPARSE_POINT)
                      : INVALID_HANDLE_VALUE;
#else
    if (ok && version && !SavedInputFile::native_version(file, appended_version))
        appended_version = {};
#endif
    const bool closed = close();
#if defined(_WIN32)
    if (version_file != INVALID_HANDLE_VALUE) {
        if (ok && closed && !SavedInputFile::native_version(version_file, appended_version))
            appended_version = {};
        if (!::CloseHandle(version_file))
            appended_version = {};
    }
#endif
    if (!ok || !closed) {
        AddError(errors, "snapshot journal append failed or exceeded control byte limit");
        return false;
    }
    report_snapshot_step("crash-record-published", path);
    if (observation)
        *observation = completed_flush;
    if (version)
        *version = appended_version;
    return true;
}

bool WorldSaveService::truncate_journal_tail(const std::filesystem::path& path,
                                             const ArtifactIdentity& expected,
                                             std::uint64_t expected_size,
                                             std::uint64_t keep,
                                             std::vector<std::string>* errors) {
    const SaveOwnership ownership;
    if (keep == 0 || keep >= expected_size || expected_size > kMaxSnapshotIndexBytes) {
        AddError(errors, "invalid snapshot journal truncation");
        return false;
    }
    const auto publish = LockPublication(path);
#if defined(_WIN32)
    const HANDLE file = ::CreateFileW(path.c_str(),
                                      GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                                      nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        AddError(errors, "cannot open owned snapshot journal");
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER length{};
    bool ok =
        ::GetFileInformationByHandle(file, &info) &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
        ::GetFileSizeEx(file, &length) && length.QuadPart >= 0;
    const ArtifactIdentity actual{
        info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    ok = ok && (actual[1] != 0 || actual[2] != 0) && actual == expected &&
         static_cast<std::uint64_t>(length.QuadPart) == expected_size;
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(keep);
    ok = ok && ::SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != 0 &&
         ::SetEndOfFile(file) != 0 && ::FlushFileBuffers(file) != 0;
    const bool closed = ::CloseHandle(file) != 0;
#else
    const int file = ::open(path.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (file < 0) {
        AddError(errors, "cannot open owned snapshot journal");
        return false;
    }
    struct stat info {};
    bool ok =
        ::fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0 && info.st_ino != 0;
    const ArtifactIdentity actual{
        static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0};
    ok = ok && actual == expected && static_cast<std::uint64_t>(info.st_size) == expected_size;
    ok = ok && ::ftruncate(file, static_cast<off_t>(keep)) == 0;
    if (ok) {
        int result = -1;
        do {
            result = ::fsync(file);
        } while (result != 0 && errno == EINTR);
        ok = result == 0;
    }
    const bool closed = ::close(file) == 0;
#endif
    if (!ok || !closed) {
        AddError(errors, "cannot discard torn snapshot journal batch");
        return false;
    }
    report_snapshot_step("crash-record-tail-truncated", path);
    return true;
}

bool WorldSaveService::artifact_identity(const std::filesystem::path& path,
                                         ArtifactIdentity& result,
                                         bool& missing,
                                         bool directory,
                                         unsigned max_links,
                                         detail::StableVolumeIdentity* stable_volume) {
    result = {};
    if (stable_volume)
        *stable_volume = {};
    missing = false;
    StagingFile bound(path, directory ? StagingFile::Mode::Directory : StagingFile::Mode::Inspect);
    StagingIdentity identity{};
    if (bound.identity(identity, directory, max_links)) {
        std::copy_n(identity.begin(), result.size(), result.begin());
        if (stable_volume)
            *stable_volume = bound.stable_volume();
        return true;
    }
    std::error_code error;
    const auto status = PublicationFilesystem::symlink_status(path, error);
    missing = error == std::errc::no_such_file_or_directory ||
              (!error && !PublicationFilesystem::exists(status));
    return missing;
}

bool WorldSaveService::artifact_version(const std::filesystem::path& path,
                                        std::array<std::uint64_t, 8>& version,
                                        bool& missing) {
    version = {};
    missing = false;
    const StagingFile bound(path, StagingFile::Mode::ReadVersion);
    if (bound.version(version))
        return true;
    std::error_code error;
    const auto status = PublicationFilesystem::symlink_status(path, error);
    missing = error == std::errc::no_such_file_or_directory ||
              (!error && !PublicationFilesystem::exists(status));
    return missing;
}

bool WorldSaveService::retain_owned_directory(const std::filesystem::path& source,
                                              const std::filesystem::path& destination,
                                              const ArtifactIdentity& expected,
                                              const ArtifactIdentity& expected_parent,
                                              std::vector<std::string>* errors) {
    const SaveOwnership ownership;
    const auto publish = LockPublication(source);
    const auto name = destination.filename();
    // Receipt carrier components bound this sibling name to at most 128 units.
    if (source.parent_path() != destination.parent_path() || name.empty() ||
        name.native().size() > 128 || name == "." || name == "..")
        return false;
#if defined(_WIN32)
    const auto open_directory = [](const std::filesystem::path& path, DWORD access) {
        return ::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                             access | FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr,
                             OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                             nullptr);
    };
    // Data access activates denied delete sharing; write sharing above permits
    // the retained journal's child-directory rename beneath this parent.
    const Filesystem::NativeFileOwner parent(
        open_directory(source.parent_path(), FILE_LIST_DIRECTORY));
    if (parent.get() == INVALID_HANDLE_VALUE) {
        AddError(errors,
                 "cannot open retained journal parent: " + WindowsErrorMessage(::GetLastError()));
        return false;
    }
    const auto matches = [](HANDLE file, const ArtifactIdentity& identity) {
        BY_HANDLE_FILE_INFORMATION info{};
        return file != INVALID_HANDLE_VALUE && ::GetFileType(file) == FILE_TYPE_DISK &&
               ::GetFileInformationByHandle(file, &info) &&
               (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
               (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
               ArtifactIdentity{
                   info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow} == identity;
    };
    if (!matches(parent.get(), expected_parent))
        return false;
    const Filesystem::NativeFileOwner directory(
        open_directory(Detail::WindowsPublicationPath(parent.get()) / source.filename(), DELETE));
    if (directory.get() == INVALID_HANDLE_VALUE) {
        AddError(errors,
                 "cannot open retained journal directory: " +
                     WindowsErrorMessage(::GetLastError()));
        return false;
    }
    if (!matches(directory.get(), expected))
        return false;
    report_snapshot_step("retained-journal-parent-bound", source);
    // Win32 FileRenameInfo requires a fully qualified destination with a null
    // RootDirectory. Use the pinned parent's handle path, never the process CWD
    // (which may be on another drive). The parent denies deletion until rename.
    const auto target = Detail::WindowsPublicationPath(parent.get()) / name;
    if (target.native().size() > 32767)
        return false;
    // Bounded by the extended Win32 path limit; check before allocating/copying.
    const auto name_bytes = target.native().size() * sizeof(wchar_t);
    // FileNameLength excludes the null, but Win32 consumes the terminated name
    // within the supplied record buffer, unlike the native counted-string API.
    const auto record_bytes = offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
    std::vector<std::byte> storage(std::max(sizeof(FILE_RENAME_INFO), record_bytes));
    auto* rename_info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename_info->ReplaceIfExists = FALSE;
    rename_info->RootDirectory = nullptr;
    rename_info->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(rename_info->FileName, target.c_str(), name_bytes + sizeof(wchar_t));
    if (!::SetFileInformationByHandle(
            directory.get(), FileRenameInfo, rename_info, static_cast<DWORD>(record_bytes))) {
        const auto failure = ::GetLastError();
        AddError(errors,
                 "cannot rename retained journal directory: " + WindowsErrorMessage(failure));
        return false;
    }
#else
    const Filesystem::NativeFileOwner parent(
        ::open(source.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const Filesystem::NativeFileOwner directory(::openat(
        parent.get(), source.filename().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const auto matches = [](int file, const ArtifactIdentity& identity) {
        struct stat info {};
        return file >= 0 && ::fstat(file, &info) == 0 && S_ISDIR(info.st_mode) &&
               ArtifactIdentity{static_cast<std::uint64_t>(info.st_dev),
                                static_cast<std::uint64_t>(info.st_ino),
                                0} == identity;
    };
    if (!matches(parent.get(), expected_parent) || !matches(directory.get(), expected) ||
        Detail::RenameWithoutReplacement(
            parent.get(), source.filename().c_str(), parent.get(), name.c_str()) != 0)
        return false;
    // The destination is the inventoried quarantine. Check the moved entry
    // before admitting a writer; a substituted entry is restored, never unlinked.
    struct stat moved {};
    if (::fstatat(parent.get(), name.c_str(), &moved, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISDIR(moved.st_mode) ||
        ArtifactIdentity{static_cast<std::uint64_t>(moved.st_dev),
                         static_cast<std::uint64_t>(moved.st_ino),
                         0} != expected) {
        (void)Detail::RenameWithoutReplacement(
            parent.get(), name.c_str(), parent.get(), source.filename().c_str());
        return false;
    }
    ++DurabilityCounters().directory_flushes;
    int flushed = 0;
    do {
        flushed = SyncSavedFile(parent.get());
    } while (flushed != 0 && errno == EINTR);
    if (flushed != 0) {
        AddError(errors, "cannot flush retained journal parent");
        return false;
    }
#endif
    (void)errors;
    PublicationRevision().fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool WorldSaveService::remove_owned_entry(const std::filesystem::path& path,
                                          const ArtifactIdentity& expected,
                                          std::vector<std::string>* errors,
                                          bool directory,
                                          const BoundPublicationStage* stage,
                                          const detail::StableVolumeIdentity* stable_volume) {
#if defined(_WIN32)
    if (stable_volume && !stable_volume->known()) {
        AddError(errors, "snapshot artifact stable volume unknown");
        return false;
    }
#endif
    const SaveOwnership ownership;
    const auto publish = LockPublication(path);
    PublicationRevision().fetch_add(1, std::memory_order_relaxed);
    StagingFile bound(path, directory ? StagingFile::Mode::Directory : StagingFile::Mode::Inspect);
    StagingIdentity identity{};
    if (!bound.identity(identity, directory, std::numeric_limits<unsigned>::max()) ||
        !std::equal(expected.begin(), expected.end(), identity.begin()) ||
        (stable_volume && stable_volume->known() && bound.stable_volume() != *stable_volume) ||
        !bound.remove_bound(directory, stage, stable_volume)) {
        AddError(errors,
                 "snapshot artifact ownership changed: " + Filesystem::GenericUtf8PathString(path));
        return false;
    }
    const bool flushed = durable_flush_directory(path.parent_path(), errors) &&
                         (!stage || stage->directory == path.parent_path() ||
                          durable_flush_directory(stage->directory, errors));
    if (flushed)
        report_snapshot_step("crash-artifact-removed", path);
    return flushed;
}

bool WorldSaveService::prepare_restoration(const std::filesystem::path& staging,
                                           const std::string& bytes,
                                           std::filesystem::path& temp,
                                           ArtifactIdentity& identity,
                                           std::vector<std::string>* errors) {
    return WriteDurableRegionTemp(staging, bytes, temp, errors, nullptr, &identity);
}

bool WorldSaveService::publish_restoration(const std::filesystem::path& temp,
                                           const std::filesystem::path& destination,
                                           const ArtifactIdentity& expected,
                                           const ArtifactIdentity& incoming,
                                           std::vector<std::string>* errors,
                                           const BoundPublicationStage* source_stage,
                                           const BoundPublicationStage* retired_stage,
                                           const detail::StableVolumeIdentity* retired_volume) {
    const SaveOwnership ownership;
    report_snapshot_step("before-replace", destination);
    PublicationRevision().fetch_add(1, std::memory_order_relaxed);
    {
        const auto publication = LockPublication(destination);
        if (!PublishProtectedMember(temp,
                                    destination,
                                    expected,
                                    incoming,
                                    errors,
                                    source_stage,
                                    retired_stage,
                                    retired_volume))
            return false;
    }
    if (!complete_restoration(destination,
                              incoming,
                              {destination.parent_path(),
                               temp.parent_path(),
                               source_stage ? source_stage->directory : std::filesystem::path{},
                               retired_stage ? retired_stage->directory : std::filesystem::path{}},
                              errors))
        return false;
    report_snapshot_step("after-replace", destination);
    return true;
}

bool WorldSaveService::complete_restoration(const std::filesystem::path& destination,
                                            const ArtifactIdentity& expected,
                                            const std::array<std::filesystem::path, 4>& parents,
                                            std::vector<std::string>* errors,
                                            unsigned max_links) {
    const SaveOwnership ownership;
    const auto publication = LockPublication(destination);
    struct Operations {
        StagingFile file;
        std::vector<std::string>* diagnostics;
        unsigned allowed_links;

        bool bind(const ArtifactIdentity& identity) {
            file.open(StagingFile::Mode::Complete);
            StagingIdentity actual{};
            return identity != ArtifactIdentity{} && file.identity(actual, false, allowed_links) &&
                   std::equal(identity.begin(), identity.end(), actual.begin());
        }
        bool flush_file() const {
            return file.flush();
        }
        bool close_file() {
            return file.close();
        }
        bool flush_parent(const std::filesystem::path& parent) const {
            return WorldSaveService::durable_flush_directory(parent, diagnostics);
        }
    } operations{StagingFile(destination, StagingFile::Mode::Deferred), errors, max_links};
#if defined(_WIN32)
    constexpr bool flush_file = true;
#else
    constexpr bool flush_file = false;
#endif
    if (!detail::CompleteRestoration<flush_file>(operations, expected, parents)) {
        AddError(errors,
                 "cannot complete owned snapshot restoration: " +
                     Filesystem::GenericUtf8PathString(destination));
        return false;
    }
    return true;
}

bool WorldSaveService::durable_remove(const std::filesystem::path& path,
                                      std::vector<std::string>* errors) {
    const SaveGuard guard;
    if (!SaveTransaction::prepare_publication(path, {}, errors))
        return false;
    const auto publish = LockPublication(path);
    if (!AllowPublication(path, true, errors))
        return false;
    ArtifactIdentity expected_identity{}, incoming_identity{};
    if (SaveTransaction::publication_identity(path, expected_identity, incoming_identity)) {
        report_snapshot_step("before-delete", path);
        PublicationRevision().fetch_add(1, std::memory_order_relaxed);
        if (!SaveTransaction::check_publication_target(path, errors))
            return false;
        if (ActiveFacts() != nullptr)
            ActiveFacts()->invalidate_presence_facts();
        const auto completed = SaveTransaction::complete_owned_removal(path, errors);
        if (!completed.has_value() || !*completed)
            return false;
        report_snapshot_step("after-delete", path);
        return true;
    }
    StagingFile retained(path, StagingFile::Mode::Inspect);
    StagingIdentity expected{};
    if (!retained.identity(expected)) {
        std::error_code error;
        const auto status = PublicationFilesystem::symlink_status(path, error);
        if (error == std::errc::no_such_file_or_directory ||
            (!error && !PublicationFilesystem::exists(status)))
            return true;
        AddError(errors,
                 "cannot bind removal identity: " + Filesystem::GenericUtf8PathString(path));
        return false;
    }
    report_snapshot_step("before-delete", path);
    PublicationRevision().fetch_add(1, std::memory_order_relaxed);
    if (!SaveTransaction::check_publication_target(path, errors))
        return false;
    if (ActiveFacts() != nullptr)
        ActiveFacts()->invalidate_presence_facts();
    // Windows dispositions target the verified handle; POSIX uses a retained-parent
    // quarantine and restores a substituted entry instead of unlinking it.
    BoundPublicationStage unused_stage, retired_stage;
    const auto* stage = SaveTransaction::publication_stages(path, unused_stage, retired_stage)
                            ? &retired_stage
                            : nullptr;
    if (!retained.remove(1, stage)) {
        AddError(errors, "cannot retire removed payload identity");
        return false;
    }
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    if (!durable_flush_directory(parent, errors) ||
        (stage && !durable_flush_directory(stage->directory, errors)))
        return false;
    report_snapshot_step("after-delete", path);
    return true;
}

bool WorldSaveService::member_digest(const std::filesystem::path& save_dir,
                                     std::string_view relative_path,
                                     MemberDigest& out,
                                     std::string& error) {
    return member_digest_cancellable(save_dir, relative_path, out, error, {});
}

bool WorldSaveService::member_digest_cancellable(const std::filesystem::path& save_dir,
                                                 std::string_view relative_path,
                                                 MemberDigest& out,
                                                 std::string& error,
                                                 const std::stop_token& stop) {
    out = MemberDigest{};
    try {
        if (!member_path_allowed(relative_path)) {
            error = "member path is not allowed";
            return false;
        }
        const std::string relative(relative_path);
        const std::filesystem::path path = save_dir / relative;
        std::vector<std::string> diagnostics;
        const auto first_error = [&diagnostics](const char* fallback) {
            return diagnostics.empty() ? std::string(fallback) : diagnostics.front();
        };

        if (relative == SimulationPendingState::kMember) {
            SimulationPendingState pending;
            return ReadPendingMember(save_dir, pending, out, error, stop);
        }
        if (relative.rfind("chunks/region/r.", 0) == 0) {
            int rx = 0;
            int rz = 0;
            if (!ParseRegionFileName(path, rx, rz)) {
                error = "unrecognised region file name";
                return false;
            }
            std::vector<RegionRecord> records;
            if (!ReadRegionFile(path, records, &diagnostics, {}, true)) {
                error = first_error("unreadable region file");
                return false;
            }
            return DigestRegionRecords(path, records, out, error);
        }

        std::uint64_t maximum = SavedInputLimits::kManifestBytes;
        if (relative.starts_with("far/"))
            maximum = World::kFsv1MaxFileBytes;
        else if (relative == "chunks/region/plant-entities.json" ||
                 relative == "chunks/region/plant-identities.json")
            maximum = SavedInputLimits::kPlantFileBytes;
        else if (relative == kSessionRosterPath)
            maximum = SessionRoster::MaxBytes();
        else if (relative == Luminumbra::Containers::kContainerStatePath)
            maximum = Luminumbra::Containers::kMaxPersistedBytes;
        else if (relative == Luminumbra::Persistence::kTraceFieldStatePath)
            maximum = Luminumbra::Persistence::kMaxTraceFieldBytes;
        else if (relative == Luminumbra::Persistence::kExploredAreaPath)
            maximum = Luminumbra::Persistence::kMaxExploredAreaBytes;
        else if (relative == Luminumbra::Persistence::kDiscoveredPlacesPath)
            maximum = Luminumbra::Persistence::kMaxDiscoveredPlacesBytes;
        else if (relative == Luminumbra::Persistence::kComponentStatePath)
            maximum = ComponentRegistry::kMaxBytes;
        else if (relative == "chunks/region/ground-objects.json")
            maximum = world::GroundObjectStore::kMaxFileBytes;
        else if (relative == world::FieldPageState::kRelativePath)
            maximum = world::FieldPageState::kMaxFileBytes;
        else if (relative == "chunks/region/active-regions.arl")
            maximum = world::ActiveRegionLedger::kMaxFileBytes;
        else if (relative == "aether_state.efs")
            maximum = luminumbra::fields::kEnergyReadRecordBytes;
        std::string member_bytes;
        {
            const SavedInputFile input(path);
            if (input.missing())
                return true;
            if (!input.read(member_bytes, maximum)) {
                error = "unreadable or oversized snapshot member";
                return false;
            }
        }
        nlohmann::json document;
        if (relative == "world_info.json" || relative == "chunks/region/world-manifest.json") {
            if (!SavedInputLimits::JsonDepthAllowed(member_bytes) ||
                !AdmitMetadataText(member_bytes)) {
                error = "snapshot JSON compatibility limit";
                return false;
            }
            document = nlohmann::json::parse(member_bytes, nullptr, false);
            if (document.is_discarded()) {
                error = "corrupt snapshot JSON";
                return false;
            }
        }
        if (relative.starts_with("far/")) {
            const auto key = World::ParseFarOverlayFileName(relative_path.substr(4));
            if (!key) {
                error = "invalid far overlay name";
                return false;
            }
            const auto decoded = World::DecodeFarOverlay(member_bytes, *key);
            if (decoded.error != World::FarOverlayError::None) {
                error = World::FarOverlayErrorName(decoded.error);
                return false;
            }
        } else if (relative == "world_info.json") {
            const std::string message = CheckMetadataValue(document);
            if (!message.empty()) {
                error = message;
                return false;
            }
            // The installed ledger may never be ahead of the metadata clock (load_world refuses
            // that pair), so a standalone metadata rewrite must not publish it.
            if (PublicationFilesystem::exists(active_regions_path(save_dir))) {
                world::ActiveRegionLedger ledger;
                world::WorldClock clock;
                if (load_active_regions(ledger, save_dir, &diagnostics) &&
                    Persistence::WorldClockAuthority::ReadMetadata(document, clock, error) &&
                    ledger.header_tick() > clock.tick()) {
                    error = world::ActiveRegionLedger::kCorruptMessage;
                    return false;
                }
            }
        } else if (relative == "chunks/region/world-manifest.json") {
            const std::string message = CheckManifestValue(document, member_bytes);
            if (!message.empty()) {
                error = message;
                return false;
            }
        } else if (relative == "chunks/region/plant-entities.json") {
            if (!ReadPlants(member_bytes, error)) {
                return false;
            }
        } else if (relative == kRetiredPlantPath) {
            error = "Corrupt plant authority: unsupported plant identity sidecar.";
            return false;
        } else if (relative == kSessionRosterPath) {
            const auto snapshot = ReadCreatures(member_bytes, error);
            if (!snapshot) {
                return false;
            }
            if (snapshot->empty()) {
                error = "Corrupt creature authority: empty creature member.";
                return false;
            }
        } else if (relative == Luminumbra::Containers::kContainerStatePath) {
            // Framing only: records are validated against the session's definition and item
            // tables when the world is opened, which the index digest cannot see.
            if (!Luminumbra::Containers::ValidateContainerMemberFraming(member_bytes, error))
                return false;
        } else if (relative == Luminumbra::Persistence::kTraceFieldStatePath) {
            if (!Luminumbra::Persistence::ValidateTraceFieldMemberFraming(member_bytes, error))
                return false;
        } else if (relative == Luminumbra::Persistence::kExploredAreaPath) {
            world::ExploredAreaRecord explored;
            if (!Luminumbra::Persistence::DecodeExploredAreas(
                    member_bytes, WorldSaveService::kTerrainGenerationRevision, explored, error))
                return false;
        } else if (relative == Luminumbra::Persistence::kDiscoveredPlacesPath) {
            world::DiscoveredPlaces places;
            if (!Luminumbra::Persistence::DecodeDiscoveredPlaces(member_bytes, places, error))
                return false;
        } else if (relative == Luminumbra::Persistence::kComponentStatePath) {
            // Framing only: the session decides whether it knows these components.
            std::vector<ComponentBlock> components;
            if (member_bytes.empty()) {
                error = "Corrupt component state: empty member";
                return false;
            }
            if (!DecodeComponentBlocks(member_bytes, components, error)) {
                error = "Corrupt component state: " + error;
                return false;
            }
        } else if (relative == "chunks/region/ground-objects.json") {
            world::GroundObjectStore objects;
            const std::uint64_t no_id_limit = std::numeric_limits<std::uint64_t>::max();
            if (!world::GroundObjectStore::parse(member_bytes, no_id_limit, objects, error)) {
                return false;
            }
        } else if (relative == world::FieldPageState::kRelativePath) {
            world::FieldPageState pages;
            if (!world::FieldPageState::parse(member_bytes, pages, error)) {
                error = "Field pages load failed: " + error;
                return false;
            }
        } else if (relative == "aether_state.efs") {
            const auto& bytes = member_bytes;
            if (stop.stop_requested()) {
                error = "Saved-world validation cancelled.";
                return false;
            }
            if (!SavedInputFile(active_regions_path(save_dir)).missing()) {
                world::ActiveRegionLedger ledger;
                if (stop.stop_requested()) {
                    error = "Saved-world validation cancelled.";
                    return false;
                }
                if (bytes.empty() ||
                    !load_active_regions(ledger,
                                         save_dir,
                                         &diagnostics,
                                         world::WorldClock{0, world::WorldCalendar::Legacy()},
                                         stop) ||
                    !RegionalEnergyMatchesLedger(bytes, ledger)) {
                    error = kRegionalEnergyError;
                    return false;
                }
            } else {
                std::istringstream header(bytes);
                std::string magic;
                int channels = 0;
                // Bound channel allocation before invoking the legacy decoder. Indexed writers
                // emit canonical EFS1; lexical admission refuses duplicate pages/cells and junk.
                if (!(header >> magic >> channels) || magic != "EFS1" || channels < 1 ||
                    channels > luminumbra::fields::kEnergyRecordChannels) {
                    error = "corrupt energy field record";
                    return false;
                }
                std::string line;
                std::size_t pages = 0;
                std::getline(header, line);
                while (std::getline(header, line))
                    if (!line.empty() &&
                        ++pages > (64u * 1024u * 1024u) / (256u * sizeof(std::uint16_t) *
                                                           static_cast<std::size_t>(channels))) {
                        error = "corrupt energy field record: decoded size limit";
                        return false;
                    }
                luminumbra::fields::EnergyFieldState energy;
                if (!luminumbra::fields::EnergyFieldState::AdmitRecord(bytes, true) ||
                    !energy.DeserializeRecord(bytes, 0)) {
                    error = "corrupt energy field record";
                    return false;
                }
            }
        } else if (relative == "chunks/region/active-regions.arl") {
            world::ActiveRegionLedger ledger;
            if (!world::ActiveRegionLedger::decode(member_bytes, ledger, error)) {
                error = first_error(world::ActiveRegionLedger::kCorruptMessage);
                return false;
            }
            world::WorldClock clock;
            bool required = false;
            if (!read_clock_metadata(save_dir, clock, required, &diagnostics)) {
                error = first_error("corrupt world metadata");
                return false;
            }
            if (ledger.header_tick() > clock.tick()) {
                error = world::ActiveRegionLedger::kCorruptMessage;
                return false;
            }
        }

        out.bytes = member_bytes.size();
        out.fnv64 = fnv1a64_bytes(member_bytes.data(), member_bytes.size());
        out.present = true;
        return true;
    } catch (const std::exception& e) {
        out = MemberDigest{};
        error = e.what();
        return false;
    }
}

bool WorldSaveService::write_member_bytes(const std::filesystem::path& save_dir,
                                          std::string_view relative_path,
                                          const std::string& bytes,
                                          std::vector<std::string>* errors) {
    const SaveGuard guard;
    if (!member_path_allowed(relative_path)) {
        AddError(errors, "member path is not allowed: " + std::string(relative_path));
        return false;
    }
    const std::string relative(relative_path);
    if (SaveTransaction::active_for(save_dir) &&
        !SaveTransaction::check_publication_target(save_dir / relative, errors))
        return false;
    const bool pending = relative_path == SimulationPendingState::kMember;
    if (pending && bytes.size() > SimulationPendingState::kMaxFileBytes) {
        AddError(errors, "Oversized pending simulation state");
        return false;
    }
    const bool indexed = RequiresPendingIndex(save_dir, relative_path);
    // Include a byte-identical pending member in the dependency check too.
    TransactionScope scope(save_dir,
                           indexed ? std::vector<std::string>{relative}
                                   : std::vector<std::string>{},
                           errors,
                           indexed);
    if (!scope.ok())
        return false;
    const std::filesystem::path destination = save_dir / relative;
    ReclaimAbandonedStaging(scope.engaged() ? save_dir / destination.filename() : destination,
                            true);
    if (FileBytesEqual(destination, bytes))
        return scope.commit(errors);
    if (auto* transaction = SaveTransaction::active_for(save_dir);
        transaction && !transaction->protect({relative}, errors))
        return false;
    // Before registration, staging must be outside every strict save inventory.
    const auto staging = scope.engaged() ? save_dir / destination.filename() : destination;
    return durable_write_file(destination, bytes, errors, staging) && scope.commit(errors);
}

bool WorldSaveService::remove_member(const std::filesystem::path& save_dir,
                                     std::string_view relative_path,
                                     std::vector<std::string>* errors) {
    const SaveGuard guard;
    if (!member_path_allowed(relative_path)) {
        AddError(errors, "member path is not allowed: " + std::string(relative_path));
        return false;
    }
    const std::string relative(relative_path);
    if (SaveTransaction::active_for(save_dir) &&
        !SaveTransaction::check_publication_target(save_dir / relative, errors))
        return false;
    TransactionScope scope(
        save_dir, {relative}, errors, RequiresPendingIndex(save_dir, relative_path));
    if (!scope.ok())
        return false;
    return durable_remove(save_dir / relative, errors) && scope.commit(errors);
}

void WorldSaveService::set_interrupt_before_region_replace_for_testing(bool enabled) {
    InterruptBeforeRegionReplaceForTesting().store(enabled, std::memory_order_release);
}

namespace {
bool WriteFileDurably(const std::filesystem::path& destination,
                      const std::string& bytes,
                      const std::filesystem::path& staging,
                      std::vector<std::string>* errors,
                      FileIdentity* published_identity,
                      CreatedWorldArtifacts* artifacts) {
    // Callers hold SaveGuard and reclaim staging before reaching this helper.
    if (artifacts)
        artifacts->reserve_file(destination);
    std::filesystem::path temp_path;
    if (!WriteDurableRegionTemp(staging, bytes, temp_path, errors, artifacts)) {
        return false;
    }
    // Capture the exclusive staging file's identity before publication. Alias
    // rollback later checks this identity at replacement under SaveGuard.
    if (published_identity && !ReadFileIdentity(temp_path, *published_identity)) {
        RemoveTemporaryFile(temp_path, artifacts);
        AddError(errors, "cannot retain replacement identity");
        return false;
    }
    if (InterruptBeforeRegionReplaceForTesting().exchange(false, std::memory_order_acq_rel)) {
        RemoveTemporaryFile(temp_path, artifacts);
        AddError(errors,
                 "file replacement interrupted by test seam before replacing: " +
                     Filesystem::GenericUtf8PathString(destination));
        return false;
    }
    if (!artifacts && !CreatePayloadDirectory(destination, errors)) {
        RemoveTemporaryFile(temp_path, artifacts);
        return false;
    }
    if (!ReplaceMember(temp_path, destination, errors, artifacts)) {
        RemoveTemporaryFile(temp_path, artifacts);
        return false;
    }
    return true;
}
} // namespace

namespace {
bool StagingFile::replace(const std::filesystem::path& destination) {
    // Payload flush and close have completed. Replay publication must not report
    // a directory durability failure after the old artifact has been replaced.
    return ReplaceRegionFileAtomically(m_path, destination, nullptr, nullptr, this, false);
}
} // namespace

namespace {
constexpr std::uint64_t kPairTraceBytes = 96u * 1024u * 1024u;
constexpr std::size_t kPairHeaderBytes = 4096;
constexpr const char* kPairUndo = ".replay-pair.undo";
using PairIdentity = std::array<std::uint64_t, 3>;

bool ReservedPairName(const std::string& name, std::string_view reserved) {
    // Case-insensitive volumes exist on every platform (NTFS, APFS, exFAT).
    return name.size() == reserved.size() &&
           std::equal(name.begin(), name.end(), reserved.begin(), [](char left, char right) {
               return (left >= 'A' && left <= 'Z' ? static_cast<char>(left + ('a' - 'A')) : left) ==
                      right;
           });
}

bool ValidPairFilename(const std::filesystem::path& filename) {
    const auto name = Filesystem::GenericUtf8PathString(filename);
    // Use the same portable leaf contract before publication and during recovery.
    // Trailing dots/spaces can alias the journal name through Win32 normalization.
    return !name.empty() && name.find_first_of("/\\:") == std::string::npos &&
           name.find('\0') == std::string::npos && filename == filename.filename() &&
           name.back() != '.' && name.back() != ' ' && !ReservedPairName(name, kPairUndo) &&
           !ReservedPairName(name, ".replay-pair.lock");
}

struct PairDirectoryMutex {
#if defined(_WIN32)
    // Own the per-directory kernel object explicitly. A statically initialized
    // libstdc++ gthread mutex need not destroy a lazily allocated native handle.
    // This owner also closes it if allocation of the registry entry fails.
    Filesystem::NativeFileOwner mutex{::CreateMutexW(nullptr, FALSE, nullptr)};
#else
    std::recursive_timed_mutex mutex;
#endif
    bool active = false;
};

struct PairDirectoryLocks {
    std::mutex mutex;
    std::map<PairIdentity, std::weak_ptr<PairDirectoryMutex>> directories;
};

PairDirectoryLocks& DirectoryLocks() {
    static PairDirectoryLocks locks;
    return locks;
}

class PairDirectoryLock {
public:
    explicit PairDirectoryLock(const PairIdentity& identity)
        : m_identity(identity) {
        auto& locks = DirectoryLocks();
        {
            const std::lock_guard registry_lock(locks.mutex);
            const auto found = locks.directories.find(identity);
            if (found != locks.directories.end())
                m_mutex = found->second.lock();
            if (!m_mutex) {
                m_mutex = std::make_shared<PairDirectoryMutex>();
                locks.directories.insert_or_assign(identity, m_mutex);
            }
        }
        // Wait at most one second for another thread. Reentrant admission must
        // refuse immediately: waiting for our own guard would deadlock.
#if defined(_WIN32)
        const auto acquired = ::WaitForSingleObject(m_mutex->mutex.get(), 1000);
        if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED)
            return;
#else
        m_lock = std::unique_lock(m_mutex->mutex, std::defer_lock);
        if (!m_lock.try_lock_for(std::chrono::seconds(1)))
            return;
#endif
        if (m_mutex->active) {
            unlock();
            return;
        }
        m_mutex->active = true;
        m_admitted = true;
    }
    ~PairDirectoryLock() {
        if (m_admitted) {
            m_mutex->active = false;
            unlock();
        }
        // Keep registry storage bounded to directories with live guards/waiters.
        auto& locks = DirectoryLocks();
        const std::lock_guard registry_lock(locks.mutex);
        m_mutex.reset();
        const auto found = locks.directories.find(m_identity);
        if (found != locks.directories.end() && found->second.expired())
            locks.directories.erase(found);
    }
    [[nodiscard]] bool is_open() const {
        return m_admitted;
    }

private:
    void unlock() {
#if defined(_WIN32)
        ::ReleaseMutex(m_mutex->mutex.get());
#else
        m_lock.unlock();
#endif
    }

    PairIdentity m_identity;
    std::shared_ptr<PairDirectoryMutex> m_mutex;
#if !defined(_WIN32)
    std::unique_lock<std::recursive_timed_mutex> m_lock;
#endif
    bool m_admitted = false;
};

bool FlushPairDirectory(const std::filesystem::path& directory) {
#if defined(_WIN32)
    // Windows namespace operations below use MoveFileExW write-through.
    (void)directory;
    return true;
#else
    return FlushDirectoryEntry(directory, nullptr);
#endif
}

bool PairMember(const std::filesystem::path& path, PairIdentity& identity, std::string* bytes) {
    const SavedInputFile input(path);
    identity = {};
    if (input.missing()) {
        if (bytes)
            bytes->clear();
        return true;
    }
    SavedInputFile::Version before{}, after{};
    return input.identity(identity) && input.version(before) &&
           (!bytes || input.read(*bytes, kPairTraceBytes)) && input.version(after) &&
           before == after;
}

bool DecodePairIdentity(const nlohmann::json& value, PairIdentity& identity) {
    if (!value.is_array() || value.size() != identity.size())
        return false;
    for (std::size_t index = 0; index < identity.size(); ++index) {
        if (!value[index].is_number_unsigned())
            return false;
        identity[index] = value[index].get<std::uint64_t>();
    }
    return true;
}

bool RestorePairTrace(const std::filesystem::path& companion,
                      const std::string_view undo,
                      const PairIdentity& expected) {
    std::filesystem::path temporary;
    PairIdentity incoming{};
    if (!WorldSaveService::prepare_restoration(
            companion.parent_path() / ".output", std::string(undo), temporary, incoming, nullptr))
        return false;
    // Bound retirement to the trace this transaction installed. A substituted
    // occupant is preserved; an interrupted retirement is retryable from undo.
    try {
        // Retire only this companion name, including when other hard links
        // retain the incoming trace. Undo also recovers the resulting vacancy.
        const bool retired = expected == PairIdentity{} ||
                             WorldSaveService::remove_owned_entry(companion, expected, nullptr);
        const bool restored = retired && WorldSaveService::publish_restoration(
                                             temporary, companion, {}, incoming, nullptr);
        if (!restored)
            WorldSaveService::remove_owned_entry(temporary, incoming, nullptr);
        return restored;
    } catch (const std::exception&) {
        WorldSaveService::remove_owned_entry(temporary, incoming, nullptr);
        throw;
    }
}

// The journal has eight JSON fields: schema, replay, previous, incoming,
// old_trace, new_trace, undo_bytes and undo_checksum. The header (including its
// newline) is at most 4096 bytes, followed by at most 96 MiB of exact old trace
// bytes. No replay payload is copied or scanned for recovery.
bool RecoverReplayPair(const std::filesystem::path& directory) {
    const auto journal_path = directory / kPairUndo;
    StagingFile journal(journal_path, StagingFile::Mode::Inspect);
    StagingIdentity journal_identity{};
    if (!journal.identity(journal_identity))
        return StagingPathMissing(journal_path);
    std::string record;
    if (!journal.read_record(record, kPairTraceBytes + kPairHeaderBytes))
        return false;
    const auto separator = record.find('\n');
    if (separator == std::string::npos || separator >= kPairHeaderBytes ||
        record.size() - separator - 1 > kPairTraceBytes)
        return false;
    const auto header =
        nlohmann::json::parse(record.begin(),
                              record.begin() + static_cast<std::string::difference_type>(separator),
                              nullptr,
                              false);
    if (!header.is_object() || header.size() != 8 ||
        header.value("schema", std::string{}) != "luminumbra.replay_pair.v1" ||
        !header.contains("replay") || !header["replay"].is_string())
        return false;
    const auto name = header["replay"].get<std::string>();
    const auto filename = Filesystem::PathFromUtf8(name);
    if (!ValidPairFilename(filename))
        return false;
    PairIdentity previous{}, incoming{}, old_trace{}, new_trace{};
    if (!header.contains("previous") || !DecodePairIdentity(header["previous"], previous) ||
        !header.contains("incoming") || !DecodePairIdentity(header["incoming"], incoming) ||
        !header.contains("old_trace") || !DecodePairIdentity(header["old_trace"], old_trace) ||
        !header.contains("new_trace") || !DecodePairIdentity(header["new_trace"], new_trace) ||
        incoming == PairIdentity{} ||
        (old_trace == PairIdentity{} && separator + 1 != record.size()))
        return false;
    const std::string_view undo(record.data() + separator + 1, record.size() - separator - 1);
    if (!header.contains("undo_bytes") || !header["undo_bytes"].is_number_unsigned() ||
        header["undo_bytes"].get<std::uint64_t>() != undo.size() ||
        !header.contains("undo_checksum") || !header["undo_checksum"].is_number_unsigned() ||
        header["undo_checksum"].get<std::uint64_t>() != fnv1a64_bytes(undo.data(), undo.size()))
        return false;
    const auto replay = directory / filename;
    auto companion = replay;
    companion += ".regions.json";
    PairIdentity installed{}, trace_identity{};
    std::string trace_bytes;
    if (!PairMember(replay, installed, nullptr) ||
        !PairMember(companion, trace_identity, &trace_bytes))
        return false;
    if (installed == incoming) {
        // The replay rename is the commit point; the new trace preceded it.
        if (trace_identity != new_trace)
            return false;
    } else if (installed == previous) {
        // An unlinked old inode can be recycled for an unrelated occupant.
        // Its identity alone is insufficient; the durable undo binds its bytes.
        if (trace_identity == old_trace && trace_bytes != undo)
            return false;
        // Recovery may itself have been interrupted after restoring the bytes.
        // A missing companion reads as empty bytes, which only proves restoration
        // when an occupant actually exists (an empty old trace is still undone).
        const bool restored =
            old_trace != PairIdentity{} && trace_identity != PairIdentity{} && trace_bytes == undo;
        // This caller also retries a restoration through matching bytes. Repeat completion
        // before retiring its undo journal, including a prior post-publication flush failure.
        if (old_trace != PairIdentity{} && (trace_identity == old_trace || restored) &&
            !WorldSaveService::complete_restoration(companion,
                                                    trace_identity,
                                                    {directory, directory, {}, {}},
                                                    nullptr,
                                                    std::numeric_limits<unsigned>::max()))
            return false;
        if (trace_identity != old_trace && !restored) {
            if (trace_identity != new_trace && trace_identity != PairIdentity{})
                return false;
            if (old_trace == PairIdentity{}) {
                if (!WorldSaveService::remove_owned_entry(companion, new_trace, nullptr))
                    return false;
            } else {
                if (!RestorePairTrace(companion, undo, trace_identity))
                    return false;
            }
        }
    } else {
        return false; // Never overwrite an unrelated replay or companion.
    }
    // Keep undo until the chosen pair's namespace has reached stable storage.
    return FlushPairDirectory(directory) && journal.remove() && FlushPairDirectory(directory);
}
} // namespace

struct ReplayPairReadGuard::State {
    explicit State(const std::filesystem::path& replay) {
        directory = Filesystem::AbsolutePath(replay).parent_path();
#if defined(_WIN32)
        const Detail::WindowsPublicationHandle parent(
            ::CreateFileW(Filesystem::NativeFilePath(directory).c_str(),
                          FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS,
                          nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (parent.get() == INVALID_HANDLE_VALUE ||
            !::GetFileInformationByHandle(parent.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            return;
        thread_lock = std::make_unique<PairDirectoryLock>(
            PairIdentity{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow});
        if (!thread_lock->is_open())
            return;
        // Three 32-bit identity words bound the mutex name to fewer than 80
        // UTF-16 units. Directory aliases (including short names) share it.
        const auto name =
            L"Global\\Luminumbra.ReplayPair." + std::to_wstring(info.dwVolumeSerialNumber) + L"." +
            std::to_wstring(info.nFileIndexHigh) + L"." + std::to_wstring(info.nFileIndexLow);
        handle.emplace(::CreateMutexW(nullptr, FALSE, name.c_str()));
        if (!handle->get())
            return;
        const auto acquired = ::WaitForSingleObject(handle->get(), 0);
        locked = acquired == WAIT_OBJECT_0 || acquired == WAIT_ABANDONED;
        if (!locked)
            return;
#else
        // Lock the existing directory, so playback also works on read-only
        // media and there is no removable lock-file name to substitute.
        directory_file.emplace(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        const int descriptor = directory_file->get();
        struct stat info {};
        if (descriptor < 0 || ::fstat(descriptor, &info) != 0 || !S_ISDIR(info.st_mode))
            return;
        thread_lock = std::make_unique<PairDirectoryLock>(PairIdentity{
            static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0});
        if (!thread_lock->is_open() || ::flock(descriptor, LOCK_EX | LOCK_NB) != 0)
            return;
#endif
        try {
            ready = RecoverReplayPair(directory);
        } catch (const std::exception&) {
            ready = false;
        }
    }
    ~State() {
#if defined(_WIN32)
        if (handle && locked)
            ::ReleaseMutex(handle->get());
#endif
    }
    std::unique_ptr<PairDirectoryLock> thread_lock;
    std::filesystem::path directory;
    bool ready = false;
#if defined(_WIN32)
    std::optional<Filesystem::NativeFileOwner> handle;
    bool locked = false;
#else
    std::optional<Filesystem::NativeFileOwner> directory_file;
#endif
};

ReplayPairReadGuard::ReplayPairReadGuard(const std::filesystem::path& replay) {
    try {
        m_state = std::make_unique<State>(replay);
    } catch (const std::exception&) {
        // A malformed or unreadable journal refuses both files as a unit.
    }
}
ReplayPairReadGuard::~ReplayPairReadGuard() = default;
bool ReplayPairReadGuard::is_open() const {
    return m_state && m_state->ready;
}

struct ReplacementOutputFile::State {
    explicit State(const std::filesystem::path& destination_path)
        : destination(destination_path.empty() ? destination_path
                                               : Filesystem::AbsolutePath(destination_path)) {}
    ~State() {
        if (payload && !published)
            payload->remove();
    }
    std::filesystem::path destination;
    std::unique_ptr<StagingFile> payload;
    // Batch small replay frames in at most 64 KiB, independent of artifact size.
    std::array<char, std::size_t{64} * 1024> buffer{};
    std::size_t buffered = 0;
    bool failed = false;
    bool published = false;
};

ReplacementOutputFile::ReplacementOutputFile(const std::filesystem::path& destination)
    : m_state(std::make_unique<State>(destination)) {
    const auto& output_path = m_state->destination;
    report_snapshot_step("output-open", output_path);
    if (output_path.empty())
        return;
    std::error_code error;
    if (output_path.has_parent_path())
        PublicationFilesystem::create_directories(output_path.parent_path(), error);
    if (error)
        return;
    // A random sibling is attempted once; an occupied name is never adopted.
    // Fixed stem plus at most two 20-digit integers and 32 hex digits: 86
    // bytes at most, independent of the destination component's length.
    const auto candidate = NextLedgerTempPath(output_path.parent_path() / ".output");
    report_snapshot_step("output-create", candidate);
    auto payload = std::make_unique<StagingFile>(candidate, StagingFile::Mode::Create);
    StagingIdentity identity{};
    if (payload->identity(identity))
        m_state->payload = std::move(payload);
}

ReplacementOutputFile::~ReplacementOutputFile() = default;

bool ReplacementOutputFile::is_open() const {
    return m_state->payload && !m_state->failed && !m_state->published;
}

bool ReplacementOutputFile::write(std::string_view bytes) {
    if (!is_open())
        return false;
    auto& state = *m_state;
    while (!bytes.empty()) {
        if (state.buffered == 0 && bytes.size() >= state.buffer.size()) {
            state.failed = !state.payload->append(bytes);
            break;
        }
        const auto count = std::min(bytes.size(), state.buffer.size() - state.buffered);
        std::memcpy(state.buffer.data() + state.buffered, bytes.data(), count);
        state.buffered += count;
        bytes.remove_prefix(count);
        if (state.buffered == state.buffer.size()) {
            state.failed = !state.payload->append({state.buffer.data(), state.buffered});
            state.buffered = 0;
            if (state.failed)
                break;
        }
    }
    report_snapshot_step("output-write", m_state->destination);
    return !m_state->failed;
}

bool ReplacementOutputFile::prepare() {
    if (!is_open())
        return false;
    m_state->failed = true;
    if (m_state->buffered != 0 &&
        !m_state->payload->append({m_state->buffer.data(), m_state->buffered}))
        return false;
    m_state->buffered = 0;
    if (!m_state->payload->flush())
        return false;
    report_snapshot_step("output-flush", m_state->destination);
    if (!m_state->payload->finish_write(StagingFile::RetainedAccess::Identity, nullptr))
        return false;
    report_snapshot_step("output-close", m_state->destination);
    return true;
}

bool ReplacementOutputFile::publish() {
    report_snapshot_step("output-publish", m_state->destination);
    if (!m_state->payload->replace(m_state->destination))
        return false;
    m_state->published = true;
    return true;
}

bool ReplacementOutputFile::commit() {
    return prepare() && publish();
}

bool ReplacementOutputFile::commit_with_companion(const std::string* bytes) {
    if (!is_open() || (bytes && bytes->size() > kPairTraceBytes))
        return false;
    const auto& destination = m_state->destination;
    const auto directory = destination.parent_path();
    const auto name = Filesystem::GenericUtf8PathString(destination.filename());
    if (!ValidPairFilename(destination.filename()))
        return false;
    const ReplayPairReadGuard ownership(destination);
    if (!ownership.is_open())
        return false;
    auto companion = destination;
    companion += ".regions.json";
    bool committed = false;
    try {
        PairIdentity previous{}, old_trace{}, incoming{}, new_trace{};
        std::string undo;
        if (!PairMember(destination, previous, nullptr) ||
            !PairMember(companion, old_trace, &undo) || !prepare())
            return false;
        StagingIdentity replay_identity{};
        if (!m_state->payload->identity(replay_identity))
            return false;
        std::copy_n(replay_identity.begin(), incoming.size(), incoming.begin());
        std::unique_ptr<ReplacementOutputFile> trace;
        if (bytes) {
            trace = std::make_unique<ReplacementOutputFile>(companion);
            StagingIdentity trace_identity{};
            if (!trace->write(*bytes) || !trace->prepare() ||
                !trace->m_state->payload->identity(trace_identity))
                return false;
            std::copy_n(trace_identity.begin(), new_trace.size(), new_trace.begin());
        }
        const nlohmann::json header{{"schema", "luminumbra.replay_pair.v1"},
                                    {"replay", name},
                                    {"previous", previous},
                                    {"incoming", incoming},
                                    {"old_trace", old_trace},
                                    {"new_trace", new_trace},
                                    {"undo_bytes", undo.size()},
                                    {"undo_checksum", fnv1a64_bytes(undo.data(), undo.size())}};
        const auto encoded = header.dump() + '\n';
        if (encoded.size() > kPairHeaderBytes)
            return false;
        ReplacementOutputFile journal(directory / kPairUndo);
        if (!journal.write(encoded) || !journal.write(undo) || !journal.commit() ||
            !FlushPairDirectory(directory))
            return false;
        // Undo is durable before the first namespace change. Every later refusal
        // recovers according to the replay identity, including a failed rollback.
        if (trace) {
            if (!trace->publish()) {
                RecoverReplayPair(directory);
                return false;
            }
        } else {
            report_snapshot_step("output-publish", companion);
            if (old_trace != PairIdentity{}) {
                if (!WorldSaveService::remove_owned_entry(companion, old_trace, nullptr)) {
                    RecoverReplayPair(directory);
                    return false;
                }
            }
        }
        if (!FlushPairDirectory(directory) || !publish()) {
            RecoverReplayPair(directory);
            return false;
        }
        committed = true;
        // After the replay rename, cleanup failure must never report refusal.
        // A retained journal completes cleanup at the next guarded admission.
        RecoverReplayPair(directory);
    } catch (const std::exception&) {
        try {
            RecoverReplayPair(directory);
        } catch (const std::exception&) {
            // Retain durable undo for the next guarded reader/writer.
        }
    }
    return committed;
}

bool WorldSaveService::write_file_durably(const std::filesystem::path& destination,
                                          const std::string& bytes,
                                          std::vector<std::string>* errors,
                                          CreatedWorldArtifacts* artifacts) {
    const SaveGuard guard;
    if (!artifacts) {
        ArtifactIdentity expected{}, incoming{};
        if (SaveTransaction::publication_identity(destination, expected, incoming))
            ReclaimAbandonedStaging(destination, true);
        else
            ReclaimAbandonedStaging(destination);
    }
    const auto staging = artifacts ? region_staging_path(destination) : destination;
    return WriteFileDurably(destination, bytes, staging, errors, nullptr, artifacts);
}

bool WorldSaveService::create_file_durably(const std::filesystem::path& destination,
                                           const std::string& bytes,
                                           std::vector<std::string>* errors) {
    const SaveGuard guard;
    ReclaimAbandonedStaging(destination);
    std::filesystem::path temp;
    if (!WriteDurableRegionTemp(destination, bytes, temp, errors))
        return false;
    NewFilePublication publication(temp, destination);
    if (InterruptBeforeRegionReplaceForTesting().exchange(false, std::memory_order_acq_rel)) {
        AddError(errors, "interrupted before exclusive file publication");
        return false;
    }
    if (!CreatePayloadDirectory(destination, errors))
        return false;
    if (!publication.Publish(errors))
        return false;
    publication.Commit();
    return true;
}

bool WorldSaveService::rename_file_durably(const std::filesystem::path& source,
                                           const std::filesystem::path& destination,
                                           const std::string& expected_bytes,
                                           const std::string& bytes,
                                           std::vector<std::string>* errors) {
    const SaveGuard guard;
    // Revalidate the parsed source under ownership so another persistence writer
    // cannot change the source between the caller's parse and this transaction.
    {
        const SavedInputFile input(source, SavedInputFile::LeafSymlinks::Follow);
        std::string contents;
        if (!input.read(contents, expected_bytes.size()) || contents != expected_bytes) {
            AddError(errors, "rename source changed or cannot be read");
            return false;
        }
    }
    std::error_code error;
    const auto status = PublicationFilesystem::symlink_status(destination, error);
    const bool missing = status.type() == std::filesystem::file_type::not_found &&
                         (!error || error == std::errc::no_such_file_or_directory);
    bool alias = false;
    if (!missing) {
        // Follow targets only to admit an existing alias. Retirement below
        // compares leaf entries so a separate symlink is still removed.
        if (!error)
            alias = PublicationFilesystem::equivalent(source, destination, error);
        if (error || !alias) {
            AddError(errors, "rename destination is occupied or cannot be inspected");
            return false;
        }
    }
    error.clear();
    ReclaimAbandonedStaging(destination);
    if (alias) {
        std::filesystem::path backup;
        class BackupCleanup {
        public:
            explicit BackupCleanup(const std::filesystem::path& path)
                : m_path(path) {}
            ~BackupCleanup() {
                if (!m_path.empty())
                    RemoveTemporaryFile(m_path);
            }

        private:
            const std::filesystem::path& m_path;
        };
        const BackupCleanup cleanup{backup};
        const auto links = PublicationFilesystem::hard_link_count(destination, error);
        if (error) {
            AddError(errors, "cannot inspect rename alias: " + error.message());
            return false;
        }
        if (links > 1 || status.type() == std::filesystem::file_type::symlink) {
            // A separate hard-link destination must be restorable if source
            // retirement fails. Keep the original entry (including a symlink's
            // own spelling) beside the destination until the transaction ends.
            // Like payload staging, exclusive allocation is bounded to 128 tries.
            for (int attempt = 0; attempt < 128; ++attempt) {
                const auto candidate = NextRegionTempPath(destination);
                PublicationFilesystem::create_hard_link(destination, candidate, error);
                if (!error) {
                    backup = candidate;
                    break;
                }
                if (error != std::errc::file_exists) {
                    AddError(errors, "cannot retain rename alias: " + error.message());
                    return false;
                }
            }
            if (backup.empty()) {
                AddError(errors, "cannot allocate rename alias staging");
                return false;
            }
        }
        FileIdentity published_identity;
        if (!WriteFileDurably(destination, bytes, destination, errors, &published_identity)) {
            // A final directory-flush failure may follow replacement. Restore a
            // separate hard-link entry so retry can still recognize the alias.
            if (!backup.empty() && MatchesFileIdentity(destination, published_identity)) {
                PublicationRevision().fetch_add(1, std::memory_order_relaxed);
                ReplaceRegionFileAtomically(backup, destination, errors);
            }
            return false;
        }
        // Case and directory aliases still name the replacement entry. Separate
        // hard links and leaf symlinks must be retired, even when following a
        // symlink would reach the replacement at destination.
        FileIdentity remaining_source;
        if (!ReadFileIdentity(source, remaining_source)) {
            AddError(errors, "cannot inspect rename source after publication");
            return false;
        }
        if (SameFileIdentity(remaining_source, published_identity))
            return true;
        if (!PublicationFilesystem::remove(source, error) || error) {
            if (!backup.empty() && MatchesFileIdentity(destination, published_identity)) {
                PublicationRevision().fetch_add(1, std::memory_order_relaxed);
                ReplaceRegionFileAtomically(backup, destination, errors);
            }
            AddError(errors, "cannot remove rename source: " + error.message());
            return false;
        }
        return FlushRemovalDirectory(source, errors);
    }
    std::filesystem::path temp;
    if (!WriteDurableRegionTemp(destination, bytes, temp, errors))
        return false;
    NewFilePublication publication(temp, destination);
    if (InterruptBeforeRegionReplaceForTesting().exchange(false, std::memory_order_acq_rel)) {
        AddError(errors, "interrupted before rename publication");
        return false;
    }
    if (!CreatePayloadDirectory(destination, errors))
        return false;
    if (!publication.Publish(errors))
        return false;
    if (!PublicationFilesystem::remove(source, error) || error) {
        AddError(errors, "cannot remove rename source: " + error.message());
        return false;
    }
    // The destination now owns the content; a post-unlink flush failure must
    // retain it. Like replacement-directory failures this reports incomplete
    // durability even though the complete new file is visible.
    publication.Commit();
    return FlushRemovalDirectory(source, errors);
}

void WorldSaveService::reclaim_file_staging(const std::filesystem::path& destination) {
    const SaveGuard guard;
    ReclaimAbandonedStaging(destination, [&] {
        ArtifactIdentity expected{}, incoming{};
        return SaveTransaction::publication_identity(destination, expected, incoming);
    }());
}

bool WorldSaveService::remove_file_and_staging(const std::filesystem::path& destination,
                                               std::vector<std::string>* errors) {
    const SaveGuard guard;
    ArtifactIdentity expected{}, incoming{};
    if (SaveTransaction::publication_identity(destination, expected, incoming)) {
        ReclaimAbandonedStaging(destination, true);
        return durable_remove(destination, errors);
    }
    ReclaimAbandonedStaging(destination);
    std::error_code error;
    PublicationFilesystem::remove(destination, error);
    if (error) {
        AddError(errors,
                 "cannot remove file: " + Filesystem::GenericUtf8PathString(destination) + ": " +
                     error.message());
        return false;
    }
    return FlushRemovalDirectory(destination, errors);
}

std::size_t WorldSaveService::waiting_save_writers() {
    return WaitingSaveWriters().load(std::memory_order_acquire);
}

void WorldSaveService::set_directory_flush_failure_for_testing(int flushes_to_skip) {
    DirectoryFlushFailureCountdownForTesting().store(flushes_to_skip, std::memory_order_release);
}

void WorldSaveService::set_before_active_regions_replace_for_testing(bool (*hook)()) {
    BeforeActiveRegionsReplaceForTesting() = hook;
}

bool WorldSaveService::save_world(const WorldStreamingState& state,
                                  const std::filesystem::path& save_dir,
                                  std::vector<std::string>* errors) const {
    PreparedWorldWrite prepared;
    return prepared.prepare(state, save_dir, false, errors) && prepared.publish(errors);
}

namespace {
struct ChunkReadCache {
    struct Admission {
        WorldSaveService::SaveFormat format;
        SnapshotIndex index;
        std::array<std::optional<std::string>, 3> envelope;
    };
    struct Region {
        std::vector<RegionRecord> records;
        std::string header;
        std::map<ChunkID, std::pair<std::size_t, std::uint64_t>> positions;
        std::uint64_t file_bytes = 0;
        std::size_t payload_bytes = 0;
    };
    static constexpr std::size_t kMaxRegions = 16;
    static constexpr std::size_t kMaxBytes = std::size_t{256} * 1024 * 1024;

    std::uint64_t revision = PublicationRevision().load(std::memory_order_relaxed);
    std::map<std::filesystem::path, Admission> admissions;
    std::map<std::filesystem::path, Region> regions;
    std::size_t payload_bytes = 0;

    void clear() {
        admissions.clear();
        regions.clear();
        payload_bytes = 0;
    }
};

// Any publication may change an index or region file; drop everything verified before it.
void RefreshChunkReadCache(ChunkReadCache& cache) {
    const auto current = PublicationRevision().load(std::memory_order_relaxed);
    if (current == cache.revision)
        return;
    cache.clear();
    cache.revision = current;
}

bool ReadChunkEnvelope(const std::filesystem::path& save_dir,
                       std::array<std::optional<std::string>, 3>& envelope,
                       AuthorityReadBudget* budget = nullptr,
                       std::array<SavedInputFile::Version, 3>* versions = nullptr) {
    const std::array paths{save_dir / "world_info.json",
                           WorldSaveService::world_manifest_path(save_dir),
                           snapshot_index_path(save_dir)};
    const std::array limits{
        SavedInputLimits::kMetadataBytes, SavedInputLimits::kManifestBytes, kMaxSnapshotIndexBytes};
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (budget && (!AuthorityReadBudget::Charge(1, budget->limits.probes, budget->probes) ||
                       !AuthorityReadBudget::Charge(1, budget->limits.headers, budget->headers)))
            return false;
        const SavedInputFile input(paths[i]);
        if (input.missing()) {
            envelope[i].reset();
            if (versions)
                (*versions)[i] = {};
        } else {
            std::uint64_t size = 0;
            SavedInputFile::Version before{}, after{};
            if (budget && (!input.version(before) || !input.length(size) ||
                           size > budget->limits.control_bytes ||
                           size > budget->limits.compressed_member_bytes ||
                           size > budget->limits.decoded_member_bytes ||
                           !AuthorityReadBudget::Charge(
                               size, budget->limits.compressed_total_bytes, budget->compressed) ||
                           !AuthorityReadBudget::Charge(
                               size, budget->limits.decoded_total_bytes, budget->decoded)))
                return false;
            if (budget) {
                budget->charge_storage(size, 256);
            }
            std::string bytes;
            // A concurrent in-place growth must not allocate beyond the length
            // whose parser storage was admitted. The version check also rejects
            // shrinkage and same-length edits through this same handle.
            if (!input.read(bytes, budget ? std::min(limits[i], size) : limits[i]) ||
                (budget && (!input.version(after) || before != after)))
                return false;
            if (versions)
                (*versions)[i] = before;
            envelope[i] = std::move(bytes);
        }
    }
    return true;
}

// Admission reads controls once, then uses the same value validators as ordinary loading.
SnapshotIndex AuthorityEnvelopeIndex(const std::array<std::optional<std::string>, 3>& envelope,
                                     AuthorityReadBudget& budget) {
    std::int64_t marker = 0;
    bool requires_index = false;
    for (std::size_t i = 0; i < envelope.size(); ++i) {
        if (!envelope[i])
            continue;
        const auto& bytes = envelope[i].value();
        if (!SavedInputLimits::JsonDepthAllowed(bytes) || (i == 0 && !AdmitMetadataText(bytes)))
            throw std::runtime_error("malformed authority envelope");
        // Count every member value before either inventory representation can grow.
        std::uint64_t member_count = 0;
        bool member_key = false;
        bool member_array = false;
        const auto document = nlohmann::json::parse(
            bytes,
            [&member_count, &member_key, &member_array, &budget, i](
                int depth, nlohmann::json::parse_event_t event, nlohmann::json& value) {
                using Event = nlohmann::json::parse_event_t;
                if (i != 2)
                    return true;
                if (depth == 1 && event == Event::key)
                    member_key = value == "members";
                if (depth == 1 && event == Event::array_start)
                    member_array = member_key;
                if (depth == 1 && event == Event::array_end)
                    member_array = false;
                if (member_array && depth == 2 &&
                    (event == Event::object_start || event == Event::array_start ||
                     event == Event::value) &&
                    !AuthorityReadBudget::Charge(1, budget.limits.members, member_count))
                    throw std::runtime_error("authority member limit exceeded");
                return true;
            });
        if (i == 0) {
            const auto error = CheckMetadataValue(document, &marker);
            if (!AdmitMetadata(document) || !error.empty())
                throw std::runtime_error(error.empty() ? "malformed authority metadata" : error);
        } else if (i == 1) {
            const auto error = CheckManifestValue(document, bytes);
            if (!error.empty())
                throw std::runtime_error(error);
            requires_index = document.at("schema") == kIndexedWorldManifestSchema;
        }
    }
    SnapshotIndex index;
    if (envelope[2]) {
        std::string error;
        if (!decode_snapshot_index(envelope[2].value(), index, error))
            throw std::runtime_error(error);
        if (index.members.size() > budget.limits.members)
            throw std::runtime_error("authority member limit exceeded");
        for (const auto& member : index.members) {
            if (member.generation == 0 || member.generation > index.generation)
                throw std::runtime_error("inconsistent authority member generation");
        }
        const std::array<std::string, 2> paths{"world_info.json",
                                               "chunks/region/world-manifest.json"};
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const auto member =
                std::lower_bound(index.members.begin(),
                                 index.members.end(),
                                 paths[i],
                                 [](const SnapshotMember& entry, const std::string& path) {
                                     return entry.path < path;
                                 });
            const bool listed = member != index.members.end() && member->path == paths[i];
            const bool present = envelope[i].has_value();
            if ((listed && member->present != present) || (!listed && present) ||
                (listed && present &&
                 (member->cls != MemberClass::Authoritative ||
                  member->bytes != envelope[i].value().size() ||
                  member->fnv64 !=
                      fnv1a64_bytes(envelope[i].value().data(), envelope[i].value().size()))))
                throw std::runtime_error("inconsistent authority control membership");
        }
    } else if (marker != 0 || requires_index) {
        throw std::runtime_error("inconsistent snapshot: index missing");
    }
    return index;
}

void RequireCommittedAuthority(const std::filesystem::path& root, AuthorityReadBudget& budget) {
    if (!AuthorityReadBudget::Charge(1, budget.limits.probes, budget.probes) ||
        SaveTransaction::active_for(root))
        throw std::runtime_error("authority source is not committed or exceeds probe limit");
    std::error_code error;
    const auto status = PublicationFilesystem::symlink_status(journal_directory(root), error);
    if (status.type() != std::filesystem::file_type::not_found ||
        (error && error != std::errc::no_such_file_or_directory))
        throw std::runtime_error("authority source has pending or unknown journal status");
}

std::array<std::uint64_t, 3> AuthorityRootIdentity(const std::filesystem::path& path) {
    std::array<std::uint64_t, 3> identity{};
#if defined(_WIN32)
    const auto file = ::CreateFileW(Filesystem::NativeFilePath(path).c_str(),
                                    FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                    nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    const bool valid = file != INVALID_HANDLE_VALUE && ::GetFileInformationByHandle(file, &info) &&
                       (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                       (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                       (info.nFileIndexHigh != 0 || info.nFileIndexLow != 0);
    if (file != INVALID_HANDLE_VALUE)
        ::CloseHandle(file);
    if (!valid)
        throw std::runtime_error("unreadable authority root");
    identity = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat info {};
    const bool valid =
        file >= 0 && ::fstat(file, &info) == 0 && S_ISDIR(info.st_mode) && info.st_ino != 0;
    if (file >= 0)
        ::close(file);
    if (!valid)
        throw std::runtime_error("unreadable authority root");
    identity = {
        static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0};
#endif
    return identity;
}

std::uint64_t NextAuthoritySourceIdentity() {
    struct Sequence {
        std::mutex mutex;
        std::uint64_t identity = 0;
    };
    static Sequence sequence;
    const std::lock_guard lock(sequence.mutex);
    if (sequence.identity == std::numeric_limits<std::uint64_t>::max())
        throw std::runtime_error("authority source identity exhausted");
    return ++sequence.identity;
}

bool AuthorityWaterValid(const Chunk& chunk) {
    if (!chunk.has_water_authority())
        return true;
    const int resolution = chunk.current_water_resolution.load(std::memory_order_acquire);
    if (resolution != 0 && resolution != 2 && resolution != 4 && resolution != 8 &&
        resolution != 16 && resolution != 32)
        return false;
    // Dormant/Off grids retain at most 32^2 cells, with two flux values per cell.
    const auto depth = chunk.water_depth_mm.size();
    const auto bed = chunk.water_bed_mm.size();
    const auto flux = chunk.water_edge_flux.size();
    if (depth > 1024u || bed > 1024u || flux > 2048u ||
        !std::all_of(chunk.water_depth_mm.begin(),
                     chunk.water_depth_mm.end(),
                     [](std::int32_t value) { return value >= 0; }))
        return false;
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    const bool simulating = chunk.has_water_sim.load(std::memory_order_acquire);
    const bool active = simulating && resolution != 0;
    const bool no_integers = depth == 0u && bed == 0u && flux == 0u;
    const bool flux_valid = flux == 0u || flux == 2u * depth;
    const bool complete_integers = depth == bed && flux_valid && (!active || depth == cells);
    const bool initializing = !simulating && bed == 0u && flux_valid;
    return no_integers || complete_integers || initializing;
}

// Decode directly, sharing validation without populating the unrestricted compatibility cache.
std::shared_ptr<Chunk> DecodeAuthorityRecord(const RegionRecord& record,
                                             const std::filesystem::path& path,
                                             int rx,
                                             int rz,
                                             bool legacy,
                                             AuthorityReadBudget& budget) {
    // For N decompressed bytes: <= 2N for the payload capacity, <= 8N for
    // DOM strings/keys and lexer buffers including growth overlap, <= 4N for
    // base64 scratch and decoded vectors (including padded vertex elements).
    // 16N covers these peaks together. At most 4096 structural units use the
    // separate 1 MiB allowance; larger JSON DOMs are admitted before parsing
    // in DecodeChunkRecord. One chunk/control and single-world bookkeeping
    // need sizeof(Chunk) + 4096. All byte products pass charge_storage checks.
    static_assert(sizeof(VoxelVertex) <= 2 * 28 && sizeof(Vec2) <= 2 * 8);
    budget.charge_storage(record.uncompressed_size, kAuthorityRecordByteFactor);
    budget.charge_storage(1, sizeof(Chunk) + 4096 + kAuthorityRecordStructureUnits * 256);
    std::vector<std::string> errors;
    auto chunk = DecodeChunkRecord(record, path, &errors, &budget, true);
    if (!chunk)
        throw std::runtime_error(errors.empty() ? "malformed authority record" : errors.front());
    int actual_rx = 0, actual_rz = 0;
    WorldSaveService::region_coords_for_chunk(chunk->get_coords(), actual_rx, actual_rz);
    if (!SdfLatticeAdmissible(*chunk) ||
        (chunk->has_terrain_authority() && chunk->sdf_data.empty()) || actual_rx != rx ||
        actual_rz != rz || Chunk::decode_id(record.id) != chunk->get_coords())
        throw std::runtime_error("inconsistent authority lattice or region identity");
    if (legacy)
        PromoteLegacyWaterRecord(*chunk, record);
    else
        RepairOwnedWaterRecordFlag(*chunk, record);
    // Unflagged legacy water becomes known only after strict payload admission.
    if ((record.flags & kRecordFlagEdited) == 0u && chunk->has_simulation_authority() &&
        !AuthorityReadBudget::Charge(1, budget.limits.records, budget.records))
        throw std::runtime_error("authority record limit exceeded");
    if (!AuthorityWaterValid(*chunk))
        throw std::runtime_error("unsupported or partial water authority");
    chunk->normalize_for_park();
    return chunk;
}

ChunkReadCache::Region IndexChunkReadRegion(std::vector<RegionRecord> records) {
    ChunkReadCache::Region region;
    region.header = RegionHeader(records, FormatGate{});
    std::uint64_t offset = region.header.size();
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& record = records[i];
        if (record.lod_level == 0)
            region.positions.emplace(record.id, std::pair{i, offset});
        offset += record.compressed_payload.size();
        region.payload_bytes += record.compressed_payload.size();
    }
    region.file_bytes = offset;
    region.records = std::move(records);
    return region;
}

// Admission covers the container and its membership. A subsequent read checks the
// complete manifest and the exact requested payload on one fresh, admitted handle.
// Unrequested payloads are checked when used; no cached chunk bytes escape unchecked.
bool CurrentRecordMatches(const std::filesystem::path& path,
                          const ChunkReadCache::Region& region,
                          ChunkID id) {
    const SavedInputFile input(path);
    if (input.missing())
        return region.file_bytes == 0;
    std::uint64_t length = 0;
    if (region.file_bytes == 0 || !input.length(length) || length != region.file_bytes)
        return false;
    std::string header(region.header.size(), '\0');
    if (!input.read_exact(header.data(), header.size()) || header != region.header)
        return false;
    const auto found = region.positions.find(id);
    if (found == region.positions.end())
        return input.length(length) && length == region.file_bytes;
    const auto& [index, offset] = found->second;
    const auto& payload = region.records[index].compressed_payload;
    std::string current(payload.size(), '\0');
    return input.seek(offset) && input.read_exact(current.data(), current.size()) &&
           current == payload && input.length(length) && length == region.file_bytes;
}

std::optional<ChunkReadCache>& ActiveChunkReadCache() {
    static thread_local std::optional<ChunkReadCache> active;
    return active;
}
} // namespace

struct WorldSaveService::AuthorityWindowReader::Impl {
    struct Member {
        SnapshotMember expected;
        SavedInputFile::Version version{};
    };
    std::shared_ptr<AuthorityReadStorage> storage;
    std::filesystem::path root;
    std::array<std::uint64_t, 3> root_identity{};
    std::array<SavedInputFile::Version, 3> envelope_versions{};
    using MemberEntry = std::pair<const std::pair<int, int>, Member>;
    explicit Impl(const std::shared_ptr<World::FarVolumeMemoryPool>& memory)
        : members(World::FarVolumePoolAllocator<MemberEntry>(memory)) {}
    std::map<std::pair<int, int>, Member, std::less<>, World::FarVolumePoolAllocator<MemberEntry>>
        members;
    std::uint64_t generation = 0;
    std::uint64_t identity = 0;
    std::uint64_t scan_scratch_peak_bytes = 0;

    std::vector<World::FarOverlayTile> overlays;

    void admit_overlays(const SnapshotIndex& index, AuthorityReadBudget& budget) {
        const auto count = static_cast<std::size_t>(std::ranges::count_if(
            index.members, [](const auto& m) { return m.present && m.path.starts_with("far/"); }));
        if (!count)
            return;
        budget.charge_storage(count, sizeof(World::FarOverlayTile));
        overlays.reserve(count);
        budget.retain_storage(count, sizeof(World::FarOverlayTile));
        for (const auto& member : index.members) {
            if (!member.present || !member.path.starts_with("far/"))
                continue;
            const auto key =
                World::ParseFarOverlayFileName(std::string_view(member.path).substr(4));
            if (!key || !AuthorityReadBudget::Charge(1, budget.limits.probes, budget.probes) ||
                !AuthorityReadBudget::Charge(1, budget.limits.headers, budget.headers) ||
                member.bytes > budget.limits.compressed_member_bytes ||
                !AuthorityReadBudget::Charge(
                    member.bytes, budget.limits.compressed_total_bytes, budget.compressed))
                throw std::runtime_error("far overlay admission limit exceeded");
            const AuthorityReadScratch scratch(budget);
            budget.charge_storage(member.bytes + 1, 2);
            // The codec bounds brick_count by body_size / 16 before reserving.
            budget.charge_storage(std::min<std::uint64_t>(member.bytes / 16, World::kFsv1MaxBricks),
                                  sizeof(World::FarOverlayBrick));
            auto decoded = World::ReadFarOverlay(root, *key, &member);
            if (decoded.error == World::FarOverlayError::NotFound)
                continue;
            if (decoded.error != World::FarOverlayError::None)
                throw std::runtime_error("inconsistent far overlay");
            // A changed region intersecting the tile or its normal halo may
            // contain a newer edit. In that case use the committed lattices.
            const auto edge = World::FarTileEdgeMeters(key->tier);
            constexpr std::int64_t span = kRegionChunkSpan * CHUNK_SIZE_X;
            const auto overlaps = [edge](std::int64_t tile, std::int64_t region) {
                return region * span <= (tile + 1) * edge && (region + 1) * span >= tile * edge;
            };
            const bool stale = std::ranges::any_of(members, [&](const auto& region) {
                return region.second.expected.generation > member.generation &&
                       overlaps(key->tx, region.first.first) &&
                       overlaps(key->tz, region.first.second);
            });
            if (stale)
                continue;
            const auto retained = decoded.tile.bricks.capacity();
            if (retained * sizeof(World::FarOverlayBrick) > budget.limits.decoded_member_bytes ||
                !AuthorityReadBudget::Charge(retained * sizeof(World::FarOverlayBrick),
                                             budget.limits.decoded_total_bytes,
                                             budget.decoded))
                throw std::runtime_error("far overlay decoded limit exceeded");
            budget.retain_storage(retained, sizeof(World::FarOverlayBrick));
            overlays.push_back(std::move(decoded.tile));
        }
        std::ranges::sort(overlays, std::less<>{}, &World::FarOverlayTile::key);
    }

    void verify_envelope(AuthorityReadBudget& budget) const {
        RequireCommittedAuthority(root, budget);
        RefuseObsoleteWorldArtifacts(root, &budget);
        if (!AuthorityReadBudget::Charge(1, budget.limits.probes, budget.probes) ||
            AuthorityRootIdentity(root) != root_identity)
            throw std::runtime_error("authority root changed or exceeds probe limit");
        const std::array paths{root / "world_info.json",
                               WorldSaveService::world_manifest_path(root),
                               snapshot_index_path(root)};
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (!AuthorityReadBudget::Charge(1, budget.limits.probes, budget.probes) ||
                !AuthorityReadBudget::Charge(1, budget.limits.headers, budget.headers))
                throw std::runtime_error("authority envelope probe or header limit exceeded");
            const SavedInputFile input(paths[i]);
            SavedInputFile::Version current{};
            if ((!input.missing() && !input.version(current)) || current != envelope_versions[i])
                throw std::runtime_error("authority envelope changed or unreadable");
            // Charge the admitted controls without rebuffering or rescanning the world index.
            const auto bytes = current[3];
            if (bytes > budget.limits.control_bytes ||
                bytes > budget.limits.compressed_member_bytes ||
                bytes > budget.limits.decoded_member_bytes ||
                !AuthorityReadBudget::Charge(
                    bytes, budget.limits.compressed_total_bytes, budget.compressed) ||
                !AuthorityReadBudget::Charge(
                    bytes, budget.limits.decoded_total_bytes, budget.decoded))
                throw std::runtime_error("authority envelope byte limit exceeded");
        }
    }

    std::vector<RegionRecord> read_member(int rx, int rz, AuthorityReadBudget& budget) const {
        const auto found = members.find({rx, rz});
        const auto path = WorldSaveService::region_file_path(root, rx, rz);
        std::vector<RegionRecord> records;
        std::vector<std::string> errors;
        const auto* version =
            generation == 0 && found != members.end() ? &found->second.version : nullptr;
        if (!ReadRegionFile(path, records, &errors, {}, true, &budget, version))
            throw std::runtime_error(errors.empty() ? "unreadable authority member"
                                                    : errors.front());
        // Pure fingerprinting avoids retaining another uncharged copy in the compatibility cache.
        const auto digest = Lod0Fingerprint(records);
        const bool expected = found != members.end() && found->second.expected.present;
        if (expected != digest.present ||
            (expected && (digest.bytes != found->second.expected.bytes ||
                          digest.fnv64 != found->second.expected.fnv64)))
            throw std::runtime_error("expected authority member or record missing or inconsistent");
        return records;
    }
};

WorldSaveService::AuthorityWindowReader::AuthorityWindowReader(
    std::shared_ptr<World::FarVolumeMemoryPool> memory)
    : m_memory(std::move(memory)) {}
WorldSaveService::AuthorityWindowReader::~AuthorityWindowReader() = default;

bool WorldSaveService::AuthorityWindowReader::admit(const std::filesystem::path& save_dir,
                                                    const AuthorityReadLimits& limits,
                                                    std::string& error,
                                                    AdmissionRefusal* refusal) {
    const detail::SnapshotReadOwnership ownership;
    error.clear();
    auto reason = AdmissionRefusal::InvalidSource;
    try {
        AuthorityReadBudget budget{limits, m_memory};
        if (!budget.valid())
            throw std::runtime_error("missing finite authority limits");
        budget.charge_paths(save_dir);
        auto candidate =
            std::allocate_shared<Impl>(World::FarVolumePoolAllocator<Impl>(m_memory), m_memory);
        candidate->storage = budget.storage;
        candidate->root = Filesystem::WeaklyCanonicalPath(save_dir);
        RequireCommittedAuthority(candidate->root, budget);
        if (!AuthorityReadBudget::Charge(1, limits.probes, budget.probes))
            throw std::runtime_error("authority probe limit exceeded");
        candidate->root_identity = AuthorityRootIdentity(candidate->root);
        std::array<std::optional<std::string>, 3> envelope;
        if (!ReadChunkEnvelope(candidate->root, envelope, &budget, &candidate->envelope_versions))
            throw std::runtime_error("unknown authority index status or envelope limit exceeded");
        const auto index = AuthorityEnvelopeIndex(envelope, budget);
        candidate->generation = index.generation;
        auto inventory =
            ReadWorldPersistenceInventory(candidate->root, {}, envelope[0] || envelope[1], &budget);
        // Scratch peaks include the retained member prefix. Fix that prefix
        // order independently of filesystem directory enumeration.
        std::sort(inventory.region_files.begin(), inventory.region_files.end());
        // Isolate live scan reservations from platform-dependent path/inventory envelopes.
        budget.scan_storage_baseline = budget.storage ? budget.storage->lease.bytes() : 0;
        budget.scanning = true;
        if (index.generation != 0) {
            std::size_t present_regions = 0;
            for (const auto& member : index.members) {
                int rx = 0, rz = 0;
                const auto path = std::filesystem::path(member.path);
                if (path.parent_path() == std::filesystem::path("chunks/region") &&
                    path.extension() == kRegionFileExtension) {
                    if (!ParseRegionFileName(path.filename(), rx, rz))
                        throw std::runtime_error("unrecognised region file name");
                    if (member.cls != MemberClass::Authoritative)
                        throw std::runtime_error("unsupported derived authority member");
                    candidate->members.emplace(std::pair{rx, rz}, Impl::Member{member, {}});
                    present_regions += member.present ? 1u : 0u;
                }
            }
            std::size_t found_regions = 0;
            // Reconcile LOD-0 membership using the probe/member-bounded listing.
            // Unindexed containers use the same bounded reader on Windows and POSIX:
            // one probe plus header/record/compressed/decoded budgets per container.
            // Admission costs O((I + R) log(I + 1) + sum(K log(K + 1)) + B), where
            // K and B are unindexed record counts and compressed bytes. No directory
            // pass is added to window reads, and only one bounded container is retained.
            for (const auto& path : inventory.region_files) {
                int rx = 0, rz = 0;
                ParseRegionFileName(path, rx, rz);
                const auto member = candidate->members.find({rx, rz});
                if (member != candidate->members.end() && member->second.expected.present) {
                    ++found_regions;
                    continue;
                }
                // Each scanned container is temporary; release its charge before the next one.
                const AuthorityReadScratch member_scratch(budget);
                std::vector<RegionRecord> records;
                if (!ReadRegionFile(path, records, nullptr, {}, false, &budget) ||
                    std::any_of(records.begin(), records.end(), [](const RegionRecord& record) {
                        return record.lod_level == 0;
                    })) {
                    reason = AdmissionRefusal::InventoryMismatch;
                    throw std::runtime_error("inconsistent authority region inventory");
                }
            }
            if (found_regions != present_regions) {
                reason = AdmissionRefusal::InventoryMismatch;
                throw std::runtime_error("inconsistent authority region inventory");
            }
        } else {
            for (const auto& path : inventory.region_files) {
                const AuthorityReadScratch member_scratch(budget);
                int rx = 0, rz = 0;
                ParseRegionFileName(path, rx, rz);
                std::vector<RegionRecord> records;
                std::vector<std::string> errors;
                SavedInputFile::Version version{};
                // Identity and bytes are admitted through the same handle.
                if (!ReadRegionFile(path, records, &errors, {}, false, &budget, nullptr, &version))
                    throw std::runtime_error(errors.empty() ? "unreadable legacy authority"
                                                            : errors.front());
                const auto digest = Lod0Fingerprint(records);
                // Derived-only containers are mutable caches, not legacy LOD-0 members.
                // Window reads still parse them and reject any newly introduced LOD-0 data.
                if (!digest.present)
                    continue;
                for (const auto& record : records) {
                    if (record.lod_level == 0) {
                        const AuthorityReadScratch record_scratch(budget);
                        DecodeAuthorityRecord(record, path, rx, rz, true, budget);
                    }
                }
                candidate->members.emplace(std::pair{rx, rz},
                                           Impl::Member{SnapshotMember{RelativeRegionMember(rx, rz),
                                                                       MemberClass::Authoritative,
                                                                       digest.present,
                                                                       digest.bytes,
                                                                       digest.fnv64,
                                                                       0},
                                                        version});
            }
        }
        candidate->admit_overlays(index, budget);
        budget.scanning = false;
        candidate->verify_envelope(budget);
        candidate->identity = NextAuthoritySourceIdentity();
        budget.retain_storage(candidate->root.native().capacity() + 1,
                              64 * sizeof(std::filesystem::path::value_type));
        for (const auto& [coords, member] : candidate->members) {
            (void)coords;
            budget.retain_storage(member.expected.path.capacity() + 1, sizeof(char));
        }
        candidate->scan_scratch_peak_bytes = budget.scan_scratch_peak_bytes;
        budget.committed_storage = true;
        m_impl = std::move(candidate);
        if (refusal)
            *refusal = AdmissionRefusal::None;
        return true;
    } catch (const std::exception& failure) {
        error = m_memory ? "read refused" : failure.what();
        if (refusal)
            *refusal = reason;
        return false;
    }
}

std::uint64_t
WorldSaveService::AuthorityWindowReader::admission_scan_scratch_peak_bytes() const noexcept {
    return m_impl ? m_impl->scan_scratch_peak_bytes : 0;
}

WorldSaveService::AuthorityWindowResult
WorldSaveService::AuthorityWindowReader::read(const AuthorityWindow& window,
                                              const AuthorityReadLimits& limits) const {
    const detail::SnapshotReadOwnership ownership;
    AuthorityWindowResult result(m_memory);
    try {
        AuthorityReadBudget budget{limits, m_memory};
        // Fixed-size receipt survives every refusal, including stack unwinding.
        // Declare after budget so its charged counters remain alive at teardown.
        struct Receipt {
            const AuthorityReadBudget& budget;
            AuthorityWindowResult& result;
            ~Receipt() {
                result.compressed_bytes = budget.compressed;
                result.decoded_bytes = budget.decoded;
            }
        } receipt{budget, result};
        if (!m_impl || !budget.valid())
            throw std::runtime_error("unadmitted source or missing finite authority limits");
        budget.charge_paths(m_impl->root);
        result.storage = budget.storage;
        result.generation = m_impl->generation;
        if (!m_impl->overlays.empty())
            result.overlays = {m_impl, &m_impl->overlays};
        result.source_identity = m_impl->identity;
        if (window.min_chunk_x > window.max_chunk_x || window.min_chunk_z > window.max_chunk_z ||
            window.min_chunk_x == std::numeric_limits<int>::min() ||
            window.min_chunk_z == std::numeric_limits<int>::min() ||
            window.max_chunk_x == std::numeric_limits<int>::max() ||
            window.max_chunk_z == std::numeric_limits<int>::max())
            throw std::runtime_error("invalid authority window");
        const int min_x = window.min_chunk_x - 1, max_x = window.max_chunk_x + 1;
        const int min_z = window.min_chunk_z - 1, max_z = window.max_chunk_z + 1;
        int min_rx = 0, min_rz = 0, max_rx = 0, max_rz = 0;
        region_coords_for_chunk({min_x, 0, min_z}, min_rx, min_rz);
        region_coords_for_chunk({max_x, 0, max_z}, max_rx, max_rz);
        const auto width =
            static_cast<std::uint64_t>(static_cast<std::int64_t>(max_rx) - min_rx + 1);
        const auto depth =
            static_cast<std::uint64_t>(static_cast<std::int64_t>(max_rz) - min_rz + 1);
        if (width > limits.members / depth || width > limits.probes / depth ||
            width >
                std::numeric_limits<std::size_t>::max() / sizeof(AuthorityMemberEvidence) / depth)
            throw std::runtime_error("authority member or probe limit exceeded");
        m_impl->verify_envelope(budget);
        // Enumerate existing region filenames once when no per-file read observer is active
        // so absent regions inside large far-horizon windows avoid thousands of redundant
        // per-file open/ancestor syscalls while still reading every present or expected file.
        bool can_skip_absent = false;
        std::vector<std::pair<int, int>> present_region_files;
        if (detail::ReadObserverForTesting().load(std::memory_order_acquire) == nullptr) {
            const auto chunks_path = m_impl->root / kChunksDirectoryName;
            const auto chunks_dir = InspectPersistenceDirectory(chunks_path, m_impl->root);
            if (chunks_dir == PersistenceDirectory::Missing) {
                can_skip_absent = true;
            } else if (chunks_dir == PersistenceDirectory::Present) {
                const auto region_path = chunks_path / kRegionDirectoryName;
                const auto region_dir = InspectPersistenceDirectory(region_path, m_impl->root);
                if (region_dir == PersistenceDirectory::Missing) {
                    can_skip_absent = true;
                } else if (region_dir == PersistenceDirectory::Present) {
                    std::error_code list_error;
                    auto it = PublicationFilesystem::DirectoryEntries(region_path, list_error);
                    std::size_t scanned = 0;
                    bool scan_ok = !list_error;
                    for (const PublicationFilesystem::DirectoryIterator end;
                         scan_ok && !list_error && it != end;
                         it.increment(list_error)) {
                        if (++scanned > limits.members) {
                            scan_ok = false;
                            break;
                        }
                        const auto entry_path = PublicationFilesystem::EntryPath(region_path, *it);
                        std::string lowered =
                            Filesystem::GenericUtf8PathString(entry_path.filename());
                        for (char& ch : lowered) {
                            if (ch >= 'A' && ch <= 'Z')
                                ch = static_cast<char>(ch - 'A' + 'a');
                        }
                        int entry_rx = 0, entry_rz = 0;
                        if (ParseRegionFileName(
                                std::filesystem::path(lowered), entry_rx, entry_rz)) {
                            present_region_files.emplace_back(entry_rx, entry_rz);
                        } else if (lowered.size() >= 4 &&
                                   lowered.compare(lowered.size() - 4, 4, kRegionFileExtension) ==
                                       0) {
                            scan_ok = false;
                            break;
                        }
                    }
                    can_skip_absent = scan_ok && !list_error;
                    if (can_skip_absent) {
                        std::sort(present_region_files.begin(), present_region_files.end());
                    }
                }
            }
        }
        // The checked rectangle bounds both traversal and evidence storage, including misses.
        result.members.reserve(static_cast<std::size_t>(width * depth));
        for (int rx = min_rx; rx <= max_rx; ++rx) {
            for (int rz = min_rz; rz <= max_rz; ++rz) {
                const AuthorityReadScratch member_scratch(budget);
                const auto found = m_impl->members.find({rx, rz});
                result.members.push_back(AuthorityMemberEvidence{
                    rx,
                    rz,
                    found == m_impl->members.end() ? m_impl->generation
                                                   : found->second.expected.generation,
                    AuthorityMembership::Unavailable});
                if (can_skip_absent && found == m_impl->members.end() &&
                    !std::binary_search(present_region_files.begin(),
                                        present_region_files.end(),
                                        std::pair<int, int>{rx, rz})) {
                    if (!AuthorityReadBudget::Charge(1, budget.limits.probes, budget.probes))
                        throw std::runtime_error("authority probe limit exceeded");
                    RegionReadCounter().fetch_add(1, std::memory_order_relaxed);
                    result.members.back().membership = AuthorityMembership::ProvenAbsent;
                    continue;
                }
                const auto records = m_impl->read_member(rx, rz, budget);
                if (records.size() > result.chunks.max_size() - result.chunks.size())
                    throw std::runtime_error("authority output capacity exceeded");
                // At most the admitted record count can contribute owned outputs.
                result.chunks.reserve(result.chunks.size() + records.size());
                bool present = false;
                for (const auto& record : records) {
                    if (record.lod_level != 0)
                        continue;
                    const AuthorityReadScratch record_scratch(budget);
                    // Validate all lod-0 records, including those outside the window.
                    auto chunk = DecodeAuthorityRecord(record,
                                                       region_file_path(m_impl->root, rx, rz),
                                                       rx,
                                                       rz,
                                                       m_impl->generation == 0,
                                                       budget);
                    const auto coords = chunk->get_coords();
                    if (coords.x >= min_x && coords.x <= max_x && coords.z >= min_z &&
                        coords.z <= max_z && chunk->has_simulation_authority()) {
                        present = true;
                        // The parser envelope was admitted before decoding. Keep
                        // just the chunk/control allowance and surviving capacities.
                        budget.retain_storage(1, sizeof(Chunk) + 4096);
                        budget.retain_storage(chunk->estimated_heap_bytes(), 1);
                        if (budget.storage) {
                            struct OwnedChunk {
                                std::shared_ptr<AuthorityReadStorage> storage;
                                std::shared_ptr<Chunk> chunk;
                            };
                            auto owner = std::allocate_shared<OwnedChunk>(
                                World::FarVolumePoolAllocator<OwnedChunk>(m_memory),
                                budget.storage,
                                chunk);
                            result.chunks.emplace_back(owner, chunk.get());
                        } else {
                            result.chunks.push_back(std::move(chunk));
                        }
                    }
                }
                result.members.back().membership =
                    present ? AuthorityMembership::Present : AuthorityMembership::ProvenAbsent;
            }
        }
        m_impl->verify_envelope(budget);
        std::sort(result.chunks.begin(), result.chunks.end(), [](const auto& lhs, const auto& rhs) {
            return lhs->get_id() < rhs->get_id();
        });
        result.membership = result.chunks.empty() ? AuthorityMembership::ProvenAbsent
                                                  : AuthorityMembership::Present;
        budget.committed_storage = true;
    } catch (const std::exception& failure) {
        result.membership = AuthorityMembership::Unavailable;
        result.overlays.reset();
        result.chunks.clear();
        for (auto& member : result.members)
            member.membership = AuthorityMembership::Unavailable;
        if (m_memory) {
            decltype(result.chunks){}.swap(result.chunks);
            decltype(result.members){}.swap(result.members);
            result.storage.reset();
        }
        // Bounded refusals need no new diagnostic allocation after admission
        // has failed. The producer retains this inline message in fixed storage.
        result.error = m_memory ? "read refused" : failure.what();
    }
    return result;
}

struct WorldSaveService::ChunkReader::Impl {
    ChunkReadCache cache;
};

WorldSaveService::ChunkReader::ChunkReader()
    : m_impl(std::make_unique<Impl>()) {}
WorldSaveService::ChunkReader::~ChunkReader() = default;

WorldSaveService::ChunkReadBatch::ChunkReadBatch() {
    if (ActiveChunkReadCache())
        return;
    ActiveChunkReadCache().emplace();
    m_owner = true;
}

WorldSaveService::ChunkReadBatch::~ChunkReadBatch() {
    if (m_owner)
        ActiveChunkReadCache().reset();
}

WorldSaveService::ChunkReadResult
WorldSaveService::read_chunk(const std::filesystem::path& save_dir,
                             const IVec3& coords,
                             bool require_index,
                             ChunkReader* reader) {
    const detail::SnapshotReadOwnership ownership;
    auto& active = ActiveChunkReadCache();
    auto* batch = reader ? &reader->m_impl->cache : (active ? &active.value() : nullptr);
    if (batch)
        RefreshChunkReadCache(*batch);
    ChunkReadResult result;
    const auto fail = [&result](std::string error) {
        result.status = ChunkReadStatus::Error;
        result.chunk.reset();
        result.error = std::move(error);
        return result;
    };
    try {
        int rx = 0, rz = 0;
        region_coords_for_chunk(coords, rx, rz);
        const auto path = region_file_path(save_dir, rx, rz);
        std::vector<std::string> errors;
        ChunkReadCache::Admission read_admission;
        if (!ReadChunkEnvelope(save_dir, read_admission.envelope))
            return fail("unreadable snapshot envelope");
        const ChunkReadCache::Admission* admission = nullptr;
        if (batch) {
            if (const auto cached = batch->admissions.find(save_dir);
                cached != batch->admissions.end() &&
                cached->second.envelope == read_admission.envelope)
                admission = &cached->second;
            else
                batch->clear();
        }
        if (!admission) {
            if (!read_save_format(
                    save_dir, read_admission.format, &errors, {}, &read_admission.index))
                return fail(errors.empty() ? "corrupt snapshot index" : errors.front());
            std::array<std::optional<std::string>, 3> current;
            if (!ReadChunkEnvelope(save_dir, current) || current != read_admission.envelope)
                return fail("snapshot envelope changed during admission");
            admission =
                batch
                    ? &batch->admissions.emplace(save_dir, std::move(read_admission)).first->second
                    : &read_admission;
        }
        if (require_index && !admission->format.indexed)
            return fail("inconsistent snapshot: index missing");
        ChunkReadCache::Region read_region;
        const ChunkReadCache::Region* region = nullptr;
        if (batch) {
            if (const auto cached = batch->regions.find(path); cached != batch->regions.end())
                region = &cached->second;
        }
        const bool cached_region = region != nullptr;
        if (!region) {
            std::vector<RegionRecord> read_records;
            if (!ReadVerifiedRegionFile(path, read_records, &errors, &admission->index))
                return fail(errors.empty() ? "unreadable chunk region" : errors.front());
            read_region = IndexChunkReadRegion(std::move(read_records));
            if (read_region.records.empty() && SavedInputFile(path).missing())
                read_region = {};
            if (batch && read_region.payload_bytes <= ChunkReadCache::kMaxBytes) {
                while (!batch->regions.empty() &&
                       (batch->regions.size() >= ChunkReadCache::kMaxRegions ||
                        batch->payload_bytes + read_region.payload_bytes >
                            ChunkReadCache::kMaxBytes)) {
                    batch->payload_bytes -= batch->regions.begin()->second.payload_bytes;
                    batch->regions.erase(batch->regions.begin());
                }
                batch->payload_bytes += read_region.payload_bytes;
                region = &batch->regions.emplace(path, std::move(read_region)).first->second;
            } else {
                region = &read_region;
            }
        }
        const auto id = Chunk::calculate_id(coords);
        if (cached_region && !CurrentRecordMatches(path, *region, id))
            return fail("durable chunk region changed since admission");
        if (const auto found = region->positions.find(id); found != region->positions.end()) {
            const auto& record = region->records[found->second.first];
            ChunkRecordFacts facts;
            const bool admitted = AdmitChunkRecord(record,
                                                   path,
                                                   &errors,
                                                   facts,
                                                   &result.chunk,
                                                   false,
                                                   false,
                                                   admission->format.indexed);
            constexpr std::size_t kLattice = static_cast<std::size_t>(CHUNK_SIZE_X + 1) *
                                             (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
            if (!admitted || !result.chunk || result.chunk->get_coords() != coords ||
                (!result.chunk->sdf_data.empty() && result.chunk->sdf_data.size() != kLattice))
                return fail(errors.empty() ? "corrupt exact chunk identity or SDF lattice"
                                           : errors.front());
            if (!admission->format.indexed)
                PromoteLegacyWaterRecord(*result.chunk, record);
            else
                RepairOwnedWaterRecordFlag(*result.chunk, record);
            result.chunk->normalize_for_park();
            result.status = ChunkReadStatus::Found;
            return result;
        }
        return result;
    } catch (const std::exception& error) {
        return fail(std::string("unreadable durable chunk: ") + error.what());
    }
}

std::function<void()>
WorldSaveService::chunk_save_acknowledgement(const std::vector<std::shared_ptr<Chunk>>& chunks) {
    struct Revision {
        std::shared_ptr<Chunk> chunk;
        u32 voxel;
        u32 water;
        u64 authority;
        u64 request;
        bool voxel_dirty;
    };
    std::vector<Revision> revisions;
    for (const auto& chunk : chunks) {
        if (!chunk)
            continue;
        // A water-state-dirty owner has no voxel dirt, but its record in a rewritten region
        // carries the water state captured here. Only an owner is acknowledged for water alone:
        // an unowned chunk's dirt stays for sync_water_authority() to claim.
        const bool voxel_dirty = chunk->is_voxel_data_dirty();
        if (voxel_dirty || (chunk->is_water_state_dirty() && chunk->has_water_authority()))
            revisions.push_back({.chunk = chunk,
                                 .voxel = chunk->voxel_revision(),
                                 .water = chunk->water_revision(),
                                 .authority = chunk->authority_hash_revision(),
                                 .request = chunk->save_request_generation(),
                                 .voxel_dirty = voxel_dirty});
    }
    return [revisions = std::move(revisions)]() {
        for (const auto& revision : revisions)
            if (revision.voxel != std::numeric_limits<u32>::max() &&
                revision.water != std::numeric_limits<u32>::max() &&
                revision.chunk->voxel_revision() == revision.voxel &&
                revision.chunk->water_revision() == revision.water &&
                revision.chunk->authority_hash_revision() == revision.authority &&
                revision.chunk->save_request_generation() == revision.request) {
                if (revision.voxel_dirty) {
                    revision.chunk->acknowledge_water_retirement();
                    revision.chunk->clear_voxel_data_dirty();
                }
                revision.chunk->clear_water_state_dirty();
            }
    };
}

std::string ValidateContainerIdentities(const Containers::ContainerSnapshot& containers,
                                        const world::ActiveRegionLedger& ledger,
                                        const world::GroundObjectStore& ground,
                                        const Ecs::EntityRegistrySnapshot& plants,
                                        std::set<std::uint64_t> ids) {
    for (const auto& [id, object] : ground.objects())
        ids.insert(id);
    // Legacy plant entity ids are runtime handles, not shared persistent identities.
    if (plants.persistent_identity) {
        for (const auto& plant : plants.entities)
            ids.insert(plant.entity_id);
    }
    for (const auto& record : containers.containers) {
        if (record.id >= ledger.next_persistent_id() || !ids.insert(record.id).second)
            return "Corrupt container authority: duplicate or unallocated container ID.";
    }
    return {};
}

namespace {
// Reads the framing of a regional world's container member and admits its identities against
// the loaded region, ground, plant and creature authority. Returns the refusal, or an empty
// string when valid; definition and item tables are checked when the session opens the world.
std::string LoadSavedContainerIdentities(const SavedInputFile& input,
                                         const world::ActiveRegionLedger& ledger,
                                         const world::GroundObjectStore& ground,
                                         const Ecs::EntityRegistrySnapshot& plants,
                                         const SessionRoster* roster,
                                         const std::stop_token& stop) {
    std::string bytes, error;
    Containers::ContainerSnapshot containers;
    if (!input.read(bytes, Containers::kMaxPersistedBytes, stop))
        return "Corrupt container authority: unreadable container state.";
    if (!Containers::ValidateContainerMemberFraming(bytes, error, &containers))
        return "Corrupt container authority: " + error;
    std::set<std::uint64_t> ids;
    if (roster) {
        roster->CollectIds(ids);
    }
    return ValidateContainerIdentities(containers, ledger, ground, plants, std::move(ids));
}

// Reads and validates the saved creature roster against the loaded region,
// ground and plant authority. Returns the refusal, or an empty string when valid.
std::string LoadSavedCreatureRoster(const SavedInputFile& input,
                                    const world::ActiveRegionLedger& ledger,
                                    const world::GroundObjectStore& ground,
                                    const Ecs::EntityRegistrySnapshot& plants,
                                    const std::stop_token& stop,
                                    std::shared_ptr<SessionRoster>& roster) {
    std::string bytes, error;
    if (!input.read(bytes, SessionRoster::MaxBytes(), stop)) {
        return "Corrupt creature authority: missing or invalid roster.";
    }
    roster = ReadCreatures(bytes, error);
    if (!roster || roster->empty() || !roster->Validate(ledger, ground, plants, error)) {
        return error.empty() ? "Corrupt creature authority: missing or invalid roster." : error;
    }
    if (!roster->OwnersPopulated(ledger)) {
        return "Corrupt creature authority: unpopulated owner.";
    }
    return {};
}

// Loads the saved creature roster, then checks container identities against it.
// A null container input means the world keeps no regional containers.
std::string LoadSavedRosterAndContainers(const SavedInputFile& creature_input,
                                         const SavedInputFile* container_input,
                                         const world::ActiveRegionLedger& ledger,
                                         const world::GroundObjectStore& ground,
                                         const Ecs::EntityRegistrySnapshot& plants,
                                         const std::stop_token& stop,
                                         std::shared_ptr<SessionRoster>& roster) {
    if (!creature_input.missing()) {
        std::string error =
            LoadSavedCreatureRoster(creature_input, ledger, ground, plants, stop, roster);
        if (!error.empty())
            return error;
    }
    if (container_input == nullptr)
        return {};
    return LoadSavedContainerIdentities(
        *container_input, ledger, ground, plants, roster.get(), stop);
}
} // namespace

namespace {

void ObserveFarEdit(FarEditInventory* far_edits, ChunkID chunk_id, bool terrain_lattice) {
    if (far_edits && terrain_lattice)
        far_edits->observe(chunk_id, true);
}

} // namespace

// Validate the staged generation against itself, before the index is installed.
// The committed index still describes the prior bytes during this call.
bool WorldSaveService::validate_plant_commit(const std::filesystem::path& save_dir,
                                             std::uint64_t minimum_id,
                                             std::vector<std::string>* errors) {
    std::shared_ptr<PlantSnapshot> decoded;
    if (!ReadPlantMember(decoded, save_dir, errors, {}, false)) {
        return false;
    }
    const auto& plants = *decoded;
    world::ActiveRegionLedger ledger;
    if (!load_active_regions(ledger, save_dir, errors))
        return false;
    if (plants.next_id < minimum_id || (SavedInputFile(active_regions_path(save_dir)).missing() &&
                                        !ledger.reserve_persistent_ids(plants.next_id))) {
        AddError(errors, "Corrupt plant authority: invalid or decreased allocator cursor.");
        return false;
    }
    world::GroundObjectStore ground;
    if (!load_ground_objects(ground, save_dir, ledger.next_persistent_id(), errors) ||
        !GroundObjectsMatchLedger(ground, ledger, ledger.header_tick(), errors))
        return false;
    std::string error;
    if (!ValidateSessionPlants(plants, ledger, ground, error)) {
        AddError(errors, error);
        return false;
    }
    const SavedInputFile creatures(save_dir / kSessionRosterPath);
    if (!creatures.missing()) {
        std::shared_ptr<SessionRoster> roster;
        error = LoadSavedCreatureRoster(creatures, ledger, ground, plants, {}, roster);
        if (!error.empty()) {
            AddError(errors, error);
            return false;
        }
    }
    return true;
}

bool ValidateTraceFieldMember(const std::filesystem::path& save_dir,
                              const std::stop_token& stop,
                              std::string& error) {
    const SavedInputFile trace_input(save_dir / kTraceFieldStatePath);
    if (trace_input.missing())
        return true;
    std::string trace_bytes;
    if (!trace_input.read(trace_bytes, kMaxTraceFieldBytes, stop)) {
        error = stop.stop_requested() ? "Saved-world validation cancelled."
                                      : "Corrupt trace field: unreadable or oversized member.";
        return false;
    }
    std::string trace_error;
    if (!ValidateTraceFieldMemberFraming(trace_bytes, trace_error)) {
        error = "Corrupt trace field: " + trace_error;
        return false;
    }
    return true;
}

namespace {

// Keep the decoded ids, repair budgets and legacy water sources shared across all
// regions. The caller verifies the digests before migrating any of the sources.
struct RegionLoad {
    bool indexed;
    const std::unordered_set<ChunkID>* retain_chunks;
    bool regional_water;
    std::vector<IVec3>* authoritative_inventory;
    std::size_t* decoded_chunk_count;
    bool catalog_only;
    FarEditInventory* far_edits;

    std::map<std::string, MemberDigest> region_digests{};
    std::set<ChunkID> decoded_ids{};
    std::vector<std::shared_ptr<Chunk>> legacy_water{};

    bool Read(WorldStreamingState& state,
              std::vector<std::filesystem::path>& region_files,
              std::vector<std::string>& errors,
              const std::stop_token& stop,
              const auto& reject) {
        constexpr std::size_t kMaxStagedRepairBytes = std::size_t{256} * 1024 * 1024;
        std::size_t staged_repair_bytes = 0;
        const bool promote_legacy_water = !indexed && authoritative_inventory != nullptr;
        // Inspection/decoding uses the existing per-region bounds: 65535 records,
        // 1 GiB decoded work and 64 MiB per record (SavedInputLimits). Migration
        // retains at most 4096 actual water sources plus their destinations.
        constexpr std::size_t kMaxLegacyWaterRecords = 4096;
        std::size_t legacy_bytes = 0;
        std::sort(region_files.begin(), region_files.end());
        for (const auto& path : region_files) {
            if (stop.stop_requested())
                return reject("Saved-world validation cancelled.");
            int rx = 0, rz = 0;
            ParseRegionFileName(path, rx, rz);
            std::vector<RegionRecord> records;
            if (!ReadRegionFile(path, records, &errors, stop))
                return reject("");
            if (indexed) {
                const MemberDigest digest = RegionLod0Fingerprint(path, records);
                if (digest.present)
                    region_digests[RelativeRegionMember(rx, rz)] = digest;
            }
            if (stop.stop_requested())
                return reject("Saved-world validation cancelled.");
            const auto first_legacy_source = legacy_water.size();
            for (const auto& record : records) {
                if (stop.stop_requested())
                    return reject("Saved-world validation cancelled.");
                if (record.lod_level == 0) {
                    // A decoded record carries its own id (DecodeChunkRecord checks it).
                    const bool retain = !retain_chunks || retain_chunks->contains(record.id);
                    // ReadRegionFile has already admitted every header and payload length.
                    // Catalogs need no chunk objects; the index below checks their exact bytes.
                    // Complete validation must still admit cold payloads outside the retain set.
                    if (catalog_only && indexed && !retain) {
                        int chunk_rx = 0, chunk_rz = 0;
                        WorldSaveService::region_coords_for_chunk(
                            Chunk::decode_id(record.id), chunk_rx, chunk_rz);
                        // O(1) work/storage per header (at most 65535 per admitted region).
                        // An id maps to exactly one region; ReadRegionFile rejects duplicate
                        // ids within it. Requiring that region also excludes duplicates across
                        // regions without retaining a world-sized set of skipped ids.
                        if (chunk_rx != rx || chunk_rz != rz)
                            return reject("corrupt chunk region identity or duplicate id: " +
                                          Filesystem::GenericUtf8PathString(path));
                        continue;
                    }
                    std::shared_ptr<Chunk> chunk;
                    ChunkRecordFacts facts;
                    const bool materialize =
                        retain || (regional_water && !indexed) || promote_legacy_water;
                    if (!AdmitChunkRecord(record,
                                          path,
                                          &errors,
                                          facts,
                                          materialize ? &chunk : nullptr,
                                          retain_chunks && retain_chunks->empty() &&
                                              !authoritative_inventory,
                                          true,
                                          indexed))
                        return reject("");
                    // Indexed records can contain unowned legacy water even at Y=0.
                    // Exact-byte facts let valid canonical owners stay cold; every
                    // other regional candidate needs its payload inspected.
                    const bool inspect_legacy_water =
                        regional_water && (facts.coords.y != 0 || !facts.water_owned);
                    const bool repair_owned_flag = authoritative_inventory &&
                                                   (record.flags & kRecordFlagEdited) == 0u &&
                                                   facts.loaded_or_edited;
                    if (!chunk && (inspect_legacy_water || repair_owned_flag) &&
                        !AdmitChunkRecord(
                            record, path, &errors, facts, &chunk, false, false, indexed))
                        return reject("");
                    // Retain promotions and flag repairs until the save that records them commits.
                    // A pure validation (no inventory) re-derives repairs on every load, so it
                    // never retains them, and loads bound the staged repair chunks by bytes.
                    // An already-owned canonical column can validly be dormant.
                    // It needs only the existing flag repair, not legacy migration.
                    const bool unowned_legacy_water = chunk && !chunk->has_water_authority();
                    const bool promoted =
                        chunk &&
                        (promote_legacy_water ? PromoteLegacyWaterRecord(*chunk, record)
                                              : RepairOwnedWaterRecordFlag(*chunk, record));
                    const bool migrate_water =
                        regional_water && chunk &&
                        NeedsLegacyWaterMigration(*chunk, unowned_legacy_water, !indexed);
                    if (migrate_water) {
                        if (legacy_water.size() == kMaxLegacyWaterRecords ||
                            record.uncompressed_size > kMaxStagedRepairBytes - legacy_bytes) {
                            return reject(
                                "Saved-input admission refused: legacy water migration cap.");
                        }
                        legacy_bytes += record.uncompressed_size;
                        legacy_water.push_back(chunk);
                        facts.loaded_or_edited = true;
                    }
                    if (promoted)
                        facts.loaded_or_edited = true;
                    if ((indexed || authoritative_inventory) && !facts.lattice_ok)
                        return reject("corrupt world chunk SDF lattice");
                    int chunk_rx = 0, chunk_rz = 0;
                    WorldSaveService::region_coords_for_chunk(facts.coords, chunk_rx, chunk_rz);
                    if (chunk_rx != rx || chunk_rz != rz || !decoded_ids.insert(record.id).second)
                        return reject("corrupt chunk region identity or duplicate id: " +
                                      Filesystem::GenericUtf8PathString(path));
                    ObserveFarEdit(far_edits, record.id, facts.terrain_lattice);
                    if (authoritative_inventory && facts.loaded_or_edited)
                        authoritative_inventory->push_back(facts.coords);
                    if (decoded_chunk_count)
                        ++*decoded_chunk_count;
                    const bool repaired_only = promoted && !promote_legacy_water;
                    if (repaired_only && authoritative_inventory) {
                        staged_repair_bytes += record.uncompressed_size;
                        if (staged_repair_bytes > kMaxStagedRepairBytes)
                            return reject("Saved-input admission refused: world exceeds the flag "
                                          "repair staging budget");
                    }
                    if (retain || migrate_water ||
                        (promoted && (promote_legacy_water || authoritative_inventory)))
                        state.insert_chunk(chunk);
                    else if (chunk)
                        AdmittedChunkRecordCache().remember_decoded(ChunkRecordKeyOf(record),
                                                                    chunk);
                } else {
                    const auto tier = static_cast<World::FarLodTier>(record.lod_level);
                    if (record.id != World::FarLodStore::tile_record_id(tier, rx, rz))
                        return reject("corrupt far-LOD region identity: " +
                                      Filesystem::GenericUtf8PathString(path));
                    if (!AdmitFarLodRecord(record, rx, rz, &errors))
                        return reject("");
                }
            }
            if (legacy_water.size() != first_legacy_source) {
                // All layers of a column share this container. Resolve cold
                // destinations from the bytes already read, never reopen/scan
                // a region per column. O(records log records), <=4096 targets.
                std::set<ChunkID> targets;
                for (auto i = first_legacy_source; i < legacy_water.size(); ++i) {
                    auto coords = legacy_water[i]->get_coords();
                    coords.y = 0;
                    targets.insert(Chunk::calculate_id(coords));
                }
                for (const auto& record : records) {
                    if (stop.stop_requested()) {
                        return reject("Saved-world validation cancelled.");
                    }
                    if (record.lod_level != 0 || !targets.contains(record.id) ||
                        state.contains_chunk(record.id)) {
                        continue;
                    }
                    if (record.uncompressed_size > kMaxStagedRepairBytes - legacy_bytes) {
                        return reject("Saved-input admission refused: legacy water migration cap.");
                    }
                    legacy_bytes += record.uncompressed_size;
                    ChunkRecordFacts destination_facts;
                    std::shared_ptr<Chunk> destination;
                    if (!AdmitChunkRecord(record,
                                          path,
                                          &errors,
                                          destination_facts,
                                          &destination,
                                          false,
                                          false,
                                          indexed)) {
                        return reject("");
                    }
                    state.insert_chunk(destination);
                }
            }
        }
        return true;
    }
};

} // namespace

bool WorldSaveService::load_world_impl(WorldStreamingState& state,
                                       const std::filesystem::path& save_dir,
                                       std::vector<std::string>& errors,
                                       const std::stop_token& stop,
                                       const std::unordered_set<ChunkID>* retain_chunks,
                                       bool regional_water,
                                       std::vector<IVec3>* authoritative_inventory,
                                       std::size_t* decoded_chunk_count,
                                       bool catalog_only,
                                       bool* payloads_verified,
                                       luminumbra::ai::CreatureSnapshot* creatures,
                                       SimulationPendingState* pending,
                                       FarEditInventory* far_edits) const {
    std::shared_ptr<SessionRoster> roster;
    const detail::SnapshotReadOwnership ownership;
    const SavedJsonReadScope json_reads;
    DecodeCounter().fetch_add(1, std::memory_order_acq_rel);
    ++SaveWork().world_decodes;
    LUMIN_PROFILE_ZONE_N("File world load");
    // Staging lives outside the strict region inventory. Each published file
    // uses its file lock; the snapshot gate excludes partial indexed publication only.
    state.clear();
    if (payloads_verified)
        *payloads_verified = false;
    if (decoded_chunk_count)
        *decoded_chunk_count = 0;
    if (authoritative_inventory)
        authoritative_inventory->clear();
    const auto reject = [&state, &errors, authoritative_inventory, decoded_chunk_count](
                            const std::string& message) {
        state.clear();
        if (decoded_chunk_count)
            *decoded_chunk_count = 0;
        if (authoritative_inventory)
            authoritative_inventory->clear();
        if (!message.empty())
            errors.push_back(message);
        return false;
    };
    try {
        if (stop.stop_requested())
            return reject("Saved-world validation cancelled.");
        const auto metadata_path = save_dir / "world_info.json";
        nlohmann::json metadata;
        bool metadata_missing = false;
        SavedJsonFailure json_failure = SavedJsonFailure::None;
        if (!ReadSavedJson(metadata_path,
                           SavedInputLimits::kMetadataBytes,
                           metadata,
                           metadata_missing,
                           true,
                           &json_failure,
                           stop) ||
            (!metadata_missing && !AdmitMetadata(metadata)))
            return reject(
                json_failure == SavedJsonFailure::Cancelled ? "Saved-world validation cancelled."
                : json_failure == SavedJsonFailure::Malformed ||
                        json_failure == SavedJsonFailure::Unreadable
                    ? (json_failure == SavedJsonFailure::Malformed
                           ? "corrupt world metadata: invalid JSON"
                           : "corrupt world metadata: unreadable or non-regular input")
                    : "Saved-input admission refused: unreadable or oversized world metadata.");
        if (stop.stop_requested())
            return reject("Saved-world validation cancelled.");
        if (!metadata_missing) {
            const auto metadata_error = CheckMetadataValue(metadata);
            if (!metadata_error.empty())
                return reject(metadata_error);
        }
        nlohmann::json manifest;
        bool manifest_missing = false;
        std::string manifest_bytes;
        if (!ReadSavedJson(world_manifest_path(save_dir),
                           SavedInputLimits::kManifestBytes,
                           manifest,
                           manifest_missing,
                           false,
                           &json_failure,
                           stop,
                           FormatGate{}.stable() ? &manifest_bytes : nullptr))
            return reject(json_failure == SavedJsonFailure::Cancelled
                              ? "Saved-world validation cancelled."
                          : json_failure == SavedJsonFailure::Limit
                              ? "Saved-input admission refused: world manifest compatibility limit."
                              : "corrupt or unreadable world manifest");
        if (!manifest_missing) {
            const auto manifest_error = CheckManifestValue(manifest, manifest_bytes);
            if (!manifest_error.empty())
                return reject(manifest_error);
        }
        SnapshotIndex snapshot_index;
        if (!read_snapshot_index(save_dir, snapshot_index, &errors, stop))
            return reject("inconsistent snapshot: corrupt snapshot index");
        if (!World::ValidateFarOverlayDirectory(save_dir, &errors, &snapshot_index, stop))
            return reject("");
        const bool indexed = snapshot_index.generation != 0;
        const bool requires_index =
            (!metadata_missing && (metadata.at("container_version") == kIndexedMetadataVersion ||
                                   metadata.contains("snapshotFormat"))) ||
            (!manifest_missing && manifest.at("schema") == kIndexedWorldManifestSchema);
        if (!indexed && requires_index)
            return reject("inconsistent snapshot: index missing");
        auto inventory =
            ReadWorldPersistenceInventory(save_dir, stop, !metadata_missing || !manifest_missing);
        if (!inventory.directories_present)
            return false;
        SimulationPendingState staged_pending;
        MemberDigest pending_digest;
        if (const auto refused = AdmitPendingMember(save_dir,
                                                    snapshot_index,
                                                    indexed,
                                                    pending != nullptr,
                                                    staged_pending,
                                                    pending_digest,
                                                    stop);
            !refused.empty())
            return reject(refused);
        if (!inventory.present) {
            // An index-only region directory is still an indexed snapshot: verify it before
            // reporting a clean miss, or tampered metadata/energy would go unnoticed.
            if (indexed) {
                const std::string mismatch =
                    VerifySnapshotIndex(save_dir, snapshot_index, {}, pending_digest, stop);
                if (stop.stop_requested())
                    return reject("Saved-world validation cancelled.");
                if (!mismatch.empty())
                    return reject("inconsistent snapshot: " + mismatch);
            }
            return false;
        }
        RegionLoad regions{indexed,
                           retain_chunks,
                           regional_water,
                           authoritative_inventory,
                           decoded_chunk_count,
                           catalog_only,
                           far_edits};
        if (!regions.Read(state, inventory.region_files, errors, stop, reject))
            return false;
        {
            const std::shared_lock pair(ClockPairPublicationMutex());
            world::ActiveRegionLedger ledger;
            if (!load_active_regions(ledger,
                                     save_dir,
                                     &errors,
                                     world::WorldClock{0, world::WorldCalendar::Legacy()},
                                     stop))
                return reject("");
            if (stop.stop_requested())
                return reject("Saved-world validation cancelled.");
            if (PublicationFilesystem::exists(active_regions_path(save_dir))) {
                world::WorldClock clock;
                bool required = false;
                if (!read_clock_metadata(
                        save_dir, clock, required, &errors, nullptr, nullptr, nullptr, stop))
                    return reject("");
                if (stop.stop_requested())
                    return reject("Saved-world validation cancelled.");
                if (ledger.header_tick() > clock.tick())
                    return reject(world::ActiveRegionLedger::kCorruptMessage);
            }
            if (!validate_ground_objects(save_dir, ledger, &errors, stop) ||
                !validate_field_pages(save_dir, ledger, &errors, stop) ||
                !ValidateRegionalEnergy(save_dir, ledger, &errors, stop))
                return reject("");
            std::string trace_error;
            if (!ValidateTraceFieldMember(save_dir, stop, trace_error))
                return reject(trace_error);
            world::ExploredAreaRecord explored;
            std::string explored_error;
            if (!ReadExploredAreaMember(
                    save_dir, stop, kTerrainGenerationRevision, explored, explored_error))
                return reject(explored_error);
            world::DiscoveredPlaces places;
            std::string places_error;
            if (!ReadDiscoveredPlacesMember(save_dir, stop, places, places_error))
                return reject(places_error);
            const SavedInputFile creature_input(save_dir / kSessionRosterPath);
            const SavedInputFile container_input(save_dir / Containers::kContainerStatePath);
            // Only a regional world draws container ids from the ledger's allocator.
            const bool regional_containers =
                !container_input.missing() &&
                PublicationFilesystem::exists(active_regions_path(save_dir));
            if (indexed || regional_containers || !creature_input.missing() ||
                !SavedInputFile(plant_entities_path(save_dir)).missing() ||
                !SavedInputFile(plant_identities_path(save_dir)).missing()) {
                std::shared_ptr<PlantSnapshot> decoded;
                if (!ReadPlantMember(decoded, save_dir, &errors, stop, true)) {
                    return reject("");
                }
                const auto& plants = *decoded;
                if (!indexed)
                    return reject("Corrupt plant authority: missing snapshot index.");
                if (SavedInputFile(active_regions_path(save_dir)).missing() &&
                    !ledger.reserve_persistent_ids(plants.next_id))
                    return reject("Corrupt plant authority: invalid allocator.");
                world::GroundObjectStore ground;
                if (!load_ground_objects(
                        ground, save_dir, ledger.next_persistent_id(), &errors, stop))
                    return reject("");
                std::string plant_error;
                if (!ValidateSessionPlants(plants, ledger, ground, plant_error))
                    return reject(plant_error);
                const std::string identity_error =
                    LoadSavedRosterAndContainers(creature_input,
                                                 regional_containers ? &container_input : nullptr,
                                                 ledger,
                                                 ground,
                                                 plants,
                                                 stop,
                                                 roster);
                if (!identity_error.empty())
                    return reject(identity_error);
            }
        }
        if (stop.stop_requested())
            return reject("Saved-world validation cancelled.");
        if (indexed) {
            const std::string mismatch = VerifySnapshotIndex(
                save_dir, snapshot_index, regions.region_digests, pending_digest, stop);
            if (stop.stop_requested())
                return reject("Saved-world validation cancelled.");
            if (!mismatch.empty())
                return reject("inconsistent snapshot: " + mismatch);
        }
        // The last payload reader has closed. Cancellation at that boundary
        // must discard the staged chunks just like cancellation during a read.
        if (stop.stop_requested())
            return reject("Saved-world validation cancelled.");
        // Stable packed-id order also makes the selected fallback independent
        // of container order. Admission covers every source before any publication.
        auto& legacy_water = regions.legacy_water;
        if (!legacy_water.empty()) {
            std::sort(
                legacy_water.begin(), legacy_water.end(), [](const auto& lhs, const auto& rhs) {
                    return lhs->get_id() < rhs->get_id();
                });
            MigrateLegacyWaterColumns(state, legacy_water);
            if (stop.stop_requested()) {
                return reject("Saved-world validation cancelled.");
            }
        }
        if (pending)
            *pending = std::move(staged_pending);
        if (creatures) {
            if (auto* checkpoint = CurrentCheckpoint();
                checkpoint && checkpoint->creatures == roster) {
                checkpoint->creatures.reset();
            }
            if (roster) {
                roster->MoveTo(*creatures);
            } else {
                SessionRoster{}.MoveTo(*creatures);
            }
        }
        if (payloads_verified)
            *payloads_verified = !indexed;
        return true;
    } catch (const WorldPersistenceRefusal& failure) {
        return reject(failure.what());
    } catch (const std::exception& e) {
        return reject(std::string("corrupt or unreadable world persistence: ") + e.what());
    }
}

bool WorldSaveService::load_world(WorldStreamingState& state,
                                  const std::filesystem::path& save_dir,
                                  std::vector<std::string>& errors,
                                  const std::stop_token& stop,
                                  const std::unordered_set<ChunkID>* retain_chunks,
                                  std::vector<IVec3>* authoritative_inventory,
                                  std::size_t* decoded_chunk_count,
                                  bool regional_water,
                                  luminumbra::ai::CreatureSnapshot* creatures,
                                  SimulationPendingState* pending) const {
    if constexpr (FormatGate{}.stable()) {
        WorldStreamingState staged;
        std::vector<IVec3> inventory;
        std::size_t count = 0;
        if (!load_world_impl(staged,
                             save_dir,
                             errors,
                             stop,
                             retain_chunks,
                             regional_water,
                             authoritative_inventory ? &inventory : nullptr,
                             decoded_chunk_count ? &count : nullptr,
                             false,
                             nullptr,
                             creatures,
                             pending))
            return false;
        state.replace_with(staged);
        if (authoritative_inventory)
            *authoritative_inventory = std::move(inventory);
        if (decoded_chunk_count)
            *decoded_chunk_count = count;
        return true;
    }
    return load_world_impl(state,
                           save_dir,
                           errors,
                           stop,
                           retain_chunks,
                           regional_water,
                           authoritative_inventory,
                           decoded_chunk_count,
                           false,
                           nullptr,
                           creatures,
                           pending);
}

std::string WorldSaveService::world_hash(const WorldStreamingState& state,
                                         std::uint64_t water_sim_cursor) const {
    return ComputeWorldStreamingStateHash(state, water_sim_cursor);
}

WorldSaveDirtyReport WorldSaveService::save_dirty_chunks(WorldStreamingState& state,
                                                         const std::filesystem::path& save_dir,
                                                         std::vector<std::string>* errors,
                                                         bool acknowledge_dirty) const {
    const SaveGuard guard;
    WorldSaveDirtyReport report;
    report.chunks_total = state.size();

    const std::vector<ChunkID> dirty_ids = state.dirty_chunk_ids();
    report.chunks_dirty = dirty_ids.size();
    if (dirty_ids.empty()) {
        return report;
    }

    std::vector<std::shared_ptr<Chunk>> covered;
    covered.reserve(dirty_ids.size());
    std::set<std::pair<int, int>> dirty_regions;
    for (const auto id : dirty_ids)
        if (auto chunk = state.find_chunk(id)) {
            int rx = 0, rz = 0;
            region_coords_for_chunk(chunk->get_coords(), rx, rz);
            dirty_regions.emplace(rx, rz);
            covered.push_back(std::move(chunk));
        }
    // Region selection is unchanged. Water-dirty siblings in a rewritten region are re-encoded
    // with it, so they join the acknowledgement set.
    for (auto& chunk : state.snapshot_chunks())
        if (chunk && !chunk->is_voxel_data_dirty() && chunk->is_water_state_dirty()) {
            int rx = 0, rz = 0;
            region_coords_for_chunk(chunk->get_coords(), rx, rz);
            if (dirty_regions.contains({rx, rz}))
                covered.push_back(std::move(chunk));
        }
    auto acknowledge = chunk_save_acknowledgement(covered);
    PreparedWorldWrite prepared;
    if (!prepared.prepare(state, save_dir, true, errors) ||
        !prepared.publish(errors, &report.regions_written))
        return report;

    if (acknowledge_dirty) {
        if (auto* transaction = SaveTransaction::active_for(save_dir))
            transaction->defer_until_commit(std::move(acknowledge));
        else
            acknowledge();
    }
    report.saved = true;
    return report;
}

struct WorldSaveService::PreparedWorldWrite::Data {
    SaveOwnership ownership;
    std::filesystem::path save_dir;
    std::map<std::filesystem::path, std::vector<RegionRecord>> regions;
    bool write_manifest = false;
    std::vector<std::filesystem::path> unchanged_regions;
    // Live chunks whose canonical state equals the record this write leaves in their
    // region, changed or not. A far bake reads their lattices without a record decode.
    std::map<ChunkID, std::shared_ptr<Chunk>> resident;
};

WorldSaveService::PreparedWorldWrite::PreparedWorldWrite() = default;
WorldSaveService::PreparedWorldWrite::~PreparedWorldWrite() = default;

bool WorldSaveService::PreparedWorldWrite::prepare(const WorldStreamingState& state,
                                                   const std::filesystem::path& save_dir,
                                                   bool dirty_only,
                                                   std::vector<std::string>* errors) {
    m_data.reset();
    auto candidate = std::make_unique<Data>();
    candidate->save_dir = save_dir;
    try {
        if (!validate_save(save_dir, errors))
            return false;
        auto& pending = PendingChunkAdmissions();
        const auto* checkpoint = pending ? pending->checkpoint : nullptr;
        // Only the private, immutable output of add_chunk has already passed the strict
        // decoder and the canonical round trip. An unrelated save on this thread has not.
        const bool staging = checkpoint && checkpoint->chunks && &*checkpoint->chunks == &state;
        std::set<std::pair<int, int>> dirty_regions;
        if (dirty_only) {
            for (const auto id : state.dirty_chunk_ids()) {
                if (const auto chunk = state.find_chunk(id)) {
                    int rx = 0, rz = 0;
                    region_coords_for_chunk(chunk->get_coords(), rx, rz);
                    dirty_regions.emplace(rx, rz);
                }
            }
        }
        if (dirty_only && dirty_regions.empty()) {
            m_data = std::move(candidate);
            return true;
        }
        // Group the chunks to persist by region (deterministic order).
        std::map<std::pair<int, int>, std::vector<std::shared_ptr<Chunk>>> regions;
        for (const auto& chunk : state.snapshot_chunks()) {
            if (!chunk) {
                continue;
            }
            int rx = 0;
            int rz = 0;
            region_coords_for_chunk(chunk->get_coords(), rx, rz);
            if (!dirty_only || dirty_regions.contains({rx, rz}))
                regions[{rx, rz}].push_back(chunk);
            else if (chunk->has_terrain_authority() && !chunk->sdf_data.empty())
                candidate->resident[chunk->get_id()] = chunk; // clean region: record is current
        }

        for (auto& [region_coords, region_chunks] : regions) {
            const std::filesystem::path path =
                region_file_path(save_dir, region_coords.first, region_coords.second);
            const detail::RegionFileWriteGuard transaction(path);

            // Merge with existing on-disk records: chunks absent from memory
            // and far-LOD tile records (lod_level > 0) are preserved
            // verbatim; records for the chunks being written are replaced.
            std::vector<RegionRecord> records;
            if (!ReadRegionFile(path, records, errors, {}, true))
                return false;
            const bool fresh = staging && records.empty();
            std::map<std::pair<std::uint8_t, std::uint64_t>, std::size_t> record_index;
            for (std::size_t i = 0; i < records.size(); ++i) {
                record_index[{records[i].lod_level, records[i].id}] = i;
            }

            // What DecodeChunkRecord will find in each record encoded here. Admitted only
            // after the region passes the writer limits that decoding also enforces.
            struct EncodedChunk {
                std::size_t offset;
                ChunkRecordFacts facts;
                std::string inputs;
            };
            std::vector<EncodedChunk> encoded;
            std::vector<std::shared_ptr<Chunk>> verified;
            bool changed = !std::is_sorted(records.begin(),
                                           records.end(),
                                           [](const RegionRecord& lhs, const RegionRecord& rhs) {
                                               return std::pair{lhs.lod_level, lhs.id} <
                                                      std::pair{rhs.lod_level, rhs.id};
                                           });
            encoded.reserve(region_chunks.size());
            std::vector<ChunkEncodeWork> work;
            work.reserve(region_chunks.size());
            for (const auto& chunk : region_chunks) {
                RegionRecord record;
                record.id = chunk->get_id();
                record.lod_level = 0;

                std::uint8_t previous_flags = 0;
                const auto existing = record_index.find({record.lod_level, record.id});
                if (existing != record_index.end()) {
                    previous_flags = records[existing->second].flags;
                }
                record.flags = ChunkRecordFlags(*chunk, previous_flags);

                if (existing != record_index.end() && record.flags == previous_flags &&
                    AdmittedChunkRecordCache().matches_serialized(
                        ChunkRecordKeyOf(records[existing->second]),
                        ChunkSnapshotInputBytes(*chunk))) {
                    verified.push_back(chunk);
                    continue;
                }
                const bool water_authority = chunk->has_water_authority();
                work.push_back({chunk, std::move(record), std::string{}, water_authority});
                if (fresh) {
                    work.back().checkpoint_payload = checkpoint->payloads.at(chunk->get_id());
                    work.back().strict_water_valid = true;
                }
            }

            EncodeChunkRecords(work);

            for (auto& item : work) {
                for (auto& error : item.errors)
                    AddError(errors, std::move(error));
                if (item.exception)
                    std::rethrow_exception(item.exception);
                if (!item.success)
                    return false;
                const auto& chunk = item.chunk;
                auto& record = item.record;
                auto& inputs = item.inputs;
                const auto water_authority = item.water_authority;
                const auto existing = record_index.find({record.lod_level, record.id});
                // Non-finite values serialize as null, which decoding rejects; a concurrent
                // authority change leaves the encoded field unknown. Both stay with a real decode.
                if (water_authority == chunk->has_water_authority() && !item.has_null) {
                    // The cache takes the captured bytes themselves, so the merge never holds a
                    // second copy of a region's inputs. Inputs released for the budget stay empty.
                    std::string cached =
                        !inputs.empty() && inputs == ChunkSnapshotInputBytes(*chunk)
                            ? std::move(inputs)
                            : std::string{};
                    encoded.push_back(
                        {existing != record_index.end() ? existing->second : records.size(),
                         ChunkRecordFacts{
                             chunk->get_coords(),
                             SdfLatticeAdmissible(*chunk),
                             water_authority || (record.flags & kRecordFlagEdited) != 0u,
                             item.strict_water_valid,
                             water_authority,
                             !chunk->sdf_data.empty() &&
                                 (chunk->has_terrain_authority() ||
                                  (!water_authority && (record.flags & kRecordFlagEdited) != 0u))},
                         std::move(cached)});
                    verified.push_back(chunk);
                }
                std::string().swap(inputs);

                if (existing != record_index.end()) {
                    changed = changed || ChunkRecordKeyOf(records[existing->second]) !=
                                             ChunkRecordKeyOf(record);
                    records[existing->second] = std::move(record);
                } else {
                    changed = true;
                    record_index[{record.lod_level, record.id}] = records.size();
                    records.push_back(std::move(record));
                }
            }

            if (!AdmitRegionWrite(records, errors))
                return false;
            for (const auto& entry : encoded) {
                const auto& record = records[entry.offset];
                AdmittedChunkRecordCache().remember(
                    ChunkRecordKeyOf(record), entry.facts, entry.inputs);
                if (fresh && pending) {
                    // As in DecodeChunkRecord. The retaining read must still match the entire
                    // header and compressed payload. Over budget it decodes normally.
                    if (auto chunk = state.find_chunk(record.id)) {
                        ApplyRecordFlags(*chunk, record.flags);
                        pending->retain(record, entry.facts, chunk);
                    }
                }
            }
            for (auto& chunk : verified) {
                if (chunk->has_terrain_authority() && !chunk->sdf_data.empty())
                    candidate->resident[chunk->get_id()] = std::move(chunk);
            }
            if (changed)
                candidate->regions.emplace(path, std::move(records));
            else
                candidate->unchanged_regions.push_back(path);
        }
        candidate->write_manifest = !dirty_only || !regions.empty();
        m_data = std::move(candidate);
        return true;
    } catch (const std::exception& error) {
        AddError(errors, std::string("failed to prepare world region files: ") + error.what());
        return false;
    }
}

bool WorldSaveService::PreparedWorldWrite::publish(std::vector<std::string>* errors,
                                                   std::size_t* regions_written) {
    auto prepared = std::move(m_data);
    if (!prepared) {
        AddError(errors, "world write has not been prepared or was already consumed");
        return false;
    }
    if (regions_written)
        *regions_written = 0;
    if (!prepared->write_manifest)
        return true;
    try {
        std::vector<std::string> members;
        for (const auto& [path, records] : prepared->regions) {
            (void)records;
            members.push_back(
                Filesystem::GenericUtf8PathString(path.lexically_relative(prepared->save_dir)));
        }
        TransactionScope scope(prepared->save_dir, members, errors);
        if (!scope.ok())
            return false;
        // Indexed writers already own the batch, including through commit.
        // A nested batch would outlive an implicit transaction's commit and
        // retain its destroyed predecessor. Legacy writers still need a scope.
        std::optional<detail::AncestorFlushBatch> directory_flushes;
        if (!scope.engaged())
            directory_flushes.emplace(prepared->save_dir);
        for (const auto& path : prepared->unchanged_regions)
            ReclaimAbandonedStaging(region_staging_path(path), true);
        // Reclaim before incoming staging accumulates. Repeating these scans
        // during staging would inspect earlier members' temps quadratically.
        if (scope.engaged()) {
            for (const auto& [path, records] : prepared->regions) {
                (void)records;
                ReclaimAbandonedStaging(region_staging_path(path), true);
            }
        }
        MemberPublicationBatch publications(scope.engaged());
        auto* facts = scope.engaged() ? SaveFactsScope::active_for(prepared->save_dir) : nullptr;
        for (auto& [path, records] : prepared->regions) {
            if (!WriteRegionFile(path, records, errors, !scope.engaged()))
                return false;
            // Reuse the admissions from the staged region's digest. A rejected
            // record still counts as staged work and the transaction rolls back.
            if (facts) {
                for (const auto& record : records) {
                    if (record.lod_level != 0)
                        continue;
                    ChunkRecordFacts admitted;
                    if ((record.flags & kRecordFlagEdited) != 0u &&
                        !AdmitChunkRecord(record, path, errors, admitted, nullptr))
                        return false;
                    facts->m_far_edits.observe(record.id, admitted.terrain_lattice);
                }
            }
        }
        // Retain after every observation, so a record seen again drops its old lattice.
        if (facts) {
            for (const auto& [id, chunk] : prepared->resident)
                facts->m_far_edits.retain_resident(id, chunk);
        }
        if (!WriteWorldManifest(world_manifest_path(prepared->save_dir), errors) ||
            !publications.publish(errors))
            return false;
        if (!scope.commit(errors))
            return false;
        if (regions_written)
            *regions_written = prepared->regions.size() + prepared->unchanged_regions.size();
        return true;
    } catch (const std::exception& error) {
        AddError(errors, std::string("failed to write world region files: ") + error.what());
        return false;
    }
}

} // namespace Luminumbra::Persistence
