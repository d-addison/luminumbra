#include "SaveTransaction.h"
#include "PublicationFilesystem.h"
#include "SimulationPendingState.h"
#include "core/CaptureContentPaths.h"
#include "core/FilesystemPath.h"

#include "CreatedWorldArtifacts.h"
#include "RecoveryDurability.h"
#include "RegionWriteWatch.h"
#include "SavedInputFile.h"
#include "SavedInputLimits.h"
#include "SavedJsonAdmission.h"
#include "WorkerBoundary.h"
#include "WorldSaveService.h"
#include "fields/EnergyFieldState.h"
#include "world/FarAuthorityOverlay.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace Luminumbra::Persistence {

namespace PublicationFilesystem {
namespace {
using SaveVolumeProbe = SaveVolume (*)(const fs::path&);
std::atomic<SaveVolumeProbe>& SaveVolumeProbeForTesting() {
    static std::atomic<SaveVolumeProbe> probe{nullptr};
    return probe;
}

SaveVolume ProbeSaveVolume(const fs::path& path) {
#if defined(_WIN32)
    std::error_code error;
    auto directory = Filesystem::AbsolutePath(path, error);
    if (error)
        return SaveVolume::Unknown;
    directory = Filesystem::LexicallyNormalPath(directory);
    // Opening the nearest existing directory follows volume mount points and
    // junctions. Drive letters alone do not identify the save volume.
    while (!directory.empty()) {
        const auto native = Filesystem::NativeFilePath(directory, error);
        if (error)
            return SaveVolume::Unknown;
        const Luminumbra::Persistence::Detail::WindowsPublicationHandle handle(
            ::CreateFileW(native.c_str(),
                          FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr,
                          OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS,
                          nullptr));
        if (handle.get() != INVALID_HANDLE_VALUE) {
            std::array<wchar_t, 64> name{};
            if (!::GetVolumeInformationByHandleW(handle.get(),
                                                 nullptr,
                                                 0,
                                                 nullptr,
                                                 nullptr,
                                                 nullptr,
                                                 name.data(),
                                                 static_cast<DWORD>(name.size())))
                return SaveVolume::Unknown;
            const std::wstring_view filesystem(name.data());
            if (filesystem == L"ReFS")
                return SaveVolume::ReFS;
            BY_HANDLE_FILE_INFORMATION info{};
            if (!::GetFileInformationByHandle(handle.get(), &info) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                return SaveVolume::Unknown;
            // Windows directory barriers are supplied by the bound-file and
            // receipt protocol. Only local NTFS can qualify those receipts.
            if (filesystem == L"NTFS" && detail::VolumeIdentityFromHandle(handle.get()).known())
                return SaveVolume::Supported;
            return SaveVolume::Unsupported;
        }
        const DWORD failure = ::GetLastError();
        const auto parent = directory.parent_path();
        if ((failure != ERROR_FILE_NOT_FOUND && failure != ERROR_PATH_NOT_FOUND) ||
            parent == directory)
            break;
        directory = parent;
    }
    return SaveVolume::Unknown;
#else
    (void)path;
    return SaveVolume::Supported;
#endif
}
} // namespace

void set_save_volume_probe_for_testing(SaveVolume (*probe)(const fs::path&)) {
    SaveVolumeProbeForTesting().store(probe, std::memory_order_release);
}

const char* SaveVolumeError(const fs::path& path) {
    const auto probe = SaveVolumeProbeForTesting().load(std::memory_order_acquire);
    switch (probe ? probe(path) : ProbeSaveVolume(path)) {
        case SaveVolume::Supported:
            return nullptr;
        case SaveVolume::ReFS:
            return "Save root refused: ReFS (Dev Drive) cannot provide qualified snapshot journal "
                   "barriers. Use a local NTFS save root.";
        case SaveVolume::Unsupported:
            return "Save root refused: Windows snapshot publishing requires a local NTFS volume.";
        case SaveVolume::Unknown:
            return "Save root refused: could not verify the Windows save volume. Use an accessible "
                   "local NTFS save root.";
    }
    return "Save root refused: unknown save volume capability.";
}
} // namespace PublicationFilesystem

class TransactionOwnership {
public:
    explicit TransactionOwnership(const fs::path& save_dir)
        : m_ancestors(save_dir) {}

private:
    WorldSaveService::SaveOwnership m_writer;
    detail::SnapshotWriteOwnership m_snapshot;
    detail::AncestorFlushBatch m_ancestors;
};

namespace {

constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;
constexpr std::size_t kHashBlockBytes = 64u * 1024u;
#if defined(_WIN32)
constexpr bool kNeedsFileReceipts = true;
#else
constexpr bool kNeedsFileReceipts = false;
#endif

// File timestamps come from a coarse kernel clock: two writes inside one tick can leave
// identical change times. A digest recorded for a file whose stamp is not older than this
// window before validation started (or lies in the future) cannot be bound to the file by
// its version: a later same-size write with a restored mtime could keep the version unchanged.
// Only a continuous observation of the writer's file can qualify such a digest for reuse.
// The window is wider than any supported timestamp granularity.
constexpr std::int64_t kWrittenDigestRacyWindowNs = 2'000'000'000;

std::atomic<std::int64_t>& WrittenDigestClockOffsetNs() {
    static std::atomic<std::int64_t> offset{0};
    return offset;
}

std::int64_t WrittenDigestNowNs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() +
           WrittenDigestClockOffsetNs().load(std::memory_order_acquire);
}

// Version layout: [4] = mtime, [6] = change time. POSIX stores seconds and nanoseconds in
// adjacent slots; Windows stores a FILETIME (100 ns ticks since 1601) in the first slot.
std::int64_t VersionStampNs(const std::array<std::uint64_t, 8>& version, std::size_t index) {
#if defined(_WIN32)
    constexpr std::int64_t kUnixEpochFiletime = 116444736000000000;
    return (static_cast<std::int64_t>(version[index]) - kUnixEpochFiletime) * 100;
#else
    return static_cast<std::int64_t>(version[index]) * 1'000'000'000 +
           static_cast<std::int64_t>(version[index + 1]);
#endif
}

bool WrittenDigestIsRacy(const std::array<std::uint64_t, 8>& version, std::int64_t recorded_at) {
    const std::int64_t newest = std::max(VersionStampNs(version, 4), VersionStampNs(version, 6));
    return recorded_at - newest < kWrittenDigestRacyWindowNs;
}

SaveTransaction*& ActiveTransaction() {
    static thread_local SaveTransaction* active = nullptr;
    return active;
}

SnapshotStepHook& StepHook() {
    static SnapshotStepHook hook = nullptr;
    return hook;
}

std::atomic<std::uint64_t>& ObservationRevision() {
    static std::atomic<std::uint64_t> revision{0};
    return revision;
}

void AddError(std::vector<std::string>* errors, const std::string& message) {
    if (errors) {
        errors->push_back(message);
    }
}

std::uint64_t Fnv1aUpdate(std::uint64_t hash, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::string HexFnv64(std::uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

bool ParseHex64(std::string_view text, std::uint64_t& out) {
    if (text.size() != 16) {
        return false;
    }
    std::uint64_t value = 0;
    for (char c : text) {
        std::uint64_t digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<std::uint64_t>(c - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    out = value;
    return true;
}

bool AllDigits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool IsTemporaryName(std::string_view name, const fs::path& prefix_path, bool ledger) {
    const auto prefix = Filesystem::GenericUtf8PathString(prefix_path) + ".tmp.";
    if (!name.starts_with(prefix))
        return false;
    name.remove_prefix(prefix.size());
    const auto process_end = name.find('.');
    if (process_end == std::string_view::npos || !AllDigits(name.substr(0, process_end)))
        return false;
    name.remove_prefix(process_end + 1);
    const auto sequence_end = name.find('.');
    if (sequence_end == std::string_view::npos)
        return AllDigits(name);
    if (!ledger || !AllDigits(name.substr(0, sequence_end)))
        return false;
    name.remove_prefix(sequence_end + 1);
    // Ledger staging adds exactly 128 bits of lowercase hexadecimal entropy.
    // Sidecar extensions and extra path components are never payload names.
    return name.size() == 32 && std::all_of(name.begin(), name.end(), [](char unit) {
               return (unit >= '0' && unit <= '9') || (unit >= 'a' && unit <= 'f');
           });
}

// Optional leading '-' followed by 1 to 10 decimal digits.
bool IsRegionCoordinate(std::string_view text) {
    if (!text.empty() && text.front() == '-') {
        text.remove_prefix(1);
    }
    return text.size() <= 10 && AllDigits(text);
}

bool IsUndoName(const std::string& undo) {
    if (undo.empty()) {
        return true;
    }
    constexpr std::string_view kPrefix = "undo/";
    if (undo.size() <= kPrefix.size() || undo.compare(0, kPrefix.size(), kPrefix) != 0) {
        return false;
    }
    return AllDigits(std::string_view(undo).substr(kPrefix.size()));
}

const nlohmann::json* Field(const nlohmann::json& object, const char* key) {
    if (!object.is_object()) {
        return nullptr;
    }
    auto it = object.find(key);
    return it == object.end() ? nullptr : &(*it);
}

// Undo payloads obey the largest shipping member bound. JSON control records
// use the stricter index budget. All lengths are admitted before allocation.
constexpr std::uint64_t kMaxUndoBytes = SavedInputLimits::kRegionCompressedAggregateBytes + 8ull +
                                        SavedInputLimits::kRegionRecords * 18ull;

bool SamePath(const fs::path& lhs, const fs::path& rhs) {
    std::error_code ec;
    fs::path lhs_canonical = Filesystem::WeaklyCanonicalPath(lhs, ec);
    if (ec) {
        return false;
    }
    fs::path rhs_canonical = Filesystem::WeaklyCanonicalPath(rhs, ec);
    if (ec) {
        return false;
    }
    return Filesystem::PathSpellingEqual(lhs_canonical, rhs_canonical);
}

// Resolve both spellings exactly as active_for does, but do not follow the leaf: a
// substituted member symlink must be refused by the native publication checks.
bool RelativePublicationPath(const fs::path& root, const fs::path& path, std::string& relative) {
    std::error_code error;
    const auto canonical_root = Filesystem::WeaklyCanonicalPath(root, error);
    if (error || path.empty())
        return false;
    const auto parent = Filesystem::WeaklyCanonicalPath(
        path.has_parent_path() ? path.parent_path() : fs::path("."), error);
    if (error)
        return false;
    const auto canonical_path = parent / path.filename();
    auto component = canonical_path.begin();
    for (const auto& root_component : canonical_root) {
        if (component == canonical_path.end() ||
            !Filesystem::PathSpellingEqual(root_component, *component++))
            return false;
    }
    fs::path suffix;
    for (; component != canonical_path.end(); ++component) {
        if (*component == ".." || *component == ".")
            return false;
        suffix /= *component;
    }
    relative = Filesystem::GenericUtf8PathString(suffix);
    return !relative.empty();
}

// Devel stages outside strict save inventories. Legacy-looking temporary names
// inside a save have no ownership proof, so refuse them without deleting data.
bool ValidateTemporaryInventory(const fs::path& save_dir) {
    // The save root is devel's neutral staging area and is not a strict inventory.
    const std::array<fs::path, 1> directories = {save_dir / "chunks" / "region"};
    for (const fs::path& directory : directories) {
        std::error_code ec;
        auto it = PublicationFilesystem::DirectoryEntries(directory, ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory)
                continue;
            return false;
        }
        std::size_t count = 0;
        // The snapshot member ceiling also caps recovery inventory work.
        for (const PublicationFilesystem::DirectoryIterator end; it != end; it.increment(ec)) {
            if (ec || count++ == kMaxSnapshotMembers)
                return false;
            if (Filesystem::GenericUtf8PathString(it->path().filename()).find(".tmp.") !=
                std::string::npos)
                return false;
        }
        if (ec)
            return false;
    }
    return true;
}

// Nearest ancestor of `directory` (inclusive) that exists, for flushing entries under directories
// that a crashed first transaction never created.
fs::path NearestExistingDirectory(fs::path directory) {
    std::error_code ec;
    while (!directory.empty() && !PublicationFilesystem::exists(directory, ec)) {
        const fs::path parent = directory.parent_path();
        if (parent == directory) {
            break;
        }
        directory = parent;
    }
    return directory;
}

struct JournalEntry {
    std::string path;
    std::string action; // "replace" | "create"
    std::uint64_t prev_bytes = 0;
    std::uint64_t prev_fnv64 = 0;
    std::string undo; // "undo/<n>", empty for create
    std::array<std::uint64_t, 3> previous_identity{};
    std::array<std::uint64_t, 3> installed_identity{};
    std::array<std::uint64_t, 3> incoming_identity{};
    std::array<std::uint64_t, 3> restored_identity{};
    std::array<std::uint64_t, 3> undo_identity{};
    std::array<std::uint64_t, 3> rollback_retired_identity{};
    std::string undo_temporary;
    std::string incoming_temporary;
    std::string restored_temporary;
    // Derived from preceding records, without changing the journal encoding.
    bool installed_from_incoming = false;
    // Live rollback also checks publication stamps. Recovery retains its journal byte checks.
    std::array<SavedInputFile::Version, 3> live_versions{};
};

struct RetirementReceipt {
    std::string path;
    std::uint64_t generation = 0;
    detail::NamespaceReceipt completion;
    bool directory = false;
    bool absent_only = false;
    bool retired = false;
    // Derived from an explicit reset record; no extra encoded field.
    bool reset = false;
    // Preparation-only source for a not-yet-published private slot; never serialized.
    fs::path source_path{};
    // A later ownership entry binds this destination to another publication.
    // Derived from record order, without changing the journal encoding.
    bool superseded = false;
};

std::uint64_t PendingReceiptBytes(const RetirementReceipt& receipt) {
    // At most kMaxSnapshotMembers paths of kMaxSnapshotIndexBytes each;
    // the sum of these four-record reservations fits uint64_t on every platform.
    return receipt.retired || receipt.reset ? 0 : 4ull * (1024ull + receipt.path.size());
}

struct JournalDocument {
    bool current_schema = true;
    unsigned format_version = 6;
    std::string record = "entry";
    bool cleanup = false;
    bool external_control = false;
    // Live forward cleanup must preserve the already admitted rollback budget.
    std::size_t append_reserve = 0;
    std::uint64_t pending_receipt_bytes = 0;
    // Recovery only: byte offset where a torn multi-record append begins. Zero when the
    // journal has no discarded newline-terminated suffix.
    std::size_t torn_batch_offset = 0;
    SavedInputFile::Version version{};
    // Live cache only: exact admitted control bytes, bounded by kMaxSnapshotIndexBytes.
    std::optional<std::string> cached_bytes;
    std::size_t parsed_records = 0;
    // Not serialized. Each removal observes only its own comparison delta.
    std::size_t byte_comparisons = 0;
    std::unordered_map<std::string, std::size_t> entry_indices;
    std::array<std::uint64_t, 3> root_identity{};
    std::array<std::uint64_t, 3> control_identity{};
    std::map<std::pair<std::string, std::uint64_t>, RetirementReceipt> receipts;
    // Derived only from ownership records, bounded by the control-stream byte limit.
    std::map<std::string, std::set<std::array<std::uint64_t, 3>>> recorded_slots;
    std::set<std::string> recorded_absences;
    std::uint64_t txn_id = 0;
    std::uint64_t base_generation = 0;
    std::uint64_t new_generation = 0;
    std::vector<JournalEntry> entries;
    std::array<std::uint64_t, 3> journal_identity{};
    std::array<std::uint64_t, 3> undo_directory_identity{};
};

bool VerifyCachedJournalBytes(const fs::path& save_dir,
                              JournalDocument& document,
                              const WorldSaveService::ArtifactIdentity& control,
                              std::vector<std::string>* errors) {
    const SavedInputFile input(journal_directory(save_dir) / "txn.json");
    WorldSaveService::ArtifactIdentity identity{};
    // The comparison buffer is bounded by kMaxSnapshotIndexBytes, like the cache.
    std::string bytes;
    if (!document.cached_bytes || !input.identity(identity) || identity != control ||
        !input.read(bytes, kMaxSnapshotIndexBytes) || bytes != *document.cached_bytes) {
        AddError(errors,
                 "live snapshot journal bytes changed or cannot be verified before removal");
        return false;
    }
    ++document.byte_comparisons;
    return true;
}

// A removal may borrow only comparisons completed during this invocation.
// Preparation can skip its append on retries, irrespective of cached versions.
class RemovalJournalVerification {
public:
    RemovalJournalVerification(const fs::path& save_dir,
                               JournalDocument& document,
                               const WorldSaveService::ArtifactIdentity& control)
        : m_save_dir(save_dir)
        , m_document(document)
        , m_control(control)
        , m_initial_comparisons(document.byte_comparisons) {}

    bool verify(std::vector<std::string>* errors) const {
        if (m_document.byte_comparisons != m_initial_comparisons)
            return true;
        m_failed = !VerifyCachedJournalBytes(m_save_dir, m_document, m_control, errors);
        return !m_failed;
    }

    bool failed() const {
        return m_failed;
    }

private:
    const fs::path& m_save_dir;
    JournalDocument& m_document;
    const WorldSaveService::ArtifactIdentity& m_control;
    const std::size_t m_initial_comparisons;
    mutable bool m_failed = false;
};

auto LatestReceipt(JournalDocument& document, const std::string& path) {
    const auto found =
        document.receipts.upper_bound({path, std::numeric_limits<std::uint64_t>::max()});
    if (found == document.receipts.begin() || std::prev(found)->first.first != path)
        return document.receipts.end();
    return std::prev(found);
}

bool HasReceipt(const JournalDocument& document, const std::string& path) {
    const auto found = document.receipts.lower_bound({path, 0});
    return found != document.receipts.end() && found->first.first == path;
}

RetirementReceipt& ReceiptFor(JournalDocument& document, const std::string& path) {
    const auto found = LatestReceipt(document, path);
    if (found == document.receipts.end())
        throw std::out_of_range("snapshot receipt missing");
    return found->second;
}

void SupersedeDestinationReceipt(JournalDocument& document,
                                 const JournalEntry& previous,
                                 const JournalEntry& incoming) {
    if (incoming.incoming_identity == std::array<std::uint64_t, 3>{} ||
        (incoming.incoming_identity == previous.incoming_identity &&
         incoming.incoming_temporary == previous.incoming_temporary))
        return;
    // The newline publishing incoming ownership is the binding boundary.
    // If publication then crashes, rollback re-establishes absence after
    // retiring the owned payload through its private slot.
    const auto receipt = LatestReceipt(document, incoming.path);
    if (receipt != document.receipts.end())
        receipt->second.superseded = true;
}

template<std::size_t Size>
bool ReadIdentity(const nlohmann::json& object,
                  const char* key,
                  std::array<std::uint64_t, Size>& identity) {
    const auto* value = Field(object, key);
    if (!value || !value->is_array() || value->size() != identity.size())
        return false;
    for (std::size_t i = 0; i < identity.size(); ++i) {
        if (!(*value)[i].is_number_unsigned())
            return false;
        identity[i] = (*value)[i].get<std::uint64_t>();
    }
    return true;
}

bool ParseJournalRecord(std::string_view bytes, JournalDocument& out, std::string& error) {
    out = JournalDocument{};
    if (bytes.size() > kMaxSnapshotIndexBytes || !SavedInputLimits::JsonDepthAllowed(bytes)) {
        error = "snapshot control JSON compatibility limit";
        return false;
    }
    const std::string text(bytes);
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "malformed journal JSON";
        return false;
    }
    const nlohmann::json* schema = Field(root, "schema");
    if (!schema || !schema->is_string() ||
        (schema->get<std::string>() != kJournalSchema &&
         schema->get<std::string>() != "luminumbra.journal.v5" &&
         schema->get<std::string>() != "luminumbra.journal.v4")) {
        error = "unsupported journal schema";
        return false;
    }
    const nlohmann::json* txn_id = Field(root, "txn_id");
    const nlohmann::json* base = Field(root, "base_generation");
    const nlohmann::json* next = Field(root, "new_generation");
    const nlohmann::json* entries = Field(root, "entries");
    if (!txn_id || !txn_id->is_number_unsigned() || !base || !base->is_number_unsigned() || !next ||
        !next->is_number_unsigned() || !entries || !entries->is_array() ||
        entries->size() > kMaxSnapshotMembers) {
        error = "journal header fields invalid";
        return false;
    }
    JournalDocument parsed;
    parsed.current_schema = schema->get<std::string>() != "luminumbra.journal.v4";
    parsed.format_version = schema->get<std::string>() == kJournalSchema ? 6u : 5u;
    parsed.txn_id = txn_id->get<std::uint64_t>();
    parsed.base_generation = base->get<std::uint64_t>();
    parsed.new_generation = next->get<std::uint64_t>();
    if (!ReadIdentity(root, "journal_identity", parsed.journal_identity) ||
        !ReadIdentity(root, "undo_directory_identity", parsed.undo_directory_identity)) {
        error = "journal directory identity invalid";
        return false;
    }
    if (parsed.txn_id == 0 || parsed.base_generation == std::numeric_limits<std::uint64_t>::max() ||
        parsed.new_generation != parsed.base_generation + 1) {
        error = "journal generation identity invalid";
        return false;
    }
    if (parsed.current_schema) {
        const auto* kind = Field(root, "record");
        if (!kind || !kind->is_string()) {
            error = "journal record kind missing";
            return false;
        }
        parsed.record = kind->get<std::string>();
        const std::size_t expected_fields = parsed.record == "entry"     ? 8u
                                            : parsed.record == "cleanup" ? 10u
                                                                         : 10u;
        if (root.size() != expected_fields) {
            error = "journal record fields invalid";
            return false;
        }
        if (parsed.record == "cleanup") {
            if (!entries->empty() || !ReadIdentity(root, "root_identity", parsed.root_identity) ||
                !ReadIdentity(root, "control_identity", parsed.control_identity) ||
                (parsed.root_identity[1] == 0 && parsed.root_identity[2] == 0) ||
                (parsed.control_identity[1] == 0 && parsed.control_identity[2] == 0)) {
                error = "journal cleanup identity invalid";
                return false;
            }
            parsed.cleanup = true;
        } else if (parsed.record == "receipt" || parsed.record == "receipt-reset") {
            const auto* phase = Field(root, "phase");
            const auto* receipts = Field(root, "receipts");
            if (!entries->empty() || !phase || !phase->is_number_unsigned() ||
                phase->get<std::uint64_t>() > 3 || !receipts || !receipts->is_array() ||
                receipts->empty() || receipts->size() > kMaxSnapshotMembers ||
                (parsed.record == "receipt-reset" && phase->get<unsigned>() != 0)) {
                error = "journal receipt invalid";
                return false;
            }
            for (const auto& item : *receipts) {
                const auto* path = Field(item, "path");
                const auto* directory = Field(item, "directory");
                const auto* absent_only = Field(item, "absent_only");
                RetirementReceipt receipt;
                const auto* generation = Field(item, "generation");
                if (!item.is_object() ||
                    item.size() !=
                        (generation ? 5u : 4u) + (parsed.format_version == 6 ? 1u : 0u) ||
                    (generation && !generation->is_number_unsigned()) || !path ||
                    !path->is_string() || !directory || !directory->is_boolean() || !absent_only ||
                    !absent_only->is_boolean() ||
                    (directory->get<bool>() && absent_only->get<bool>()) ||
                    !ReadIdentity(item, "identity", receipt.completion.identity) ||
                    (parsed.format_version == 6 &&
                     !ReadIdentity(
                         item, "stable_volume", receipt.completion.stable_volume.words)) ||
                    (receipt.completion.identity[1] == 0 && receipt.completion.identity[2] == 0)) {
                    error = "journal receipt invalid";
                    return false;
                }
                receipt.path = path->get<std::string>();
                receipt.generation = generation ? generation->get<std::uint64_t>() : 0;
                // Inventory validation additionally confines every name before removal.
                if (receipt.path.empty() || receipt.path.front() == '/' ||
                    receipt.path.find('\\') != std::string::npos ||
                    receipt.path.find(':') != std::string::npos ||
                    receipt.path.find("..") != std::string::npos ||
                    Filesystem::GenericUtf8PathString(fs::path(receipt.path).lexically_normal()) !=
                        receipt.path) {
                    error = "journal receipt path invalid";
                    return false;
                }
                const auto phase_number = phase->get<unsigned>();
                receipt.retired = phase_number == 3;
                receipt.completion.phase =
                    static_cast<detail::NamespaceReceiptPhase>(std::min(phase_number, 2u));
                receipt.directory = directory->get<bool>();
                receipt.absent_only = absent_only->get<bool>();
                if (!parsed.receipts.emplace(std::pair{receipt.path, receipt.generation}, receipt)
                         .second) {
                    error = "journal duplicate receipt path";
                    return false;
                }
            }
        } else if (parsed.record != "entry") {
            error = "unsupported journal record kind";
            return false;
        }
    }
    std::unordered_set<std::string> paths;
    for (const nlohmann::json& item : *entries) {
        if (parsed.current_schema && (!item.is_object() || item.size() != 14)) {
            error = "journal entry fields invalid";
            return false;
        }
        const nlohmann::json* path = Field(item, "path");
        const nlohmann::json* action = Field(item, "action");
        const nlohmann::json* prev_bytes = Field(item, "prev_bytes");
        const nlohmann::json* prev_fnv = Field(item, "prev_fnv64");
        const nlohmann::json* undo = Field(item, "undo");
        if (!path || !path->is_string() || !action || !action->is_string() || !prev_bytes ||
            !prev_bytes->is_number_unsigned() || !prev_fnv || !prev_fnv->is_string() || !undo ||
            !undo->is_string()) {
            error = "journal entry fields invalid";
            return false;
        }
        JournalEntry entry;
        entry.path = path->get<std::string>();
        entry.action = action->get<std::string>();
        entry.prev_bytes = prev_bytes->get<std::uint64_t>();
        entry.undo = undo->get<std::string>();
        if (!ReadIdentity(item, "previous_identity", entry.previous_identity) ||
            !ReadIdentity(item, "installed_identity", entry.installed_identity) ||
            !ReadIdentity(item, "incoming_identity", entry.incoming_identity) ||
            !ReadIdentity(item, "restored_identity", entry.restored_identity) ||
            !ReadIdentity(item, "undo_identity", entry.undo_identity) ||
            !ReadIdentity(item, "rollback_retired_identity", entry.rollback_retired_identity)) {
            error = "journal publication identity invalid";
            return false;
        }
        const auto temporary_name = [&](const char* key,
                                        const fs::path& prefix_path,
                                        std::string& output,
                                        bool ledger = false) {
            const auto* value = Field(item, key);
            if (!value || !value->is_string())
                return false;
            output = value->get<std::string>();
            if (output.empty())
                return true;
            return IsTemporaryName(output, prefix_path, ledger);
        };
        const bool ledger = entry.path == "chunks/region/active-regions.arl";
        if ((!temporary_name(
                 "undo_temporary", fs::path("journal") / entry.undo, entry.undo_temporary) &&
             !temporary_name(
                 "undo_temporary", fs::path(entry.undo).filename(), entry.undo_temporary)) ||
            (!temporary_name("incoming_temporary",
                             fs::path(entry.path).filename(),
                             entry.incoming_temporary,
                             ledger) &&
             !temporary_name("incoming_temporary",
                             fs::path("journal") / fs::path(entry.path).filename(),
                             entry.incoming_temporary,
                             ledger) &&
             !temporary_name(
                 "incoming_temporary", fs::path(entry.path), entry.incoming_temporary, ledger)) ||
            (!temporary_name("restored_temporary",
                             fs::path("journal") / fs::path(entry.path).filename(),
                             entry.restored_temporary) &&
             !temporary_name("restored_temporary",
                             fs::path(entry.path).filename(),
                             entry.restored_temporary))) {
            error = "journal temporary name invalid";
            return false;
        }
        if (!member_path_allowed(entry.path) && entry.path != kSnapshotIndexRelativePath) {
            error = "journal entry path not allowed";
            return false;
        }
        if (entry.action != "replace" && entry.action != "create") {
            error = "journal entry action invalid";
            return false;
        }
        if (!ParseHex64(prev_fnv->get<std::string>(), entry.prev_fnv64)) {
            error = "journal entry digest invalid";
            return false;
        }
        if (!paths.insert(entry.path).second || (entry.action == "replace" && entry.undo.empty()) ||
            (entry.action == "create" &&
             (!entry.undo.empty() || entry.prev_bytes != 0 || entry.prev_fnv64 != 0)) ||
            entry.prev_bytes > kMaxUndoBytes) {
            error = "journal entry identity invalid";
            return false;
        }
        if (!IsUndoName(entry.undo)) {
            error = "journal undo name invalid";
            return false;
        }
        parsed.entries.push_back(std::move(entry));
    }
    out = std::move(parsed);
    return true;
}

// A multi-record append is one write and one flush, so a power loss can persist a later
// page before an earlier one and leave zero-filled bytes inside a newline-terminated line.
// Single-record appends flush each body before its delimiter and never leave that shape.
// `suffix` starts at the first line that failed to parse. It is an unpublished torn batch
// only if that line contains a NUL byte (zero fill; real corruption of a flushed record
// does not) and no later complete line is a valid record. A bad line followed by a valid
// record is never a tear, so recovery must refuse it rather than skip to the later record.
// Nothing in a torn batch can have authorized a member mutation: the batch flush completes
// before any dependent mutation starts.
bool IsTornBatchSuffix(std::string_view suffix) {
    const auto first_end = suffix.find('\n');
    if (first_end == std::string_view::npos ||
        suffix.substr(0, first_end).find('\0') == std::string_view::npos)
        return false;
    suffix.remove_prefix(first_end + 1);
    while (!suffix.empty()) {
        const auto end = suffix.find('\n');
        if (end == std::string_view::npos)
            break; // An unpublished partial tail is ignored like any other.
        JournalDocument record;
        std::string ignored;
        if (ParseJournalRecord(suffix.substr(0, end), record, ignored))
            return false;
        suffix.remove_prefix(end + 1);
    }
    return true;
}

// Only newline-terminated records publish ownership. Writers flush the body before
// the delimiter; an interrupted tail cannot authorize any member mutation. Recovery
// (`allow_torn_batch`) also discards a torn multi-record append, see IsTornBatchSuffix.
bool ApplyJournalRecords(std::string_view bytes,
                         JournalDocument& out,
                         std::string& error,
                         bool first = false,
                         bool allow_torn_batch = false) {
    if (bytes.empty() || bytes.size() > kMaxSnapshotIndexBytes) {
        error = "incomplete or oversized journal";
        return false;
    }
    const auto total = bytes.size();
    auto& entries = out.entry_indices;
    while (!bytes.empty()) {
        const auto end = bytes.find('\n');
        if (end == std::string_view::npos) {
            break; // An unpublished tail follows the last complete ownership record.
        }
        JournalDocument record;
        if (!ParseJournalRecord(bytes.substr(0, end), record, error)) {
            if (!allow_torn_batch || first || !IsTornBatchSuffix(bytes))
                return false;
            out.torn_batch_offset = total - bytes.size();
            error.clear();
            break;
        }
        record.parsed_records = 1;
        bytes.remove_prefix(end + 1);
        if (first) {
            out = std::move(record);
            if (!out.entries.empty() || out.record != "entry") {
                error = "journal must begin with ownership header";
                return false;
            }
            first = false;
            continue;
        }
        ++out.parsed_records;
        if (record.txn_id != out.txn_id || record.base_generation != out.base_generation ||
            record.new_generation != out.new_generation ||
            record.journal_identity != out.journal_identity ||
            record.undo_directory_identity != out.undo_directory_identity ||
            record.current_schema != out.current_schema ||
            record.format_version < out.format_version ||
            (record.record == "entry" && record.entries.size() != 1)) {
            error = "journal record identity changed";
            return false;
        }
        out.format_version = record.format_version;
        if (record.record == "cleanup") {
            if (out.cleanup && (out.root_identity != record.root_identity ||
                                out.control_identity != record.control_identity)) {
                error = "journal cleanup identity changed";
                return false;
            }
            out.cleanup = true;
            out.root_identity = record.root_identity;
            out.control_identity = record.control_identity;
            continue;
        }
        if (record.record == "receipt" || record.record == "receipt-reset") {
            // Validate the entire atomic record before advancing any receipt.
            std::size_t additions = 0;
            for (const auto& [name, receipt] : record.receipts) {
                const auto found = out.receipts.find(name);
                const auto latest = LatestReceipt(out, receipt.path);
                if (found == out.receipts.end()) {
                    if (record.record == "receipt-reset" ||
                        (latest == out.receipts.end()
                             ? receipt.generation != 0
                             : latest->second.generation ==
                                       std::numeric_limits<std::uint64_t>::max() ||
                                   receipt.generation != latest->second.generation + 1 ||
                                   (!latest->second.retired && !latest->second.reset)) ||
                        receipt.completion.phase != detail::NamespaceReceiptPhase::Prepared ||
                        receipt.retired || additions == kMaxSnapshotMembers - out.receipts.size()) {
                        error = "journal receipt requires preparation";
                        return false;
                    }
                    if (receipt.absent_only && !out.recorded_absences.contains(receipt.path)) {
                        const auto entry = entries.find(receipt.path);
                        if (entry == entries.end() ||
                            out.entries[entry->second].action != "create" ||
                            out.entries[entry->second].rollback_retired_identity !=
                                std::array<std::uint64_t, 3>{} ||
                            receipt.completion.identity != out.journal_identity) {
                            error = "journal absent receipt outside creation inventory";
                            return false;
                        }
                    }
                    ++additions;
                } else {
                    const auto& previous = found->second;
                    const auto phase_number = [](const RetirementReceipt& value) {
                        return value.retired ? 3u : static_cast<unsigned>(value.completion.phase);
                    };
                    const auto next_phase = phase_number(receipt);
                    const auto previous_phase = phase_number(previous);
                    // Resurrection invalidates completion explicitly, never through an
                    // ordinary phase regression. Identity and flags remain immutable.
                    const bool ordered =
                        record.record == "receipt-reset"
                            ? next_phase == 0 && previous_phase != 0
                            : next_phase == previous_phase || next_phase == previous_phase + 1;
                    if (latest != found ||
                        receipt.completion.identity != previous.completion.identity ||
                        receipt.completion.stable_volume != previous.completion.stable_volume ||
                        receipt.directory != previous.directory ||
                        receipt.absent_only != previous.absent_only || !ordered) {
                        error = "journal receipt transition invalid";
                        return false;
                    }
                }
            }
            for (auto& [name, receipt] : record.receipts) {
                receipt.reset = record.record == "receipt-reset";
                if (receipt.absent_only)
                    out.recorded_absences.insert(receipt.path);
                const auto previous = out.receipts.find(name);
                if (previous != out.receipts.end())
                    out.pending_receipt_bytes -= PendingReceiptBytes(previous->second);
                out.pending_receipt_bytes += PendingReceiptBytes(receipt);
                out.receipts.insert_or_assign(name, receipt);
            }
            continue;
        }
        if (out.cleanup) {
            error = "journal publication after cleanup";
            return false;
        }
        auto& entry = record.entries.front();
        for (const auto& [phase, identity] :
             {std::pair{"incoming", entry.incoming_identity},
              std::pair{"retired", entry.installed_identity},
              std::pair{"restored", entry.restored_identity},
              std::pair{"rollback-retired", entry.rollback_retired_identity}}) {
            const auto slot = "journal/undo/" + std::string(phase) + "." +
                              Filesystem::GenericUtf8PathString(fs::path(entry.path).filename());
            if (identity != std::array<std::uint64_t, 3>{})
                out.recorded_slots[slot].insert(identity);
            // Publication can install incoming before a later entry records it
            // as installed. Its removal receipt may already name the retired slot.
            if (std::string_view(phase) == "retired" &&
                entry.incoming_identity != std::array<std::uint64_t, 3>{})
                out.recorded_slots[slot].insert(entry.incoming_identity);
        }
        for (const auto& [name, identity] :
             {std::pair{entry.undo_temporary, entry.undo_identity},
              std::pair{entry.incoming_temporary, entry.incoming_identity},
              std::pair{entry.restored_temporary, entry.restored_identity}}) {
            if (!name.empty() && identity != std::array<std::uint64_t, 3>{}) {
                out.recorded_slots[name].insert(identity);
                const auto slot = "journal/undo/cleanup." +
                                  Filesystem::GenericUtf8PathString(fs::path(name).filename());
                out.recorded_slots[slot].insert(identity);
            }
        }
        const auto known = entries.find(entry.path);
        if (known == entries.end()) {
            if (out.entries.size() == kMaxSnapshotMembers) {
                error = "journal member count limit";
                return false;
            }
            entries.emplace(entry.path, out.entries.size());
            out.entries.push_back(std::move(entry));
        } else {
            const auto& previous = out.entries[known->second];
            if (entry.action != previous.action || entry.prev_bytes != previous.prev_bytes ||
                entry.prev_fnv64 != previous.prev_fnv64 || entry.undo != previous.undo ||
                entry.undo_identity != previous.undo_identity ||
                entry.previous_identity != previous.previous_identity) {
                error = "journal undo identity changed";
                return false;
            }
            SupersedeDestinationReceipt(out, previous, entry);
            entry.installed_from_incoming =
                entry.installed_identity != decltype(entry.installed_identity){} &&
                (entry.installed_identity == previous.incoming_identity ||
                 (previous.installed_from_incoming &&
                  entry.installed_identity == previous.installed_identity));
            out.entries[known->second] = std::move(entry);
        }
    }
    return !first;
}

bool ParseJournal(std::string_view bytes, JournalDocument& out, std::string& error) {
    out = {};
    return ApplyJournalRecords(bytes, out, error, true);
}

// Recovery only: a torn final group-commit append is discarded and reported through
// `out.torn_batch_offset` instead of refusing the journal.
bool ParseRecoveryJournal(std::string_view bytes, JournalDocument& out, std::string& error) {
    out = {};
    return ApplyJournalRecords(bytes, out, error, true, true);
}

std::string EncodeJournal(std::uint64_t txn_id,
                          std::uint64_t base_generation,
                          std::uint64_t new_generation,
                          const std::vector<JournalEntry>& entries,
                          const std::array<std::uint64_t, 3>& journal_identity,
                          const std::array<std::uint64_t, 3>& undo_directory_identity,
                          bool current_schema = true) {
    nlohmann::json root = nlohmann::json::object();
    root["schema"] = current_schema ? kJournalSchema : "luminumbra.journal.v4";
    if (current_schema)
        root["record"] = "entry";
    root["txn_id"] = txn_id;
    root["base_generation"] = base_generation;
    root["new_generation"] = new_generation;
    root["journal_identity"] = journal_identity;
    root["undo_directory_identity"] = undo_directory_identity;
    nlohmann::json list = nlohmann::json::array();
    for (const JournalEntry& entry : entries) {
        nlohmann::json item = nlohmann::json::object();
        item["path"] = entry.path;
        item["action"] = entry.action;
        item["prev_bytes"] = entry.prev_bytes;
        item["prev_fnv64"] = HexFnv64(entry.prev_fnv64);
        item["undo"] = entry.undo;
        item["previous_identity"] = entry.previous_identity;
        item["installed_identity"] = entry.installed_identity;
        item["incoming_identity"] = entry.incoming_identity;
        item["restored_identity"] = entry.restored_identity;
        item["undo_identity"] = entry.undo_identity;
        item["rollback_retired_identity"] = entry.rollback_retired_identity;
        item["undo_temporary"] = entry.undo_temporary;
        item["incoming_temporary"] = entry.incoming_temporary;
        item["restored_temporary"] = entry.restored_temporary;
        list.push_back(std::move(item));
    }
    root["entries"] = std::move(list);
    std::string bytes;
    if (!BoundedJsonDump(root, kMaxSnapshotIndexBytes - 1, bytes))
        throw std::length_error("snapshot control JSON compatibility limit");
    return bytes + "\n";
}

using ArtifactIdentity = WorldSaveService::ArtifactIdentity;

BoundPublicationStage JournalStage(const fs::path& save_dir,
                                   const ArtifactIdentity& directory_identity,
                                   std::string_view phase,
                                   const fs::path& member) {
    return {.directory = journal_directory(save_dir) / "undo",
            .name = std::string(phase) + "." + Filesystem::GenericUtf8PathString(member.filename()),
            .directory_identity = directory_identity,
            .report = &report_snapshot_step};
}

BoundPublicationStage CleanupStage(const fs::path& save_dir,
                                   const ArtifactIdentity& directory_identity,
                                   const fs::path& path) {
    auto stage = JournalStage(save_dir, directory_identity, "cleanup", path);
    if (path.parent_path() == stage.directory)
        stage.name = path.filename(); // already in the owned private staging directory
    return stage;
}

bool MatchesIdentity(const fs::path& path,
                     const ArtifactIdentity& expected,
                     bool directory = false) {
    ArtifactIdentity actual{};
    bool missing = false;
    return WorldSaveService::artifact_identity(path, actual, missing, directory) && !missing &&
           actual == expected;
}

bool MatchesPublicationVersion(const SavedInputFile::Version& current,
                               const SavedInputFile::Version& expected) {
    // Rename changes ctime; native identity, size and nanosecond mtime survive publication.
    return std::equal(current.begin(), current.begin() + 6, expected.begin());
}

bool OwnedOccupant(const fs::path& destination,
                   const JournalEntry& entry,
                   ArtifactIdentity& current,
                   bool& missing,
                   bool& previous_bytes,
                   std::vector<std::string>* errors) {
    previous_bytes = false;
    const SavedInputFile input(destination);
    missing = input.missing();
    if (missing) {
        current = {};
        return true;
    }
    if (!input.identity(current) ||
        (current != entry.previous_identity && current != entry.installed_identity &&
         current != entry.incoming_identity && current != entry.restored_identity)) {
        AddError(errors, "snapshot rollback occupant changed: " + entry.path);
        return false;
    }
    // An incoming publication can reuse the original native identity. A later record
    // can move that identity to installed and clear incoming before publication fails.
    // Only the current publication roles qualify; an older identity alone is not enough.
    bool previous_occupant =
        current == entry.previous_identity && current != entry.incoming_identity &&
        !(entry.installed_from_incoming && current == entry.installed_identity);
    if (entry.live_versions != decltype(entry.live_versions){} &&
        current != entry.restored_identity) {
        SavedInputFile::Version version{};
        if (!input.version(version) || std::none_of(entry.live_versions.begin(),
                                                    entry.live_versions.end(),
                                                    [&version](const auto& expected) {
                                                        return MatchesPublicationVersion(version,
                                                                                         expected);
                                                    })) {
            AddError(errors, "snapshot rollback occupant changed: " + entry.path);
            return false;
        }
        // A later publication can reuse the original native identity after its handle closes.
        previous_occupant = MatchesPublicationVersion(version, entry.live_versions.front());
    }
    if (entry.action == "replace") {
        // Recovery cannot retain pre-crash handles. Verify the prior bytes through the same
        // handle as the identity, so a recycled native ID cannot bless changed foreign bytes.
        std::uint64_t length = 0;
        if (!input.length(length) || length > kMaxUndoBytes) {
            AddError(errors, "snapshot rollback previous occupant changed: " + entry.path);
            return false;
        }
        // Fixed 64 KiB storage; work is capped by the journal's admitted undo length.
        std::array<char, kHashBlockBytes> block{};
        std::uint64_t digest = kFnvOffset;
        for (std::uint64_t offset = 0; offset < length;) {
            const auto count =
                static_cast<std::size_t>(std::min<std::uint64_t>(block.size(), length - offset));
            if (!input.read_exact(block.data(), count)) {
                AddError(errors, "snapshot rollback previous occupant unreadable: " + entry.path);
                return false;
            }
            digest = Fnv1aUpdate(digest, block.data(), count);
            offset += count;
        }
        if (!input.at_end()) {
            AddError(errors, "snapshot rollback previous occupant changed: " + entry.path);
            return false;
        }
        previous_bytes = length == entry.prev_bytes && digest == entry.prev_fnv64;
        if (previous_occupant && !previous_bytes) {
            AddError(errors, "snapshot rollback previous occupant changed: " + entry.path);
            return false;
        }
    }
    return true;
}

bool AppendEntry(const fs::path& save_dir,
                 const JournalDocument& document,
                 const JournalEntry& entry,
                 ArtifactIdentity& control,
                 std::vector<std::string>* errors) {
    return WorldSaveService::append_journal_record(journal_directory(save_dir) / "txn.json",
                                                   EncodeJournal(document.txn_id,
                                                                 document.base_generation,
                                                                 document.new_generation,
                                                                 {entry},
                                                                 document.journal_identity,
                                                                 document.undo_directory_identity,
                                                                 document.current_schema),
                                                   control,
                                                   errors);
}

fs::path ReceiptCarrier(const fs::path& save_dir, const JournalDocument& document) {
    // The retained control identity prevents collisions after an aborted initial
    // creation reuses transaction 1; its inode/file ID cannot recycle while retained.
    std::string name = "journal.receipts." + std::to_string(document.txn_id);
    for (const auto component : document.control_identity)
        name += "." + std::to_string(component);
    return save_dir / name;
}

fs::path RetainedJournal(const fs::path& save_dir, const JournalDocument& document) {
    auto path = ReceiptCarrier(save_dir, document);
    path += ".journal";
    return path;
}

bool IsReceiptCarrierName(std::string_view name) {
    constexpr std::string_view prefix = "journal.receipts.";
    if (!name.starts_with(prefix))
        return false;
    name.remove_prefix(prefix.size());
    // Exactly four canonical uint64 decimals; each has at most 20 digits.
    if (name.size() > 4u * 20u + 3u)
        return false;
    for (unsigned component = 0; component < 4; ++component) {
        const auto delimiter = name.find('.');
        const auto digits = name.substr(0, delimiter);
        std::uint64_t value = 0;
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (digits.empty() || (digits.size() > 1 && digits.front() == '0') ||
            parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() ||
            (component == 3) != (delimiter == std::string_view::npos))
            return false;
        if (component != 3)
            name.remove_prefix(delimiter + 1);
    }
    return true;
}

fs::path RecoveryControl(const fs::path& save_dir, const JournalDocument& document) {
    return document.external_control ? ReceiptCarrier(save_dir, document)
                                     : journal_directory(save_dir) / "txn.json";
}

// Publication can leave the carrier and either recorded control name linked.
// Admit only those three names, and verify their total against the native link
// count. An unrelated alias never gains admission through the higher bound.
unsigned ControlAliasLinks(const fs::path& save_dir, const JournalDocument& document) {
    const std::array names{ReceiptCarrier(save_dir, document),
                           journal_directory(save_dir) / "txn.json",
                           journal_directory(save_dir) / "undo/cleanup.txn.json"};
    unsigned present = 0;
    for (const auto& name : names) {
        ArtifactIdentity actual{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(name, actual, missing, false, 3) ||
            (!missing && actual != document.control_identity))
            return 0;
        if (!missing)
            ++present;
        else if (name == names.front())
            return 0;
    }
    for (const auto& name : names) {
        ArtifactIdentity actual{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(name, actual, missing, false, present) ||
            (!missing && actual != document.control_identity))
            return 0;
    }
    return present;
}

nlohmann::json MetadataRecord(const JournalDocument& document, const char* kind) {
    return {{"schema", kJournalSchema},
            {"record", kind},
            {"txn_id", document.txn_id},
            {"base_generation", document.base_generation},
            {"new_generation", document.new_generation},
            {"journal_identity", document.journal_identity},
            {"undo_directory_identity", document.undo_directory_identity},
            {"entries", nlohmann::json::array()}};
}

bool ReserveReceiptPhaseBytes(const std::string& path, std::size_t& reserve) {
    // Four records per receipt suffice; 1024 bytes bounds each fixed header,
    // identity, generation and punctuation. Admitted paths are ASCII names.
    if (reserve > kMaxSnapshotIndexBytes || path.size() > kMaxSnapshotIndexBytes - 1024u ||
        1024u + path.size() > (kMaxSnapshotIndexBytes - reserve) / 4u)
        return false;
    reserve += 4u * (1024u + path.size());
    return true;
}

bool ReservePendingReceipts(const JournalDocument& document, std::size_t& reserve) {
    if (reserve > kMaxSnapshotIndexBytes)
        return false;
    if (reserve == 0)
        return true; // Recovery consumes the capacity reserved by forward writes.
    // Historical temporary names can outlive the current publication, so every
    // forward append must preserve their phases beyond the member rollback budget.
    if (document.pending_receipt_bytes > kMaxSnapshotIndexBytes - reserve)
        return false;
    reserve += static_cast<std::size_t>(document.pending_receipt_bytes);
    return true;
}

bool AppendMetadata(const fs::path& save_dir,
                    JournalDocument& document,
                    const nlohmann::json& record,
                    ArtifactIdentity& control,
                    std::vector<std::string>* errors,
                    detail::NamespaceFlushObservation* observation = nullptr) {
    // Receipt phases may depend on names changed within a forward/cleanup
    // batch. Their records must never overtake that batch's namespace barrier.
    if (!detail::DirectoryFlushBatch::barrier(errors))
        return false;
    std::string bytes;
    if (!BoundedJsonDump(record, kMaxSnapshotIndexBytes - 1, bytes)) {
        AddError(errors, "snapshot receipt exceeds control byte limit");
        return false;
    }
    bytes += '\n';
    auto reserve = document.append_reserve;
    if (!ReservePendingReceipts(document, reserve))
        return false;
    if (reserve != 0) {
        if (record.at("record") == "receipt" && record.at("phase") == 0u) {
            for (const auto& item : record.at("receipts")) {
                const auto name = item.at("path").get<std::string>();
                const auto generation = item.at("generation").get<std::uint64_t>();
                if (!document.receipts.contains({name, generation}) &&
                    !ReserveReceiptPhaseBytes(name, reserve))
                    return false;
            }
        }
    }
    // An unavailable stamp stays unavailable until a full replay. Cached bytes
    // are checked independently of metadata before any possible write.
    auto* version = document.version == SavedInputFile::Version{} ? nullptr : &document.version;
    const auto* expected_bytes = document.cached_bytes ? &*document.cached_bytes : nullptr;
    if (!WorldSaveService::append_journal_record(RecoveryControl(save_dir, document),
                                                 bytes,
                                                 control,
                                                 errors,
                                                 reserve,
                                                 observation,
                                                 version,
                                                 expected_bytes))
        return false;
    if (document.cached_bytes) {
        ++document.byte_comparisons;
        // Successful append guarantees a published delimiter and discards any
        // incomplete tail. Its capacity check bounds this cache to 16 MiB too.
        document.cached_bytes->resize(document.cached_bytes->rfind('\n') + 1u);
        document.cached_bytes->append(bytes);
    }
    return true;
}

// Each buffer is bounded by kMaxSnapshotIndexBytes, including its delimiter.
// Split in caller inventory order at exact encoded byte boundaries. Every append
// publishes all its receipts together; a torn tail publishes none of them.
bool RecordReceipts(const fs::path& save_dir,
                    JournalDocument& document,
                    const std::vector<RetirementReceipt*>& receipts,
                    unsigned phase,
                    ArtifactIdentity& control,
                    std::vector<std::string>* errors,
                    detail::NamespaceFlushObservation* observation = nullptr,
                    bool reset = false) {
    auto record = MetadataRecord(document, reset ? "receipt-reset" : "receipt");
    record["phase"] = phase;
    record["receipts"] = nlohmann::json::array();
    std::string header;
    if (!BoundedJsonDump(record, kMaxSnapshotIndexBytes - 1, header))
        return false;
    const auto header_bytes = header.size();
    std::size_t batch_bytes = header_bytes;
    std::size_t batch_begin = 0;
    const auto append = [&](std::size_t batch_end) {
        if (!AppendMetadata(save_dir, document, record, control, errors, observation))
            return false;
        for (auto i = batch_begin; i < batch_end; ++i) {
            const auto found = document.receipts.find({receipts[i]->path, receipts[i]->generation});
            const bool recorded = found != document.receipts.end() && &found->second == receipts[i];
            if (recorded)
                document.pending_receipt_bytes -= PendingReceiptBytes(*receipts[i]);
            receipts[i]->completion.phase =
                static_cast<detail::NamespaceReceiptPhase>(std::min(phase, 2u));
            receipts[i]->retired = phase == 3;
            receipts[i]->reset = reset;
            receipts[i]->superseded = false;
            if (recorded)
                document.pending_receipt_bytes += PendingReceiptBytes(*receipts[i]);
        }
        return true;
    };
    for (std::size_t i = 0; i < receipts.size(); ++i) {
        const auto& receipt = *receipts[i];
        nlohmann::json item{{"path", receipt.path},
                            {"generation", receipt.generation},
                            {"identity", receipt.completion.identity},
                            {"stable_volume", receipt.completion.stable_volume.words},
                            {"directory", receipt.directory},
                            {"absent_only", receipt.absent_only}};
        std::string encoded;
        if (!BoundedJsonDump(item, kMaxSnapshotIndexBytes - 1 - header_bytes, encoded)) {
            AddError(errors, "snapshot receipt exceeds control byte limit");
            return false;
        }
        const auto comma = record["receipts"].empty() ? 0u : 1u;
        if (comma > kMaxSnapshotIndexBytes - 1 - batch_bytes ||
            encoded.size() > kMaxSnapshotIndexBytes - 1 - batch_bytes - comma) {
            if (!append(i))
                return false;
            record["receipts"] = nlohmann::json::array();
            batch_bytes = header_bytes;
            batch_begin = i;
        }
        batch_bytes += encoded.size() + (record["receipts"].empty() ? 0u : 1u);
        record["receipts"].push_back(std::move(item));
    }
    return receipts.empty() || append(receipts.size());
}

// Validate every candidate through its object handle before recording any reset.
// A private slot may not exist yet; its verified publication source supplies identity.
bool ObserveReceiptVolume(const fs::path& save_dir,
                          const JournalDocument& document,
                          RetirementReceipt& receipt) {
    ArtifactIdentity actual{};
    bool missing = false;
    const auto artifact_path =
        receipt.absent_only ? journal_directory(save_dir) : save_dir / receipt.path;
    if (!WorldSaveService::artifact_identity(artifact_path,
                                             actual,
                                             missing,
                                             receipt.directory || receipt.absent_only,
                                             std::numeric_limits<unsigned>::max(),
                                             &receipt.completion.stable_volume) ||
        (!missing && actual != receipt.completion.identity))
        return false;
    if (missing && !receipt.source_path.empty() &&
        (!WorldSaveService::artifact_identity(receipt.source_path,
                                              actual,
                                              missing,
                                              receipt.directory,
                                              std::numeric_limits<unsigned>::max(),
                                              &receipt.completion.stable_volume) ||
         (!missing && actual != receipt.completion.identity)))
        return false;
    if (missing) {
        // Consumed aliases and rollback occupants no longer have an object handle.
        // Their recorded publication uses same-volume rename/link operations into
        // the journal. Inspect its bound directory with the same no-reparse rules;
        // after directory retirement the bound save root is the remaining source.
        if (!WorldSaveService::artifact_identity(journal_directory(save_dir),
                                                 actual,
                                                 missing,
                                                 true,
                                                 std::numeric_limits<unsigned>::max(),
                                                 &receipt.completion.stable_volume) ||
            (!missing && actual != document.journal_identity))
            return false;
        if (missing && document.root_identity != ArtifactIdentity{} &&
            (!WorldSaveService::artifact_identity(save_dir,
                                                  actual,
                                                  missing,
                                                  true,
                                                  std::numeric_limits<unsigned>::max(),
                                                  &receipt.completion.stable_volume) ||
             (!missing && actual != document.root_identity)))
            return false;
        if (!missing && actual.front() != receipt.completion.identity.front())
            return false;
    }
    receipt.source_path.clear();
    return true;
}

bool ReceiptVolumesConflict(const RetirementReceipt& previous, const RetirementReceipt& next) {
    return previous.completion.stable_volume.known() && next.completion.stable_volume.known() &&
           previous.completion.stable_volume != next.completion.stable_volume;
}

bool PrepareReceipts(const fs::path& save_dir,
                     JournalDocument& document,
                     std::map<std::string, RetirementReceipt>& candidates,
                     ArtifactIdentity& control,
                     std::vector<std::string>* errors,
                     bool new_artifact = false,
                     bool* retained_conflict = nullptr) {
    // Observe the entire batch before writing resets. Recovery can retain a
    // colliding legacy identity without borrowing its other volume's receipt.
    for (auto& [name, candidate] : candidates) {
        if (!ObserveReceiptVolume(save_dir, document, candidate))
            return false;
        const auto found = LatestReceipt(document, name);
        if (found != document.receipts.end() && ReceiptVolumesConflict(found->second, candidate)) {
            if (!retained_conflict)
                return false;
            *retained_conflict = true;
        }
    }
    std::vector<RetirementReceipt*> resets;
    for (const auto& [name, candidate] : candidates) {
        const auto found = LatestReceipt(document, name);
        if (retained_conflict && *retained_conflict)
            continue;
        if (found == document.receipts.end() || found->second.retired || found->second.reset ||
            ((!new_artifact ||
              found->second.completion.phase == detail::NamespaceReceiptPhase::Prepared) &&
             found->second.completion.identity == candidate.completion.identity &&
             !ReceiptVolumesConflict(found->second, candidate) &&
             found->second.directory == candidate.directory &&
             found->second.absent_only == candidate.absent_only))
            continue;
        ArtifactIdentity actual{};
        bool missing = false;
        if (found->second.completion.phase == detail::NamespaceReceiptPhase::Prepared ||
            !WorldSaveService::artifact_identity(
                save_dir / name, actual, missing, found->second.directory) ||
            !missing)
            return false;
        // Unqualified filesystems retain the old immutable evidence. Explicit
        // reset permits reusing an absent slot without inventing NTFS completion.
        resets.push_back(&found->second);
    }
    if (!RecordReceipts(save_dir, document, resets, 0, control, errors, nullptr, true))
        return false;
    std::vector<RetirementReceipt*> pending;
    for (auto& [name, receipt] : candidates) {
        const auto found = LatestReceipt(document, name);
        if (found != document.receipts.end()) {
            if (retained_conflict && *retained_conflict)
                continue;
            receipt.generation = found->second.generation;
            if ((!new_artifact ||
                 (!found->second.retired &&
                  found->second.completion.phase == detail::NamespaceReceiptPhase::Prepared)) &&
                !found->second.reset &&
                found->second.completion.identity == receipt.completion.identity &&
                !ReceiptVolumesConflict(found->second, receipt) &&
                found->second.directory == receipt.directory &&
                found->second.absent_only == receipt.absent_only)
                continue;
            if ((!found->second.retired && !found->second.reset) ||
                found->second.generation == std::numeric_limits<std::uint64_t>::max())
                return false;
            ++receipt.generation;
        }
        if (pending.size() == kMaxSnapshotMembers - document.receipts.size())
            return false;
        pending.push_back(&receipt);
    }
    if (!RecordReceipts(save_dir, document, pending, 0, control, errors))
        return false;
    for (auto* receipt : pending) {
        if (receipt->absent_only)
            document.recorded_absences.insert(receipt->path);
        document.receipts.emplace(std::pair{receipt->path, receipt->generation}, *receipt);
        document.pending_receipt_bytes += PendingReceiptBytes(*receipt);
    }
    return true;
}

bool PrepareReceipt(const fs::path& save_dir,
                    JournalDocument& document,
                    const fs::path& path,
                    const ArtifactIdentity& identity,
                    bool directory,
                    ArtifactIdentity& control,
                    std::vector<std::string>* errors,
                    bool absent_only = false,
                    bool new_artifact = false,
                    const fs::path& source_path = {}) {
    if (identity == ArtifactIdentity{})
        return true;
    const auto name = Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir));
    std::map<std::string, RetirementReceipt> candidates;
    candidates.emplace(name,
                       RetirementReceipt{.path = name,
                                         .completion = {.identity = identity},
                                         .directory = directory,
                                         .absent_only = absent_only,
                                         .retired = false,
                                         .source_path = source_path});
    return PrepareReceipts(save_dir, document, candidates, control, errors, new_artifact);
}

#if defined(_WIN32)
// Retrying an already-recorded namespace phase must not consume another log record.
// Rebind, flush and obtain the observation through one writable control-file handle.
detail::NamespaceFlushObservation FlushReceiptCarrier(const fs::path& path,
                                                      const ArtifactIdentity& expected) {
    const HANDLE file = ::CreateFileW(
        Filesystem::NativeFilePath(path).c_str(),
        GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT |
            (detail::DurabilityBarriersEnabled().load() ? FILE_FLAG_WRITE_THROUGH : 0),
        nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool identified = ::GetFileInformationByHandle(file, &info) != 0;
    const ArtifactIdentity actual{
        info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    detail::NamespaceFlushObservation observation{};
    if (identified && actual == expected && (actual[1] != 0 || actual[2] != 0) &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
        Detail::FlushSavedFile(file)) {
        observation.succeeded = true;
        // Match appended observations through this same verified writable handle.
        observation.stable_volume = detail::VolumeIdentityFromHandle(file);
        std::array<wchar_t, 64> filesystem_name{};
        DWORD serial = 0;
        if (observation.stable_volume.known() &&
            ::GetVolumeInformationByHandleW(file,
                                            nullptr,
                                            0,
                                            &serial,
                                            nullptr,
                                            nullptr,
                                            filesystem_name.data(),
                                            static_cast<DWORD>(filesystem_name.size())) &&
            serial == actual.front()) {
            observation.volume_known = true;
            observation.volume = serial;
            observation.ntfs = std::wstring_view(filesystem_name.data()) == L"NTFS";
        }
    }
    if (!::CloseHandle(file))
        return {};
    return observation;
}
#endif

struct ReceiptRemoval {
    RetirementReceipt* receipt;
    BoundPublicationStage stage;
};

ReceiptRemoval ReceiptRemovalFor(const fs::path& save_dir,
                                 const JournalDocument& document,
                                 RetirementReceipt& receipt,
                                 const BoundPublicationStage* stage) {
    const auto path = save_dir / receipt.path;
    const auto parent = path.parent_path();
    ArtifactIdentity parent_identity{};
    if (parent == save_dir)
        parent_identity = document.root_identity;
    else if (parent == journal_directory(save_dir))
        parent_identity = document.journal_identity;
    else if (parent == journal_directory(save_dir) / "undo")
        parent_identity = document.undo_directory_identity;
    // Control aliases use their own bound names, including occupied cleanup slots.
    if (stage &&
        !(document.external_control && receipt.completion.identity == document.control_identity))
        return {.receipt = &receipt, .stage = *stage};
    return {.receipt = &receipt,
            .stage = {.directory = parent,
                      .name = path.filename(),
                      .directory_identity = parent_identity,
                      .report = &report_snapshot_step}};
}

// Inventory order is stable. Preparation precedes all removals, and a single later
// carrier flush can qualify every earlier removal on that same NTFS volume.
// Vectors are bounded by the existing journal byte and member limits.
detail::NamespaceRetirementOutcome
CompleteReceiptsImpl(const fs::path& save_dir,
                     JournalDocument& document,
                     const std::vector<ReceiptRemoval>& removals,
                     ArtifactIdentity& control,
                     std::vector<std::string>* errors,
                     const RemovalJournalVerification* verification) {
    // Test observation only. Without an installed probe none of this runs.
    detail::RecoveryBarrierProbe* const probe = detail::ActiveRecoveryBarrierProbe();
    std::vector<detail::NamespaceReceiptPhase> entry_phases;
    const auto fail = [&] {
        AddError(errors, "cannot complete recorded snapshot namespaces");
        return detail::NamespaceRetirementOutcome::Failed;
    };
#if defined(_WIN32)
    // Retain the entire batch before any reset/removal. A serial-only receipt
    // cannot establish ownership, even when its legacy file identity matches.
    for (const auto& removal : removals)
        if (!removal.receipt->completion.stable_volume.known()) {
            if (verification && !verification->verify(errors))
                return fail();
            return detail::NamespaceRetirementOutcome::Retained;
        }
#endif
    std::vector<RetirementReceipt*> resets;
    std::vector<bool> owned;
    owned.reserve(removals.size());
    for (const auto& removal : removals) {
        auto& receipt = *removal.receipt;
        ArtifactIdentity actual{};
        detail::StableVolumeIdentity stable_volume{};
        bool missing = false;
        const auto links =
            document.external_control && receipt.completion.identity == document.control_identity
                ? ControlAliasLinks(save_dir, document)
                : std::numeric_limits<unsigned>::max();
        if (links == 0 ||
            !WorldSaveService::artifact_identity(save_dir / receipt.path,
                                                 actual,
                                                 missing,
                                                 receipt.directory,
                                                 links,
                                                 &stable_volume) ||
            (!missing && (receipt.absent_only || actual != receipt.completion.identity)))
            return fail();
        if (!missing && receipt.completion.stable_volume.known() &&
            stable_volume != receipt.completion.stable_volume)
            return detail::NamespaceRetirementOutcome::Retained;
        owned.push_back(!missing);
        if (!missing && (receipt.retired ||
                         receipt.completion.phase != detail::NamespaceReceiptPhase::Prepared))
            resets.push_back(&receipt);
    }
    // Explicit invalidation must be durable before a resurrected entry is removed.
    if (!RecordReceipts(save_dir, document, resets, 0, control, errors, nullptr, true))
        return fail();
    if (probe)
        for (const auto& removal : removals)
            entry_phases.push_back(removal.receipt->completion.phase);
    std::vector<RetirementReceipt*> namespace_done;
    for (std::size_t i = 0; i < removals.size(); ++i) {
        const auto& removal = removals[i];
        auto& receipt = *removal.receipt;
        if (owned[i] && verification && !verification->verify(errors))
            return fail();
        if (owned[i] && !WorldSaveService::remove_owned_entry(save_dir / receipt.path,
                                                              receipt.completion.identity,
                                                              errors,
                                                              receipt.directory,
                                                              &removal.stage,
                                                              &receipt.completion.stable_volume))
            return fail();
#if !defined(_WIN32)
        // Keep each directory barrier before advancing to its parent's removal.
        const auto parent_sync = [&](std::uint8_t slot, const fs::path& directory) {
            return detail::ObserveRecoveryBarrier(
                detail::RecoveryBarrier::ReceiptParentSync,
                slot,
                [&] { return WorldSaveService::durable_flush_directory(directory, errors); },
                static_cast<std::uint8_t>(i));
        };
        if (!parent_sync(0, NearestExistingDirectory((save_dir / receipt.path).parent_path())) ||
            !parent_sync(1, NearestExistingDirectory(removal.stage.directory)))
            return fail();
#endif
        if (receipt.completion.phase == detail::NamespaceReceiptPhase::Prepared)
            namespace_done.push_back(&receipt);
    }
    detail::NamespaceFlushObservation latest_flush{};
    if (!RecordReceipts(save_dir, document, namespace_done, 1, control, errors, &latest_flush))
        return fail();
    std::vector<RetirementReceipt*> flush_observed;
    bool all_retired = true;
    for (std::size_t i = 0; i < removals.size(); ++i) {
        auto& receipt = *removals[i].receipt;
        if (receipt.completion.phase != detail::NamespaceReceiptPhase::NamespaceDone)
            continue;
        report_snapshot_step("crash-before-namespace-completion", save_dir / receipt.path);
#if defined(_WIN32)
        // Retrying a recorded phase uses one later flush, without another log record.
        if (!latest_flush.succeeded)
            latest_flush = FlushReceiptCarrier(RecoveryControl(save_dir, document), control);
        if (!latest_flush.succeeded)
            return fail();
        if (probe) {
            detail::RecoveryBarrierEvent decision;
            decision.barrier = detail::RecoveryBarrier::ReceiptNamespaceFlush;
            decision.role = detail::CurrentRecoveryMemberRole();
            decision.item = static_cast<std::uint8_t>(i);
            decision.succeeded =
                detail::QualifiesNamespaceFlush(receipt.completion.stable_volume, latest_flush);
            decision.flush = latest_flush;
            decision.stable_volume = receipt.completion.stable_volume;
            probe->record(decision);
        }
        if (!detail::QualifiesNamespaceFlush(receipt.completion.stable_volume, latest_flush)) {
            all_retired = false;
            continue;
        }
#endif
        flush_observed.push_back(&receipt);
    }
    if (!RecordReceipts(save_dir, document, flush_observed, 2, control, errors))
        return fail();
    std::vector<RetirementReceipt*> retired;
    for (const auto& removal : removals) {
        auto& receipt = *removal.receipt;
#if defined(_WIN32)
        // v5 phases prove only serial equality, even if FlushObserved was recorded.
        if (!receipt.completion.stable_volume.known()) {
            all_retired = false;
            continue;
        }
#endif
        if (!receipt.retired &&
            receipt.completion.phase == detail::NamespaceReceiptPhase::FlushObserved)
            retired.push_back(&receipt);
    }
    if (!RecordReceipts(save_dir, document, retired, 3, control, errors))
        return fail();
    // An already-absent retry can complete through checked phase appends alone.
    // A completed receipt that appends nothing still needs this call's check.
    if (verification && !verification->verify(errors))
        return fail();
    if (probe) {
        for (std::size_t i = 0; i < removals.size(); ++i) {
            const auto& receipt = *removals[i].receipt;
            detail::RecoveryBarrierEvent phase;
            phase.barrier = detail::RecoveryBarrier::ReceiptPhase;
            phase.role = detail::CurrentRecoveryMemberRole();
            phase.item = static_cast<std::uint8_t>(i);
            // Only a receipt this call retired claims a qualifying barrier.
            phase.retired = std::find(retired.begin(), retired.end(), &receipt) != retired.end();
            phase.succeeded = receipt.retired;
            phase.entry_phase = entry_phases[i];
            phase.phase = receipt.completion.phase;
            phase.stable_volume = receipt.completion.stable_volume;
            probe->record(phase);
        }
    }
    return all_retired ? detail::NamespaceRetirementOutcome::Retired
                       : detail::NamespaceRetirementOutcome::Retained;
}

detail::NamespaceRetirementOutcome
CompleteReceipts(const fs::path& save_dir,
                 JournalDocument& document,
                 const std::vector<ReceiptRemoval>& removals,
                 ArtifactIdentity& control,
                 std::vector<std::string>* errors,
                 const RemovalJournalVerification* verification = nullptr) {
    detail::RecoveryBarrierScope batch(detail::RecoveryBarrier::ReceiptsComplete);
    const auto outcome =
        CompleteReceiptsImpl(save_dir, document, removals, control, errors, verification);
    batch.set_outcome(static_cast<std::uint8_t>(outcome),
                      outcome == detail::NamespaceRetirementOutcome::Retired);
    return outcome;
}

detail::NamespaceRetirementOutcome
CompleteReceipt(const fs::path& save_dir,
                JournalDocument& document,
                RetirementReceipt& receipt,
                ArtifactIdentity& control,
                const BoundPublicationStage* stage,
                std::vector<std::string>* errors,
                const RemovalJournalVerification* verification = nullptr) {
    return CompleteReceipts(save_dir,
                            document,
                            {ReceiptRemovalFor(save_dir, document, receipt, stage)},
                            control,
                            errors,
                            verification);
}

bool CompleteRemoval(const fs::path& save_dir,
                     JournalDocument& document,
                     const fs::path& path,
                     const ArtifactIdentity& identity,
                     ArtifactIdentity& control,
                     std::vector<std::string>* errors,
                     bool directory = false,
                     const BoundPublicationStage* stage = nullptr,
                     const RemovalJournalVerification* verification = nullptr);

// Test observation only: volume evidence for a completed barrier. Callers use it
// only while a probe is installed, so production paths never pay for the lookup.
detail::StableVolumeIdentity StableVolumeOf(const fs::path& path) {
    ArtifactIdentity identity{};
    bool missing = false;
    detail::StableVolumeIdentity volume{};
    if (!WorldSaveService::artifact_identity(path, identity, missing, false, 1, &volume))
        return {};
    return volume;
}

bool CompleteRemovalImpl(const fs::path& save_dir,
                         JournalDocument& document,
                         const fs::path& path,
                         const ArtifactIdentity& identity,
                         ArtifactIdentity& control,
                         std::vector<std::string>* errors,
                         bool directory,
                         const BoundPublicationStage* stage,
                         const RemovalJournalVerification* verification) {
#if !defined(_WIN32)
    const auto recorded_slot = stage ? stage->directory / stage->name : fs::path{};
    if (document.current_schema &&
        !HasReceipt(document,
                    Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir))) &&
        (recorded_slot.empty() || !HasReceipt(document,
                                              Filesystem::GenericUtf8PathString(
                                                  recorded_slot.lexically_relative(save_dir))))) {
        // POSIX has a namespace barrier. The existing ownership records plus
        // repeated parent fsync suffice; per-file NTFS phase records would
        // consume the bounded control stream before large saves can roll back.
        if (verification && !verification->verify(errors))
            return false;
        const auto slot = stage ? stage->directory / stage->name : fs::path{};
        for (const auto& candidate : {path, slot}) {
            if (candidate.empty())
                continue;
            ArtifactIdentity parent_identity{};
            bool parent_missing = false;
            if (!WorldSaveService::artifact_identity(
                    candidate.parent_path(), parent_identity, parent_missing, true))
                return false;
            const auto expected_parent =
                candidate.parent_path() == journal_directory(save_dir) / "undo"
                    ? document.undo_directory_identity
                : candidate.parent_path() == journal_directory(save_dir) ? document.journal_identity
                : candidate.parent_path() == save_dir                    ? document.root_identity
                                                                         : ArtifactIdentity{};
            if (!parent_missing && expected_parent != ArtifactIdentity{} &&
                parent_identity != expected_parent)
                return false;
            const BoundPublicationStage local_stage{.directory = candidate.parent_path(),
                                                    .name = candidate.filename(),
                                                    .directory_identity = parent_identity,
                                                    .report = &report_snapshot_step};
            const bool control_alias =
                document.external_control && identity == document.control_identity;
            const auto* removal_stage =
                candidate == path && stage && !control_alias ? stage : &local_stage;
            ArtifactIdentity actual{};
            bool missing = false;
            const auto links = document.external_control && identity == document.control_identity
                                   ? ControlAliasLinks(save_dir, document)
                                   : std::numeric_limits<unsigned>::max();
            if (links == 0 ||
                !WorldSaveService::artifact_identity(
                    candidate, actual, missing, directory, links) ||
                (!missing && (actual != identity ||
                              !WorldSaveService::remove_owned_entry(
                                  candidate, identity, errors, directory, removal_stage))))
                return false;
            if (candidate == path && !document.cleanup)
                report_snapshot_step("crash-before-namespace-completion", candidate);
            if (!WorldSaveService::durable_flush_directory(
                    NearestExistingDirectory(candidate.parent_path()), errors))
                return false;
            if (candidate == slot)
                break;
        }
        return true;
    }
#endif
    if (!document.current_schema) {
        if (verification && !verification->verify(errors))
            return false;
        ArtifactIdentity actual{};
        bool missing = false;
        return WorldSaveService::artifact_identity(path, actual, missing, directory) &&
               (missing ||
                WorldSaveService::remove_owned_entry(path, identity, errors, directory, stage));
    }
    const auto slot = stage ? stage->directory / stage->name : fs::path{};
    std::map<std::string, RetirementReceipt> candidates;
    for (const auto& candidate : {path, slot}) {
        if (candidate.empty() || identity == ArtifactIdentity{})
            continue;
        const auto name = Filesystem::GenericUtf8PathString(candidate.lexically_relative(save_dir));
        candidates.emplace(name,
                           RetirementReceipt{.path = name,
                                             .completion = {.identity = identity},
                                             .directory = directory,
                                             .absent_only = false,
                                             .retired = false,
                                             .source_path = path});
    }
    if (!PrepareReceipts(save_dir, document, candidates, control, errors))
        return false;
    std::vector<ReceiptRemoval> removals;
    for (const auto& candidate : {path, slot}) {
        if (candidate.empty() || identity == ArtifactIdentity{})
            continue;
        const auto name = Filesystem::GenericUtf8PathString(candidate.lexically_relative(save_dir));
        removals.push_back(ReceiptRemovalFor(
            save_dir, document, ReceiptFor(document, name), candidate == path ? stage : nullptr));
        if (candidate == slot)
            break;
    }
    return CompleteReceipts(save_dir, document, removals, control, errors, verification) ==
           detail::NamespaceRetirementOutcome::Retired;
}

// Rollback of a later publication must first retire the owned payload through
// its private slot, then re-establish the destination's absence. Keep the existing
// receipt/reset transitions so older readers can replay every emitted record.
std::optional<bool> CompleteSupersededAbsence(const fs::path& save_dir,
                                              JournalDocument& document,
                                              const fs::path& path,
                                              const ArtifactIdentity& identity,
                                              ArtifactIdentity& control,
                                              const BoundPublicationStage& stage,
                                              std::vector<std::string>* errors) {
    const auto name = Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir));
    const auto found = LatestReceipt(document, name);
    if (found == document.receipts.end() || !found->second.absent_only || !found->second.superseded)
        return std::nullopt;
    // A receipt-backed removal re-checks the stable volume bound to its private slot.
    const auto completion_name = Filesystem::GenericUtf8PathString(
        (stage.directory / stage.name).lexically_relative(save_dir));
    if (identity != ArtifactIdentity{} &&
        (kNeedsFileReceipts || HasReceipt(document, completion_name)) &&
        !PrepareReceipt(save_dir,
                        document,
                        stage.directory / stage.name,
                        identity,
                        false,
                        control,
                        errors,
                        false,
                        false,
                        path))
        return false;
    const auto* stable_volume =
        HasReceipt(document, completion_name)
            ? &ReceiptFor(document, completion_name).completion.stable_volume
            : nullptr;
    ArtifactIdentity actual{};
    bool missing = false;
    if (!WorldSaveService::artifact_identity(path, actual, missing) ||
        (!missing &&
         (actual != identity || !WorldSaveService::remove_owned_entry(
                                    path, identity, errors, false, &stage, stable_volume))))
        return false;
    if (identity != ArtifactIdentity{} &&
        !CompleteRemoval(
            save_dir, document, stage.directory / stage.name, identity, control, errors))
        return false;
    auto& receipt = found->second;
    const bool reset =
        receipt.retired || receipt.completion.phase != detail::NamespaceReceiptPhase::Prepared;
    if (reset && !RecordReceipts(save_dir, document, {&receipt}, 0, control, errors, nullptr, true))
        return false;
    return CompleteReceipt(save_dir, document, receipt, control, nullptr, errors) ==
           detail::NamespaceRetirementOutcome::Retired;
}

bool ReadUndo(const fs::path& save_dir,
              const JournalDocument& document,
              const JournalEntry& entry,
              std::string& bytes) {
    // A crash can interrupt the undo publication itself after its first move.
    // Both names and the payload identity were recorded before either move.
    auto input = std::make_unique<SavedInputFile>(journal_directory(save_dir) / entry.undo);
    if (input->missing()) {
        const auto stage =
            JournalStage(save_dir, document.undo_directory_identity, "undo", entry.undo);
        input = std::make_unique<SavedInputFile>(stage.directory / stage.name);
    }
    ArtifactIdentity identity{};
    return input->identity(identity) && identity == entry.undo_identity &&
           input->read(bytes, kMaxUndoBytes) && bytes.size() == entry.prev_bytes &&
           fnv1a64_bytes(bytes.data(), bytes.size()) == entry.prev_fnv64;
}

bool DetachInitialControl(const fs::path& save_dir,
                          JournalDocument& document,
                          const std::string& bytes,
                          ArtifactIdentity& control,
                          std::vector<std::string>* errors) {
    if (!document.current_schema || document.cleanup || !document.entries.empty() ||
        !document.receipts.empty())
        return true;
    const auto path = journal_directory(save_dir) / "txn.json";
    std::uint64_t links = 0;
    {
        const SavedInputFile input(path);
        ArtifactIdentity actual{};
        std::string checked;
        if (!input.identity(actual) || actual != control || !input.link_count(links) ||
            !input.read(checked, kMaxSnapshotIndexBytes) || checked != bytes) {
            AddError(errors, "initial snapshot control changed before recovery");
            return false;
        }
    }
    if (links == 1)
        return true;
    // The first header has no ownership record for its root staging name. A
    // crash between link and source retirement leaves that name neutral: never
    // append cleanup records through its inode or claim its removal. Stage one
    // independent copy (bounded by the admitted 16 MiB control stream), retire
    // only the verified journal link, then exclusively install the copy.
    fs::path temporary;
    ArtifactIdentity incoming{};
    if (!WorldSaveService::prepare_restoration(
            save_dir / "txn.json", bytes, temporary, incoming, errors))
        return false;
    const auto slot = CleanupStage(save_dir, document.undo_directory_identity, path);
    if (!WorldSaveService::remove_owned_entry(path, control, errors, false, &slot)) {
        WorldSaveService::remove_owned_entry(temporary, incoming, nullptr);
        return false;
    }
    if (!WorldSaveService::publish_restoration(temporary, path, {}, incoming, errors))
        return false;
    control = incoming;
    document.version = {};
    return true;
}

bool VerifyRetiredIndexUndo(const fs::path& save_dir,
                            const JournalDocument& document,
                            std::vector<std::string>* errors) {
    const auto entry =
        std::find_if(document.entries.begin(), document.entries.end(), [](const auto& candidate) {
            return candidate.path == kSnapshotIndexRelativePath && candidate.action == "replace";
        });
    if (entry == document.entries.end())
        return false;
    std::string bytes;
    SnapshotIndex previous;
    std::string error;
    if (!ReadUndo(save_dir, document, *entry, bytes) ||
        !decode_snapshot_index(bytes, previous, error) ||
        previous.generation != document.base_generation || previous.txn_id != document.txn_id - 1) {
        AddError(errors, "retired snapshot index undo identity invalid");
        return false;
    }
    return true;
}

// Windows publication links the destination before retiring the source name, so an
// interruption can leave a recorded temporary (or its cleanup slot) as a second name of the
// occupant. Retire only those recorded names; any other link refuses before mutation.
bool RetirePublicationAliases(const fs::path& save_dir,
                              JournalDocument& document,
                              ArtifactIdentity& control,
                              const JournalEntry& entry,
                              const fs::path& destination,
                              const ArtifactIdentity& current,
                              bool retire,
                              std::vector<std::string>* errors) {
    if (entry.action != "replace" || current == ArtifactIdentity{})
        return true;
    std::vector<std::pair<fs::path, BoundPublicationStage>> aliases;
    for (const auto& [name, identity] :
         {std::pair{entry.incoming_temporary, entry.incoming_identity},
          std::pair{entry.restored_temporary, entry.restored_identity}}) {
        if (name.empty() || identity != current)
            continue;
        const auto temporary = save_dir / name;
        const auto slot = CleanupStage(save_dir, document.undo_directory_identity, temporary);
        for (const auto& candidate : {temporary, slot.directory / slot.name}) {
            ArtifactIdentity actual{};
            bool missing = false;
            if (!WorldSaveService::artifact_identity(candidate, actual, missing)) {
                AddError(errors, "snapshot publication alias unreadable: " + entry.path);
                return false;
            }
            if (!missing && actual == current)
                aliases.emplace_back(candidate, slot);
        }
    }
    if (aliases.empty())
        return true;
    ArtifactIdentity occupant{};
    bool missing = false;
    if (!WorldSaveService::artifact_identity(
            destination, occupant, missing, false, static_cast<unsigned>(aliases.size() + 1)) ||
        missing || occupant != current) {
        AddError(errors, "foreign snapshot publication alias: " + entry.path);
        return false;
    }
    if (!retire)
        return true;
    for (const auto& [alias, slot] : aliases)
        if (!CompleteRemoval(save_dir, document, alias, current, control, errors, false, &slot))
            return false;
    return true;
}

// Undo is replayable: the identity of a restoration is itself journaled before publication.
// Never overwrite an occupant merely because its bytes differ from the old commit.
bool CompleteRemoval(const fs::path& save_dir,
                     JournalDocument& document,
                     const fs::path& path,
                     const ArtifactIdentity& identity,
                     ArtifactIdentity& control,
                     std::vector<std::string>* errors,
                     bool directory,
                     const BoundPublicationStage* stage,
                     const RemovalJournalVerification* verification) {
    detail::RecoveryBarrierScope removal(detail::RecoveryBarrier::RemovalComplete);
    if (!CompleteRemovalImpl(
            save_dir, document, path, identity, control, errors, directory, stage, verification))
        return false;
    removal.succeed();
    return true;
}

bool RollbackEntries(const fs::path& save_dir,
                     JournalDocument& document,
                     ArtifactIdentity& control,
                     std::vector<std::string>* errors) {
    if (!MatchesIdentity(journal_directory(save_dir), document.journal_identity, true) ||
        !MatchesIdentity(
            journal_directory(save_dir) / "undo", document.undo_directory_identity, true)) {
        AddError(errors, "snapshot journal directory ownership changed");
        return false;
    }
    std::vector<JournalEntry*> order;
    order.reserve(document.entries.size());
    for (auto& entry : document.entries)
        if (entry.path == kSnapshotIndexRelativePath)
            order.push_back(&entry);
    for (auto it = document.entries.rbegin(); it != document.entries.rend(); ++it)
        if (it->path != kSnapshotIndexRelativePath)
            order.push_back(&*it);
    for (auto* entry : order) {
        if (document.current_schema &&
            !SaveTransaction::recovery_versions(
                save_dir / entry->path, control, entry->live_versions, errors))
            return false;
        ArtifactIdentity current{};
        bool missing = false;
        bool previous_bytes = false;
        if (!OwnedOccupant(
                save_dir / entry->path, *entry, current, missing, previous_bytes, errors) ||
            !RetirePublicationAliases(save_dir,
                                      document,
                                      control,
                                      *entry,
                                      save_dir / entry->path,
                                      current,
                                      false,
                                      errors))
            return false;
    }
    for (auto* entry : order) {
        const auto destination = save_dir / entry->path;
        // Test observation only: attribute every completed barrier in this
        // restoration to the member it serves.
        detail::ScopedRecoveryMember member(entry->path == kSnapshotIndexRelativePath
                                                ? detail::RecoveryMemberRole::Index
                                                : detail::RecoveryMemberRole::Payload);
        detail::RecoveryBarrierScope entry_barrier(detail::RecoveryBarrier::RollbackEntry);
        ArtifactIdentity current{};
        bool missing = false;
        bool previous_bytes = false;
        if (!OwnedOccupant(destination, *entry, current, missing, previous_bytes, errors) ||
            !RetirePublicationAliases(
                save_dir, document, control, *entry, destination, current, true, errors))
            return false;
        const auto retired_stage = JournalStage(
            save_dir, document.undo_directory_identity, "rollback-retired", destination);
        const auto restored_stage =
            JournalStage(save_dir, document.undo_directory_identity, "restored", destination);
        if (!missing && !previous_bytes && entry->rollback_retired_identity != current) {
            entry->rollback_retired_identity = current;
            if (!AppendEntry(save_dir, document, *entry, control, errors))
                return false;
        }
        if (entry->action == "create") {
            const auto identity = missing ? entry->rollback_retired_identity : current;
            const auto superseded = CompleteSupersededAbsence(
                save_dir, document, destination, identity, control, retired_stage, errors);
            if (superseded.has_value()) {
                if (!*superseded)
                    return false;
            } else if (document.current_schema && identity == ArtifactIdentity{} &&
                       (kNeedsFileReceipts || HasReceipt(document, entry->path))) {
                if (!PrepareReceipt(save_dir,
                                    document,
                                    destination,
                                    document.journal_identity,
                                    false,
                                    control,
                                    errors,
                                    true))
                    return false;
                auto& receipt = ReceiptFor(document, entry->path);
                if (CompleteReceipt(save_dir, document, receipt, control, nullptr, errors) !=
                    detail::NamespaceRetirementOutcome::Retired)
                    return false;
            } else if (!CompleteRemoval(save_dir,
                                        document,
                                        destination,
                                        identity,
                                        control,
                                        errors,
                                        false,
                                        &retired_stage)) {
                return false;
            }
        } else {
            if (!previous_bytes) {
                std::string restored;
                {
                    if (!ReadUndo(save_dir, document, *entry, restored)) {
                        AddError(errors, "journal undo copy missing or corrupt: " + entry->path);
                        return false;
                    }
                }
                fs::path temporary;
                bool temporary_missing = true;
                if (!entry->restored_temporary.empty()) {
                    temporary = save_dir / entry->restored_temporary;
                    ArtifactIdentity actual{};
                    if (!WorldSaveService::artifact_identity(
                            temporary, actual, temporary_missing) ||
                        (!temporary_missing && actual != entry->restored_identity)) {
                        AddError(errors, "snapshot restoration ownership changed");
                        return false;
                    }
                }
                if (temporary_missing && entry->restored_identity != ArtifactIdentity{}) {
                    temporary = restored_stage.directory / restored_stage.name;
                    ArtifactIdentity actual{};
                    if (!WorldSaveService::artifact_identity(
                            temporary, actual, temporary_missing) ||
                        (!temporary_missing && actual != entry->restored_identity)) {
                        AddError(errors, "snapshot restoration quarantine ownership changed");
                        return false;
                    }
                }
                if (temporary_missing) {
                    if (!WorldSaveService::prepare_restoration(save_dir / destination.filename(),
                                                               restored,
                                                               temporary,
                                                               entry->restored_identity,
                                                               errors))
                        return false;
                    entry->restored_temporary =
                        Filesystem::GenericUtf8PathString(temporary.lexically_relative(save_dir));
                    if (!AppendEntry(save_dir, document, *entry, control, errors))
                        return false;
                }
                const auto retired_path = retired_stage.directory / retired_stage.name;
                const auto retired_name =
                    Filesystem::GenericUtf8PathString(retired_path.lexically_relative(save_dir));
                if (document.current_schema &&
                    (kNeedsFileReceipts || HasReceipt(document, retired_name)) &&
                    !PrepareReceipt(save_dir,
                                    document,
                                    retired_path,
                                    current,
                                    false,
                                    control,
                                    errors,
                                    false,
                                    false,
                                    destination))
                    return false;
                const auto* retired_volume =
                    HasReceipt(document, retired_name)
                        ? &ReceiptFor(document, retired_name).completion.stable_volume
                        : nullptr;
                if (!WorldSaveService::publish_restoration(temporary,
                                                           destination,
                                                           current,
                                                           entry->restored_identity,
                                                           errors,
                                                           &restored_stage,
                                                           &retired_stage,
                                                           retired_volume))
                    return false;
            }
            // A prior rename may have succeeded before its flush failed. Matching bytes
            // still require completion before any later (especially payload) entry changes.
            if (document.current_schema && previous_bytes)
                report_snapshot_step("crash-before-restoration-completion", destination);
            if (previous_bytes &&
                !WorldSaveService::complete_restoration(destination,
                                                        current,
                                                        {destination.parent_path(),
                                                         save_dir,
                                                         restored_stage.directory,
                                                         retired_stage.directory},
                                                        errors))
                return false;
        }
        if (document.current_schema && entry->action == "replace" &&
            entry->rollback_retired_identity != ArtifactIdentity{} &&
            !CompleteRemoval(save_dir,
                             document,
                             retired_stage.directory / retired_stage.name,
                             entry->rollback_retired_identity,
                             control,
                             errors))
            return false;
        report_snapshot_step("rollback-entry", destination);
        if (!WorldSaveService::durable_flush_directory(
                NearestExistingDirectory(destination.parent_path()), errors))
            return false;
        if (entry_barrier.observing())
            entry_barrier.set_volume(StableVolumeOf(destination.parent_path()));
        entry_barrier.succeed();
    }
    return true;
}

// Inventory and bind every artifact before retirement. A substituted directory/file or unknown
// leaf refuses cleanup; recursive deletion cannot prove ownership.
bool JournalDirectoriesOwned(const fs::path& save_dir,
                             const JournalDocument& document,
                             bool retiring,
                             std::vector<std::string>* errors) {
    const auto directory_owned = [retiring](const fs::path& path,
                                            const ArtifactIdentity& expected) {
        ArtifactIdentity actual{};
        bool missing = false;
        return WorldSaveService::artifact_identity(path, actual, missing, true) &&
               ((missing && retiring) || (!missing && actual == expected));
    };
    const auto journal = journal_directory(save_dir);
    if (!directory_owned(journal, document.journal_identity) ||
        !directory_owned(journal / "undo", document.undo_directory_identity)) {
        AddError(errors, "snapshot journal directory ownership changed");
        return false;
    }
    return true;
}

bool JournalInventory(const fs::path& save_dir,
                      const JournalDocument& document,
                      const ArtifactIdentity& control,
                      std::map<fs::path, ArtifactIdentity>& files,
                      std::vector<std::string>* errors,
                      bool retiring = false,
                      bool inventory_only = false,
                      std::size_t* visited_entries = nullptr,
                      bool scan_directories = true) {
    const auto journal = journal_directory(save_dir);
    if (control != ArtifactIdentity{})
        files.emplace(journal / "txn.json", control);
    for (const auto& entry : document.entries) {
        if (visited_entries)
            ++*visited_entries;
        if (!entry.undo.empty())
            files.emplace(journal / entry.undo, entry.undo_identity);
        for (const auto& [name, identity] :
             {std::pair{entry.undo_temporary, entry.undo_identity},
              std::pair{entry.incoming_temporary, entry.incoming_identity},
              std::pair{entry.restored_temporary, entry.restored_identity}}) {
            if (!name.empty())
                files.emplace(save_dir / name, identity);
        }
        for (const auto& [phase, identity] :
             {std::pair{"incoming", entry.incoming_identity},
              std::pair{"retired", entry.installed_identity},
              std::pair{"restored", entry.restored_identity},
              std::pair{"rollback-retired", entry.rollback_retired_identity}}) {
            const auto slot =
                JournalStage(save_dir, document.undo_directory_identity, phase, entry.path);
            files.emplace(slot.directory / slot.name, identity);
        }
        if (!entry.undo.empty()) {
            const auto slot =
                JournalStage(save_dir, document.undo_directory_identity, "undo", entry.undo);
            files.emplace(slot.directory / slot.name, entry.undo_identity);
        }
    }
    // Outside-undo temporary/control files also move only through known slots.
    // Register their deterministic cleanup names before inventory validation.
    // map insertion preserves iterators; a newly added slot is already inside
    // undo, so its next lookup adds nothing. At most one slot per original file.
    for (const auto& [path, identity] : files) {
        const auto slot = CleanupStage(save_dir, document.undo_directory_identity, path);
        files.emplace(slot.directory / slot.name, identity);
    }
    std::map<std::string, ArtifactIdentity> creates;
    for (const auto& entry : document.entries)
        if (entry.action == "create")
            creates.emplace(entry.path, entry.rollback_retired_identity);
    for (const auto& [key, receipt] : document.receipts) {
        const auto& name = key.first;
        const auto path = save_dir / name;
        bool allowed =
            receipt.directory
                ? (path == journal && receipt.completion.identity == document.journal_identity) ||
                      (path == journal / "undo" &&
                       receipt.completion.identity == document.undo_directory_identity)
                : files.contains(path) && files.at(path) == receipt.completion.identity;
        if (!allowed && !receipt.directory) {
            const auto history = document.recorded_slots.find(name);
            allowed = history != document.recorded_slots.end() &&
                      history->second.contains(receipt.completion.identity);
        }
        if (!allowed && !receipt.directory) {
            const auto created = creates.find(name);
            allowed =
                created != creates.end() &&
                (receipt.absent_only ? document.recorded_absences.contains(name) &&
                                           receipt.completion.identity == document.journal_identity
                                     : receipt.completion.identity == created->second);
        }
        if (receipt.absent_only && files.contains(path))
            allowed = false;
        if (!allowed) {
            AddError(errors, "receipt outside recorded snapshot inventory");
            return false;
        }
    }
    // Historical temporary receipts remain live inventory after a writer has
    // moved on to another temporary name. Only the latest generation owns a
    // physical slot; previous generations retain their immutable evidence.
    for (const auto& [key, receipt] : document.receipts) {
        if (receipt.directory || member_path_allowed(key.first) ||
            key.first == kSnapshotIndexRelativePath)
            continue;
        const auto latest =
            document.receipts.upper_bound({key.first, std::numeric_limits<std::uint64_t>::max()});
        if (latest == document.receipts.begin() || std::prev(latest)->first != key)
            continue;
        const auto path = save_dir / key.first;
        if (!files.contains(path)) {
            files.emplace(path, receipt.completion.identity);
            const auto slot = CleanupStage(save_dir, document.undo_directory_identity, path);
            files.emplace(slot.directory / slot.name, receipt.completion.identity);
        }
    }
    if (inventory_only)
        return true;
    const auto control_links =
        document.external_control ? ControlAliasLinks(save_dir, document) : 1u;
    if (control_links == 0) {
        AddError(errors, "snapshot receipt control alias ownership changed");
        return false;
    }
    if (!JournalDirectoriesOwned(save_dir, document, retiring, errors))
        return false;
    std::size_t inspected = 0;
    for (const auto& directory : {journal, journal / "undo"}) {
        if (!scan_directories)
            break;
        ArtifactIdentity actual{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(directory, actual, missing, true))
            return false;
        if (missing && retiring)
            continue;
        for (const auto& child : PublicationFilesystem::DirectoryEntries(directory)) {
            const auto child_path = PublicationFilesystem::EntryPath(directory, child);
            if (inspected++ == kMaxSnapshotMembers ||
                (child_path != journal / "undo" && !files.contains(child_path))) {
                AddError(errors, "unknown snapshot journal artifact");
                return false;
            }
        }
    }
    for (const auto& [path, identity] : files) {
        ArtifactIdentity actual{};
        bool missing = false;
        const auto links = document.external_control && identity == document.control_identity
                               ? control_links
                               : std::numeric_limits<unsigned>::max();
        if (!WorldSaveService::artifact_identity(path, actual, missing, false, links) ||
            (!missing && actual != identity)) {
            AddError(errors, "snapshot cleanup artifact ownership changed");
            return false;
        }
    }
    return true;
}

// Initial creation owns files in its artifact registry rather than a previous
// committed tree. Complete its admitted files before releasing that registry or
// the control stream. The index batch always completes before the payload batch.
bool CompleteCreatedFiles(const fs::path& save_dir,
                          JournalDocument& document,
                          ArtifactIdentity& control,
                          const std::vector<CreatedWorldArtifacts::OwnedFile>& files,
                          std::vector<std::string>* errors) {
    std::map<fs::path, ArtifactIdentity> inventory;
    if (!JournalInventory(save_dir, document, control, inventory, errors))
        return false;
    // Admission of the whole registry subset precedes the first namespace change.
    for (const auto& file : files) {
        const auto name = Filesystem::GenericUtf8PathString(file.path.lexically_relative(save_dir));
        const auto entry = std::find_if(document.entries.begin(),
                                        document.entries.end(),
                                        [&](const auto& value) { return value.path == name; });
        if (entry == document.entries.end()) {
            const auto found = inventory.find(file.path);
            if (found == inventory.end() || found->second != file.identity)
                return false;
        } else if (file.identity != entry->previous_identity &&
                   file.identity != entry->incoming_identity &&
                   file.identity != entry->installed_identity)
            return false;
    }
    if (!document.cleanup) {
        for (const auto& file : files) {
            const auto name =
                Filesystem::GenericUtf8PathString(file.path.lexically_relative(save_dir));
            const auto entry = std::find_if(document.entries.begin(),
                                            document.entries.end(),
                                            [&](const auto& value) { return value.path == name; });
            if (entry != document.entries.end() && entry->installed_identity != file.identity) {
                entry->installed_identity = file.identity;
                if (!AppendEntry(save_dir, document, *entry, control, errors))
                    return false;
            }
        }
        bool missing = false;
        if (!WorldSaveService::artifact_identity(save_dir, document.root_identity, missing, true) ||
            missing)
            return false;
        document.control_identity = control;
        auto record = MetadataRecord(document, "cleanup");
        record["root_identity"] = document.root_identity;
        record["control_identity"] = control;
        // No previous committed world exists. This existing cleanup record must
        // be durable before registry removals: recovery must never recreate a
        // registry file whose identity has already been released.
        if (!AppendMetadata(save_dir, document, record, control, errors))
            return false;
        document.cleanup = true;
    }
    for (const bool index_batch : {true, false}) {
        std::map<std::string, RetirementReceipt> candidates;
        std::vector<std::pair<fs::path, BoundPublicationStage>> removals;
        for (const auto& file : files) {
            const auto name =
                Filesystem::GenericUtf8PathString(file.path.lexically_relative(save_dir));
            if ((name == kSnapshotIndexRelativePath) != index_batch)
                continue;
            const auto entry = std::find_if(document.entries.begin(),
                                            document.entries.end(),
                                            [&](const auto& value) { return value.path == name; });
            const auto stage =
                entry == document.entries.end()
                    ? CleanupStage(save_dir, document.undo_directory_identity, file.path)
                    : JournalStage(
                          save_dir, document.undo_directory_identity, "retired", file.path);
            removals.emplace_back(file.path, stage);
            if (kNeedsFileReceipts) {
                // The member's retirement slot is already admitted by its entry.
                // A temporary also needs its original name covered on retry.
                for (const auto& candidate :
                     {entry == document.entries.end() ? file.path : fs::path{},
                      stage.directory / stage.name}) {
                    if (candidate.empty())
                        continue;
                    const auto relative =
                        Filesystem::GenericUtf8PathString(candidate.lexically_relative(save_dir));
                    candidates.emplace(relative,
                                       RetirementReceipt{.path = relative,
                                                         .completion = {.identity = file.identity},
                                                         .source_path = file.path});
                }
            }
        }
        if (!PrepareReceipts(save_dir, document, candidates, control, errors))
            return false;
        std::vector<ReceiptRemoval> completions;
        for (const auto& [path, stage] : removals) {
            const auto file = std::find_if(
                files.begin(), files.end(), [&](const auto& value) { return value.path == path; });
            const auto superseded = CompleteSupersededAbsence(
                save_dir, document, path, file->identity, control, stage, errors);
            if (superseded.has_value()) {
                if (!*superseded)
                    return false;
                continue;
            }
            const auto completion_name = Filesystem::GenericUtf8PathString(
                (stage.directory / stage.name).lexically_relative(save_dir));
            const auto* stable_volume =
                HasReceipt(document, completion_name)
                    ? &ReceiptFor(document, completion_name).completion.stable_volume
                    : nullptr;
            ArtifactIdentity actual{};
            bool missing = false;
            if (!WorldSaveService::artifact_identity(path, actual, missing) ||
                (!missing && (actual != file->identity ||
                              !WorldSaveService::remove_owned_entry(
                                  path, file->identity, errors, false, &stage, stable_volume))))
                return false;
            if (!kNeedsFileReceipts) {
                if (!CompleteRemoval(
                        save_dir, document, path, file->identity, control, errors, false, &stage))
                    return false;
                continue;
            }
            for (const auto& candidate : {path, stage.directory / stage.name}) {
                const auto name =
                    Filesystem::GenericUtf8PathString(candidate.lexically_relative(save_dir));
                if (candidates.contains(name))
                    completions.push_back(
                        ReceiptRemovalFor(save_dir, document, ReceiptFor(document, name), &stage));
            }
        }
        if (CompleteReceipts(save_dir, document, completions, control, errors) !=
            detail::NamespaceRetirementOutcome::Retired)
            return false;
    }
    return true;
}

bool FinishLegacyJournal(const fs::path& save_dir,
                         const JournalDocument& document,
                         const ArtifactIdentity& control,
                         std::vector<std::string>* errors) {
    std::map<fs::path, ArtifactIdentity> files;
    if (!JournalInventory(save_dir, document, control, files, errors))
        return false;
    const auto journal = journal_directory(save_dir);
    for (const auto& [path, identity] : files) {
        if (path == journal / "txn.json" || path == journal / "undo/cleanup.txn.json")
            continue;
        ArtifactIdentity actual{};
        bool missing = false;
        const auto slot = CleanupStage(save_dir, document.undo_directory_identity, path);
        if (!WorldSaveService::artifact_identity(path, actual, missing) ||
            (!missing &&
             !WorldSaveService::remove_owned_entry(path, identity, errors, false, &slot)))
            return false;
    }
    const auto control_slot =
        CleanupStage(save_dir, document.undo_directory_identity, journal / "txn.json");
    if (control != ArtifactIdentity{} &&
        !WorldSaveService::remove_owned_entry(
            journal / "txn.json", control, errors, false, &control_slot))
        return false;
    report_snapshot_step("journal-unlinked", journal / "txn.json");
    const BoundPublicationStage undo_slot{.directory = journal,
                                          .name = "undo",
                                          .directory_identity = document.journal_identity,
                                          .report = &report_snapshot_step};
    return WorldSaveService::remove_owned_entry(
               journal / "undo", document.undo_directory_identity, errors, true, &undo_slot) &&
           WorldSaveService::remove_owned_entry(journal, document.journal_identity, errors, true);
}

// The original control stream becomes the independently discoverable receipt carrier.
// Its identity is recorded before the move. It remains outside both directories being
// retired, and is itself released only after all recorded completions succeed.
bool IsolateRetainedJournal(const fs::path& save_dir,
                            const JournalDocument& document,
                            std::vector<std::string>* errors) {
    ArtifactIdentity identity{};
    bool missing = false;
    if (!WorldSaveService::artifact_identity(journal_directory(save_dir), identity, missing, true))
        return false;
    if (!missing && (!HasReceipt(document, "journal") || !HasReceipt(document, "journal/undo") ||
                     !WorldSaveService::retain_owned_directory(journal_directory(save_dir),
                                                               RetainedJournal(save_dir, document),
                                                               document.journal_identity,
                                                               document.root_identity,
                                                               errors)))
        return false;
    AddError(errors, "namespace receipts retained; filesystem durability unqualified");
    return true;
}

bool FinishJournalImpl(const fs::path& save_dir,
                       JournalDocument& document,
                       ArtifactIdentity control,
                       std::vector<std::string>* errors) {
    if (!document.current_schema)
        return FinishLegacyJournal(save_dir, document, control, errors);
    const auto journal = journal_directory(save_dir);
    std::map<fs::path, ArtifactIdentity> files;
    if (!JournalInventory(save_dir, document, control, files, errors, document.cleanup))
        return false;
    if (!document.cleanup) {
        bool missing = false;
        if (!WorldSaveService::artifact_identity(save_dir, document.root_identity, missing, true) ||
            missing)
            return false;
        document.control_identity = control;
        auto record = MetadataRecord(document, "cleanup");
        record["root_identity"] = document.root_identity;
        record["control_identity"] = control;
        if (!AppendMetadata(save_dir, document, record, control, errors))
            return false;
        document.cleanup = true;
    }
    if (document.control_identity != control ||
        !MatchesIdentity(save_dir, document.root_identity, true)) {
        AddError(errors, "snapshot receipt carrier ownership changed");
        return false;
    }
    // POSIX needs only directory receipts unless recovery already recorded a file.
    std::map<std::string, RetirementReceipt> candidates;
    const auto prepare = [&](const fs::path& path,
                             const ArtifactIdentity& identity,
                             bool directory) {
        if (identity != ArtifactIdentity{}) {
            const auto name = Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir));
            candidates.emplace(name,
                               RetirementReceipt{.path = name,
                                                 .completion = {.identity = identity},
                                                 .directory = directory,
                                                 .absent_only = false,
                                                 .retired = false});
        }
    };
    for (const auto& [path, identity] : files)
        if (kNeedsFileReceipts)
            prepare(path, identity, false);
    // POSIX also re-observes previously recorded file receipts, including absent
    // slots, before reusing their immutable volume binding during cleanup.
    for (auto receipt = document.receipts.begin(); receipt != document.receipts.end();) {
        const auto next = document.receipts.upper_bound(
            {receipt->first.first, std::numeric_limits<std::uint64_t>::max()});
        const auto& latest = std::prev(next)->second;
        if (!latest.superseded)
            candidates.try_emplace(latest.path, latest);
        receipt = next;
    }
    prepare(journal / "undo", document.undo_directory_identity, true);
    prepare(journal, document.journal_identity, true);
    bool retained_conflict = false;
    if (!PrepareReceipts(
            save_dir, document, candidates, control, errors, false, &retained_conflict))
        return false;
    if (!document.external_control) {
        ArtifactIdentity occupant{};
        bool missing = false;
        const auto carrier = ReceiptCarrier(save_dir, document);
        if (!WorldSaveService::artifact_identity(carrier, occupant, missing) || !missing) {
            AddError(errors, "snapshot receipt carrier already occupied");
            return false;
        }
        const auto slot =
            CleanupStage(save_dir, document.undo_directory_identity, journal / "txn.json");
        if (!WorldSaveService::publish_restoration(
                journal / "txn.json", carrier, {}, control, errors, &slot))
            return false;
        document.external_control = true;
        report_snapshot_step("crash-receipt-carrier-published", carrier);
    }
    if (retained_conflict)
        return IsolateRetainedJournal(save_dir, document, errors);
    detail::DirectoryFlushBatch file_flushes;
    std::vector<ReceiptRemoval> file_removals;
    for (const auto& [path, identity] : files) {
        if (identity == ArtifactIdentity{})
            continue;
        const auto name = Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir));
        const auto slot = CleanupStage(save_dir, document.undo_directory_identity, path);
        const auto found = LatestReceipt(document, name);
        if (found == document.receipts.end()) {
            ArtifactIdentity actual{};
            bool missing = false;
            const auto links = document.external_control && identity == document.control_identity
                                   ? ControlAliasLinks(save_dir, document)
                                   : std::numeric_limits<unsigned>::max();
            if (links == 0 ||
                !WorldSaveService::artifact_identity(path, actual, missing, false, links) ||
                (!missing && actual != identity))
                return false;
            // Missing POSIX inventory slots need no individual phase records:
            // the directory receipts below repeat their namespace barriers.
            if (missing)
                continue;
            if (!CompleteRemoval(save_dir, document, path, identity, control, errors, false, &slot))
                return false;
            continue;
        }
    }
    if (!file_flushes.flush(errors))
        return false;
    // Receipts also cover rolled-back create destinations and recorded absences,
    // which are deliberately outside the temporary-file inventory. Replay each
    // latest binding; older generations retain evidence but no longer own a name.
    for (auto receipt = document.receipts.begin(); receipt != document.receipts.end();) {
        const auto next = document.receipts.upper_bound(
            {receipt->first.first, std::numeric_limits<std::uint64_t>::max()});
        auto& latest = std::prev(next)->second;
        if (!latest.directory && !latest.superseded) {
            const auto slot =
                CleanupStage(save_dir, document.undo_directory_identity, save_dir / latest.path);
            file_removals.push_back(ReceiptRemovalFor(save_dir, document, latest, &slot));
        }
        receipt = next;
    }
    const auto file_outcome = CompleteReceipts(save_dir, document, file_removals, control, errors);
    if (file_outcome == detail::NamespaceRetirementOutcome::Failed)
        return false;
    if (file_outcome == detail::NamespaceRetirementOutcome::Retained)
        return IsolateRetainedJournal(save_dir, document, errors);
    bool all_retired = file_outcome == detail::NamespaceRetirementOutcome::Retired;
    report_snapshot_step("journal-unlinked", journal / "txn.json");
    std::vector<ReceiptRemoval> directory_removals;
    for (const auto& path : {journal / "undo", journal}) {
        const auto name = Filesystem::GenericUtf8PathString(path.lexically_relative(save_dir));
        directory_removals.push_back(
            ReceiptRemovalFor(save_dir, document, ReceiptFor(document, name), nullptr));
    }
    const auto directory_outcome =
        CompleteReceipts(save_dir, document, directory_removals, control, errors);
    if (directory_outcome == detail::NamespaceRetirementOutcome::Failed)
        return false;
    all_retired = all_retired && directory_outcome == detail::NamespaceRetirementOutcome::Retired;
    all_retired =
        all_retired &&
        std::all_of(document.receipts.begin(), document.receipts.end(), [](const auto& item) {
            return item.second.retired || item.second.reset || item.second.superseded;
        });
    if (!all_retired) {
        return IsolateRetainedJournal(save_dir, document, errors);
    }
    report_snapshot_step("crash-before-receipt-retirement", ReceiptCarrier(save_dir, document));
    const BoundPublicationStage carrier_slot{.directory = save_dir,
                                             .name = ReceiptCarrier(save_dir, document).filename(),
                                             .directory_identity = document.root_identity,
                                             .report = &report_snapshot_step};
    // The carrier was published from this journal by a same-volume operation.
    return WorldSaveService::remove_owned_entry(
        ReceiptCarrier(save_dir, document),
        control,
        errors,
        false,
        &carrier_slot,
        &ReceiptFor(document, "journal").completion.stable_volume);
}

bool FinishJournal(const fs::path& save_dir,
                   JournalDocument& document,
                   ArtifactIdentity control,
                   std::vector<std::string>* errors) {
    detail::ScopedRecoveryMember member(detail::RecoveryMemberRole::Journal);
    detail::RecoveryBarrierScope finish(detail::RecoveryBarrier::JournalFinish);
    if (!FinishJournalImpl(save_dir, document, control, errors))
        return false;
    finish.succeed();
    return true;
}

// Receipt names are a closed, bounded inventory in the save root. They remain
// discoverable after txn.json and both journal directories have disappeared.
// Isolated journals keep the original encoding: only the journal prefix maps to
// the carrier's deterministic sibling. Never replay removals through old names.
bool RetainedJournalInventory(const fs::path& save_dir,
                              const JournalDocument& document,
                              const std::map<fs::path, ArtifactIdentity>& files) {
    if (!HasReceipt(document, "journal") || !HasReceipt(document, "journal/undo"))
        return false;
    const auto retained = RetainedJournal(save_dir, document);
    const auto journal = journal_directory(save_dir);
    std::size_t inspected = 0;
    for (const auto& directory : {retained, retained / "undo"}) {
        ArtifactIdentity actual{};
        bool missing = false;
        const auto& expected =
            directory == retained ? document.journal_identity : document.undo_directory_identity;
        if (!WorldSaveService::artifact_identity(directory, actual, missing, true) ||
            (!missing && actual != expected) || (missing && directory == retained))
            return false;
        if (missing)
            continue;
        // The existing member ceiling bounds both directory scans together.
        for (const auto& child : PublicationFilesystem::DirectoryEntries(directory)) {
            const auto child_path = PublicationFilesystem::EntryPath(directory, child);
            if (inspected++ == kMaxSnapshotMembers)
                return false;
            if (child_path == retained / "undo")
                continue;
            const auto original = journal / child_path.lexically_relative(retained);
            const auto found = files.find(original);
            if (found == files.end() ||
                !WorldSaveService::artifact_identity(child_path, actual, missing) || missing ||
                actual != found->second)
                return false;
        }
    }
    return true;
}

bool RecoverReceiptCarriers(const fs::path& save_dir,
                            std::vector<std::string>* errors,
                            bool& admission_blocked) {
    std::vector<fs::path> carriers;
    std::error_code iterator_error;
    auto iterator = PublicationFilesystem::DirectoryEntries(save_dir, iterator_error);
    if (iterator_error == std::errc::no_such_file_or_directory)
        return true;
    if (iterator_error)
        return false;
    std::size_t inspected = 0;
    for (const PublicationFilesystem::DirectoryIterator end; iterator != end;
         iterator.increment(iterator_error)) {
        if (iterator_error || inspected++ == kMaxSnapshotMembers)
            return false;
        const auto name = Filesystem::GenericUtf8PathString(iterator->path().filename());
        if (IsReceiptCarrierName(name))
            carriers.push_back(PublicationFilesystem::EntryPath(save_dir, *iterator));
    }
    if (iterator_error)
        return false;
    std::sort(carriers.begin(), carriers.end());
    for (const auto& carrier : carriers) {
        std::string bytes;
        ArtifactIdentity identity{};
        {
            const SavedInputFile input(carrier);
            if (!input.identity(identity) || !input.read(bytes, kMaxSnapshotIndexBytes)) {
                AddError(errors, "unreadable snapshot receipt carrier");
                return false;
            }
        }
        JournalDocument document;
        std::string error;
        ArtifactIdentity root_identity{};
        detail::StableVolumeIdentity current_volume{};
        bool root_missing = false;
        if (!ParseJournal(bytes, document, error) || !document.current_schema ||
            !document.cleanup || ReceiptCarrier(save_dir, document) != carrier ||
            document.control_identity != identity ||
            !WorldSaveService::artifact_identity(save_dir,
                                                 root_identity,
                                                 root_missing,
                                                 true,
                                                 std::numeric_limits<unsigned>::max(),
                                                 &current_volume) ||
            root_missing || root_identity != document.root_identity) {
            AddError(errors, "invalid snapshot receipt carrier");
            return false;
        }
        document.external_control = true;
        std::map<fs::path, ArtifactIdentity> files;
        if (!JournalInventory(save_dir, document, identity, files, errors, true, true))
            return false;
        ArtifactIdentity isolated_identity{};
        bool isolated_missing = false;
        if (!WorldSaveService::artifact_identity(
                RetainedJournal(save_dir, document), isolated_identity, isolated_missing, true))
            return false;
        if (!isolated_missing) {
            if (isolated_identity != document.journal_identity ||
                !RetainedJournalInventory(save_dir, document, files) ||
                !WorldSaveService::durable_flush_directory(save_dir, errors))
                return false;
            continue;
        }
        ArtifactIdentity journal_identity{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(
                journal_directory(save_dir), journal_identity, missing, true))
            return false;
        const bool unqualified = std::any_of(
            document.receipts.begin(),
            document.receipts.end(),
            [&current_volume](const auto& item) {
#if defined(_WIN32)
                if (!item.second.completion.stable_volume.known() || !current_volume.known())
                    return true;
#endif
                return (!item.second.retired && !item.second.reset) ||
                       (item.second.completion.stable_volume.known() && current_volume.known() &&
                        item.second.completion.stable_volume != current_volume);
            });
        // Completed directory namespaces no longer confer ownership of their old
        // names. Native directory IDs can recycle while the carrier is retained;
        // comparing those IDs must not admit a later transaction's control files
        // as aliases, even when both transactions also reused the transaction ID.
        const bool detached =
            HasReceipt(document, "journal") && HasReceipt(document, "journal/undo") &&
            !ReceiptFor(document, "journal").reset && !ReceiptFor(document, "journal/undo").reset &&
            std::none_of(document.receipts.begin(), document.receipts.end(), [](const auto& item) {
                return !item.second.reset &&
                       item.second.completion.phase == detail::NamespaceReceiptPhase::Prepared;
            });
        if (!missing && unqualified && detached) {
            // Only the carrier name remains owned. Refuse unexpected hard links
            // without looking up control files in the writable journal namespace.
            ArtifactIdentity actual{};
            bool carrier_missing = false;
            if (!WorldSaveService::artifact_identity(carrier, actual, carrier_missing, false, 1) ||
                carrier_missing || actual != identity) {
                AddError(errors, "snapshot receipt carrier ownership changed");
                return false;
            }
            AddError(errors, "namespace receipts retained; completed journal names released");
            continue;
        }
        if (!missing && journal_identity != document.journal_identity) {
            AddError(errors, "snapshot receipt directory ownership changed");
            return false;
        }
        if (!FinishJournal(save_dir, document, identity, errors))
            return false;
        // Successful cleanup either retires or isolates the bound directories.
        // An occupied writable namespace must never be admitted as stale cleanup.
        if (!WorldSaveService::artifact_identity(
                journal_directory(save_dir), journal_identity, missing, true) ||
            !missing)
            return false;
        if (!WorldSaveService::artifact_identity(
                RetainedJournal(save_dir, document), isolated_identity, isolated_missing, true))
            return false;
        if (isolated_missing &&
            std::any_of(document.receipts.begin(), document.receipts.end(), [](const auto& item) {
                return !item.second.reset && !item.second.retired &&
                       item.second.completion.phase == detail::NamespaceReceiptPhase::Prepared;
            })) {
            // No recorded directory remains to move. Loading may continue, but
            // admission must preserve the incomplete carrier's exclusive names.
            ArtifactIdentity remaining_control{};
            bool carrier_missing = false;
            if (!WorldSaveService::artifact_identity(carrier, remaining_control, carrier_missing) ||
                (!carrier_missing && remaining_control != identity))
                return false;
            admission_blocked = admission_blocked || !carrier_missing;
        }
    }
    return true;
}

} // namespace

struct SaveTransaction::JournalState {
    JournalDocument document;
    bool valid = false;
    std::size_t parsed_records = 0;
    std::size_t inventory_entries = 0;
};

fs::path snapshot_index_path(const fs::path& save_dir) {
    return save_dir / "chunks" / "region" / "snapshot.json";
}

fs::path journal_directory(const fs::path& save_dir) {
    return save_dir / "journal";
}

bool member_path_allowed(std::string_view relative_path) {
    if (relative_path.empty() || relative_path.front() == '/') {
        return false;
    }
    if (relative_path.find('\\') != std::string_view::npos ||
        relative_path.find(':') != std::string_view::npos ||
        relative_path.find("..") != std::string_view::npos) {
        return false;
    }
    if (relative_path == "world_info.json" || relative_path == "aether_state.efs" ||
        relative_path == "chunks/region/world-manifest.json" ||
        relative_path == "chunks/region/plant-entities.json" ||
        relative_path == "chunks/region/plant-identities.json" ||
        relative_path == "chunks/region/creature-entities.json" ||
        relative_path == "chunks/region/container-state.ctn" ||
        relative_path == "chunks/region/trace-field.trc" ||
        relative_path == "chunks/region/explored-areas.exa" ||
        relative_path == "chunks/region/discovered-places.dpl" ||
        relative_path == "chunks/region/components.cmp" ||
        relative_path == SimulationPendingState::kMember ||
        relative_path == "chunks/region/ground-objects.json" ||
        relative_path == "chunks/region/field-pages.fpg" ||
        relative_path == "chunks/region/active-regions.arl") {
        return true;
    }
    if (relative_path.starts_with("far/")) {
        const auto key = World::ParseFarOverlayFileName(relative_path.substr(4));
        return key && key->tx >= -World::kFsv1MaxAbsTileIndex &&
               key->tx <= World::kFsv1MaxAbsTileIndex && key->tz >= -World::kFsv1MaxAbsTileIndex &&
               key->tz <= World::kFsv1MaxAbsTileIndex;
    }
    constexpr std::string_view kPrefix = "chunks/region/r.";
    constexpr std::string_view kSuffix = ".lmr";
    if (relative_path.size() <= kPrefix.size() + kSuffix.size() ||
        relative_path.substr(0, kPrefix.size()) != kPrefix ||
        relative_path.substr(relative_path.size() - kSuffix.size()) != kSuffix) {
        return false;
    }
    const std::string_view middle = relative_path.substr(
        kPrefix.size(), relative_path.size() - kPrefix.size() - kSuffix.size());
    const std::size_t dot = middle.find('.');
    if (dot == std::string_view::npos || middle.find('.', dot + 1) != std::string_view::npos) {
        return false;
    }
    return IsRegionCoordinate(middle.substr(0, dot)) && IsRegionCoordinate(middle.substr(dot + 1));
}

std::string encode_snapshot_index(const SnapshotIndex& index) {
    nlohmann::json root = nlohmann::json::object();
    const bool has_far_members =
        std::ranges::any_of(index.members, [](const SnapshotMember& member) {
            return member.path.starts_with("far/");
        });
    root["schema"] = has_far_members ? kFarSnapshotIndexSchema : kSnapshotIndexSchema;
    root["generation"] = index.generation;
    root["tick"] = index.tick;
    root["txn_id"] = index.txn_id;
    nlohmann::json anchors = nlohmann::json::array();
    for (const auto& anchor : index.anchors) {
        anchors.push_back(nlohmann::json::array({anchor[0], anchor[1], anchor[2]}));
    }
    root["anchors"] = std::move(anchors);
    nlohmann::json members = nlohmann::json::array();
    for (const SnapshotMember& member : index.members) {
        nlohmann::json item = nlohmann::json::object();
        item["path"] = member.path;
        item["class"] = member.cls == MemberClass::Authoritative ? "authoritative" : "derived";
        item["state"] = member.present ? "present" : "absent";
        item["bytes"] = member.bytes;
        item["fnv64"] = HexFnv64(member.fnv64);
        item["generation"] = member.generation;
        members.push_back(std::move(item));
    }
    root["members"] = std::move(members);
    std::string bytes;
    if (!BoundedJsonDump(root, kMaxSnapshotIndexBytes - 1, bytes))
        throw std::length_error("snapshot control JSON compatibility limit");
    return bytes + "\n";
}

bool decode_snapshot_index(std::string_view bytes, SnapshotIndex& out, std::string& error) {
    out = SnapshotIndex{};
    if (bytes.size() > kMaxSnapshotIndexBytes) {
        error = "snapshot index exceeds size cap";
        return false;
    }
    if (bytes.size() > kMaxSnapshotIndexBytes || !SavedInputLimits::JsonDepthAllowed(bytes)) {
        error = "snapshot control JSON compatibility limit";
        return false;
    }
    const std::string text(bytes);
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "malformed snapshot JSON";
        return false;
    }
    const nlohmann::json* schema = Field(root, "schema");
    const bool far_schema = schema && *schema == kFarSnapshotIndexSchema;
    if (!schema || !schema->is_string() || (!far_schema && *schema != kSnapshotIndexSchema)) {
        error = "unsupported snapshot schema";
        return false;
    }
    const nlohmann::json* generation = Field(root, "generation");
    const nlohmann::json* tick = Field(root, "tick");
    const nlohmann::json* txn_id = Field(root, "txn_id");
    if (!generation || !generation->is_number_unsigned() || generation->get<std::uint64_t>() < 1 ||
        !tick || !tick->is_number_unsigned() || !txn_id || !txn_id->is_number_unsigned()) {
        error = "snapshot header fields invalid";
        return false;
    }
    SnapshotIndex index;
    index.generation = generation->get<std::uint64_t>();
    index.tick = tick->get<std::uint64_t>();
    index.txn_id = txn_id->get<std::uint64_t>();

    const nlohmann::json* anchors = Field(root, "anchors");
    if (!anchors || !anchors->is_array()) {
        error = "snapshot anchors invalid";
        return false;
    }
    for (const nlohmann::json& anchor : *anchors) {
        if (!anchor.is_array() || anchor.size() != 3 || !anchor[0].is_number() ||
            !anchor[1].is_number() || !anchor[2].is_number()) {
            error = "snapshot anchor invalid";
            return false;
        }
        for (const auto& component : anchor) {
            const auto number = component.get<double>();
            if (!std::isfinite(number) || std::abs(number) > std::numeric_limits<float>::max()) {
                error = "snapshot anchor outside float range";
                return false;
            }
        }
        index.anchors.push_back(
            {anchor[0].get<float>(), anchor[1].get<float>(), anchor[2].get<float>()});
    }

    const nlohmann::json* members = Field(root, "members");
    if (!members || !members->is_array() || members->size() > kMaxSnapshotMembers) {
        error = "snapshot members invalid";
        return false;
    }
    index.members.reserve(members->size());
    for (const nlohmann::json& item : *members) {
        const nlohmann::json* path = Field(item, "path");
        const nlohmann::json* cls = Field(item, "class");
        const nlohmann::json* state = Field(item, "state");
        const nlohmann::json* member_bytes = Field(item, "bytes");
        const nlohmann::json* fnv = Field(item, "fnv64");
        const nlohmann::json* member_generation = Field(item, "generation");
        if (!path || !path->is_string() || !cls || !cls->is_string() || !state ||
            !state->is_string() || !member_bytes || !member_bytes->is_number_unsigned() || !fnv ||
            !fnv->is_string() || !member_generation || !member_generation->is_number_unsigned()) {
            error = "snapshot member fields invalid";
            return false;
        }
        SnapshotMember member;
        member.path = path->get<std::string>();
        if (!member_path_allowed(member.path)) {
            error = "snapshot member path not allowed";
            return false;
        }
        if (!index.members.empty() && member.path <= index.members.back().path) {
            error = "snapshot members not sorted or duplicated";
            return false;
        }
        const std::string class_name = cls->get<std::string>();
        if (class_name == "authoritative") {
            member.cls = MemberClass::Authoritative;
        } else if (class_name == "derived") {
            member.cls = MemberClass::Derived;
        } else {
            error = "snapshot member class invalid";
            return false;
        }
        const std::string state_name = state->get<std::string>();
        if (state_name == "present") {
            member.present = true;
        } else if (state_name == "absent") {
            member.present = false;
        } else {
            error = "snapshot member state invalid";
            return false;
        }
        if (!ParseHex64(fnv->get<std::string>(), member.fnv64)) {
            error = "snapshot member digest invalid";
            return false;
        }
        member.bytes = member_bytes->get<std::uint64_t>();
        member.generation = member_generation->get<std::uint64_t>();
        if (member.path.starts_with("far/") &&
            (!far_schema || member.cls != MemberClass::Derived || !member.generation ||
             member.generation > index.generation || member.bytes > World::kFsv1MaxFileBytes)) {
            error = "invalid far overlay member";
            return false;
        }
        index.members.push_back(std::move(member));
    }
    out = std::move(index);
    return true;
}

bool read_snapshot_index(const fs::path& save_dir,
                         SnapshotIndex& out,
                         std::vector<std::string>* errors,
                         const std::stop_token& stop) {
    out = SnapshotIndex{};
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    const fs::path path = snapshot_index_path(save_dir);
    const SavedInputFile input(path);
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    if (input.missing())
        return true;
    std::string bytes;
    if (!input.read(bytes, kMaxSnapshotIndexBytes, stop)) {
        AddError(errors,
                 stop.stop_requested() ? "Saved-world validation cancelled."
                                       : "unreadable or oversized snapshot index");
        return false;
    }
    std::string error;
    if (!decode_snapshot_index(bytes, out, error)) {
        out = SnapshotIndex{};
        AddError(errors, "corrupt snapshot index: " + error);
        return false;
    }
    return true;
}

bool snapshot_index_exists(const fs::path& save_dir) {
    // An invalid present input is not a clean miss; the reader must refuse it.
    const SavedInputFile input(snapshot_index_path(save_dir));
    return !input.missing();
}

std::uint64_t fnv1a64_bytes(const void* data, std::size_t size) {
    return Fnv1aUpdate(kFnvOffset, data, size);
}

bool hash_file(const fs::path& path,
               std::uint64_t& bytes,
               std::uint64_t& fnv64,
               bool& exists,
               std::vector<std::string>* errors,
               const std::stop_token& stop) {
    bytes = 0;
    fnv64 = 0;
    exists = false;
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    const SavedInputFile input(path);
    if (stop.stop_requested()) {
        AddError(errors, "Saved-world validation cancelled.");
        return false;
    }
    if (input.missing())
        return true;
    std::uint64_t length = 0;
    if (!input.length(length) || length > kMaxUndoBytes) {
        AddError(errors,
                 "unreadable or oversized snapshot member: " +
                     Filesystem::GenericUtf8PathString(path));
        return false;
    }
    // Fixed storage; work is bounded by the admitted encoded member length.
    std::array<char, kHashBlockBytes> block{};
    fnv64 = kFnvOffset;
    while (bytes < length) {
        const auto count =
            static_cast<std::size_t>(std::min<std::uint64_t>(block.size(), length - bytes));
        if (!input.read_exact(block.data(), count, stop)) {
            AddError(errors, "partial snapshot member read");
            return false;
        }
        fnv64 = Fnv1aUpdate(fnv64, block.data(), count);
        bytes += count;
    }
    if (!input.at_end(stop)) {
        AddError(errors, "snapshot member changed while reading");
        return false;
    }
    exists = true;
    return true;
}

bool journal_pending(const fs::path& save_dir) {
    std::error_code ec;
    const auto status = PublicationFilesystem::symlink_status(journal_directory(save_dir), ec);
    if (ec != std::errc::no_such_file_or_directory && (ec || PublicationFilesystem::exists(status)))
        return true;
    ec.clear();
    auto iterator = PublicationFilesystem::DirectoryEntries(save_dir, ec);
    if (ec == std::errc::no_such_file_or_directory)
        return false;
    if (ec)
        return true;
    std::size_t inspected = 0;
    for (const PublicationFilesystem::DirectoryIterator end; iterator != end;
         iterator.increment(ec)) {
        if (ec || inspected++ == kMaxSnapshotMembers ||
            IsReceiptCarrierName(Filesystem::GenericUtf8PathString(iterator->path().filename())))
            return true;
    }
    return bool(ec);
}

RecoveryOutcome recover_pending_journal(const fs::path& save_dir,
                                        std::vector<std::string>* errors) {
    const WorldSaveService::SaveOwnership ownership;
    const detail::SnapshotWriteOwnership snapshot;
    const auto previous_errors = errors ? errors->size() : 0;
    const auto fail = [&] {
        if (errors && errors->size() == previous_errors)
            AddError(errors, "snapshot recovery refused without completing recorded ownership");
        return RecoveryOutcome::Failed;
    };
    try {
        if (const char* error = PublicationFilesystem::SaveVolumeError(save_dir)) {
            AddError(errors, error);
            return fail();
        }
        bool admission_blocked = false;
        if (!RecoverReceiptCarriers(save_dir, errors, admission_blocked)) {
            AddError(errors, "snapshot receipt recovery refused");
            return fail();
        }
        if (admission_blocked)
            return RecoveryOutcome::RetainedIncomplete;
        const fs::path journal = journal_directory(save_dir);
        std::error_code ec;
        const auto journal_status = PublicationFilesystem::symlink_status(journal, ec);
        if (ec == std::errc::no_such_file_or_directory)
            ec.clear();
        const bool journal_exists = PublicationFilesystem::exists(journal_status);
        if (journal_exists && (!PublicationFilesystem::is_directory(journal_status) ||
                               PublicationFilesystem::is_symlink(journal_status))) {
            AddError(errors, "invalid snapshot journal directory");
            return fail();
        }
        if (ec) {
            AddError(errors,
                     "cannot stat snapshot journal: " + Filesystem::GenericUtf8PathString(journal));
            return fail();
        }
        if (!journal_exists) {
            // Unknown files in the strict inventory require refusal, never speculative cleanup.
            if (snapshot_index_exists(save_dir) && !ValidateTemporaryInventory(save_dir)) {
                AddError(errors,
                         "unknown temporary artifact under " +
                             Filesystem::GenericUtf8PathString(save_dir));
                return fail();
            }
            return RecoveryOutcome::NothingToDo;
        }
        if (!ValidateTemporaryInventory(save_dir)) {
            AddError(errors, "unknown temporary artifact in snapshot inventory");
            return fail();
        }
        const fs::path txn_path = journal / "txn.json";
        std::string bytes;
        ArtifactIdentity control{};
        bool missing = false;
        {
            const SavedInputFile transaction_input(txn_path);
            missing = transaction_input.missing();
            if (!missing && (!transaction_input.identity(control) ||
                             !transaction_input.read(bytes, kMaxSnapshotIndexBytes))) {
                AddError(errors, "unreadable or oversized snapshot journal");
                return fail();
            }
        } // Close the handle and release its stripe before recovery publishes or removes files.
        if (missing) {
            // Cleanup can be interrupted between moving the control file into
            // its recorded private slot and unlinking it. Restore that same object
            // before replay; no undo payload is needed for already restored members.
            JournalDocument retiring;
            std::string parse_error;
            {
                const SavedInputFile staged(journal / "undo/cleanup.txn.json");
                if (!staged.missing()) {
                    if (!staged.identity(control) || !staged.read(bytes, kMaxSnapshotIndexBytes) ||
                        !ParseJournal(bytes, retiring, parse_error) ||
                        !MatchesIdentity(journal, retiring.journal_identity, true) ||
                        !MatchesIdentity(
                            journal / "undo", retiring.undo_directory_identity, true)) {
                        AddError(errors, "invalid retiring snapshot journal");
                        return fail();
                    }
                    missing = false;
                }
            }
            if (!missing) {
                std::map<fs::path, ArtifactIdentity> inventory;
                if (!JournalInventory(save_dir, retiring, control, inventory, errors))
                    return fail();
                const auto slot =
                    CleanupStage(save_dir, retiring.undo_directory_identity, txn_path);
                if (!WorldSaveService::publish_restoration(
                        slot.directory / slot.name, txn_path, {}, control, errors, &slot))
                    return fail();
            }
        }
        if (missing) {
            // Only empty, bound containers are recognizable without a control record.
            // Unknown leaves are never debris that recovery may speculate about.
            ArtifactIdentity journal_identity{}, undo_identity{};
            bool absent = false;
            if (!WorldSaveService::artifact_identity(journal, journal_identity, absent, true) ||
                absent)
                return fail();
            const auto undo = journal / "undo";
            if (!WorldSaveService::artifact_identity(undo, undo_identity, absent, true))
                return fail();
            for (const auto& child : PublicationFilesystem::DirectoryEntries(journal)) {
                const auto child_path = PublicationFilesystem::EntryPath(journal, child);
                if (child_path != undo || absent || !PublicationFilesystem::is_empty(undo)) {
                    AddError(errors, "unknown snapshot journal artifact without control record");
                    return fail();
                }
            }
            const BoundPublicationStage undo_slot{.directory = journal,
                                                  .name = "undo",
                                                  .directory_identity = journal_identity,
                                                  .report = &report_snapshot_step};
            if ((!absent && !WorldSaveService::remove_owned_entry(
                                undo, undo_identity, errors, true, &undo_slot)) ||
                !WorldSaveService::remove_owned_entry(journal, journal_identity, errors, true))
                return fail();
            return RecoveryOutcome::DiscardedStale;
        }
        JournalDocument document;
        std::string error;
        if (!ParseRecoveryJournal(bytes, document, error)) {
            AddError(errors, "corrupt snapshot journal: " + error);
            return fail();
        }
        // Validate the applicable ownership and snapshot checks before discarding evidence.
        // Truncation preserves the control identity and must precede every recovery append.
        const auto discard_torn_batch = [&] {
            if (document.torn_batch_offset == 0)
                return true;
            // Detach any neutral initial-header aliases before modifying their inode.
            // Verify the complete admitted bytes first, including the unpublished suffix.
            if (!DetachInitialControl(save_dir, document, bytes, control, errors) ||
                !WorldSaveService::truncate_journal_tail(
                    txn_path, control, bytes.size(), document.torn_batch_offset, errors))
                return false;
            // Keep subsequent identity/byte checks bound to our own successful truncation,
            // rather than re-admitting whatever bytes might now be found at the path.
            bytes.resize(document.torn_batch_offset);
            return true;
        };
        // Journals without a torn tail keep their existing checks, including legacy ones.
        const bool torn = document.torn_batch_offset != 0;
        if (document.cleanup) {
            if (torn) {
                std::map<fs::path, ArtifactIdentity> inventory;
                if (!JournalInventory(save_dir, document, control, inventory, errors, true))
                    return fail();
                if (document.control_identity != control ||
                    !MatchesIdentity(save_dir, document.root_identity, true)) {
                    AddError(errors, "snapshot receipt carrier ownership changed");
                    return fail();
                }
                if (!discard_torn_batch())
                    return fail();
            }
            return FinishJournal(save_dir, document, control, errors)
                       ? RecoveryOutcome::DiscardedStale
                       : fail();
        }
        SnapshotIndex committed;
        if (!read_snapshot_index(save_dir, committed, errors)) {
            return fail();
        }
        // Exclusive publication can be interrupted after retiring the old index and before
        // installing the new one. The journal's protected index is the undo authority then.
        const bool retired_index =
            committed.generation == 0 &&
            std::any_of(document.entries.begin(), document.entries.end(), [](const auto& entry) {
                return entry.path == kSnapshotIndexRelativePath && entry.action == "replace";
            });
        if (retired_index && !VerifyRetiredIndexUndo(save_dir, document, errors))
            return fail();
        if (!retired_index && committed.generation != document.base_generation &&
            committed.generation != document.new_generation) {
            AddError(errors, "journal does not belong to committed snapshot generation");
            return fail();
        }
        if (committed.generation == document.base_generation &&
            committed.txn_id != document.txn_id - 1) {
            AddError(errors, "journal does not follow committed transaction");
            return fail();
        }
        if (committed.generation == document.new_generation &&
            committed.txn_id != document.txn_id) {
            AddError(errors, "journal does not belong to committed transaction");
            return fail();
        }
        if (torn) {
            std::map<fs::path, ArtifactIdentity> checked;
            if (!JournalInventory(save_dir, document, control, checked, errors) ||
                !discard_torn_batch())
                return fail();
        }
        if (committed.generation != 0 && committed.generation == document.new_generation) {
            // The commit point was reached; only the cleanup is left.
            return FinishJournal(save_dir, document, control, errors)
                       ? RecoveryOutcome::DiscardedStale
                       : fail();
        }
        std::map<fs::path, ArtifactIdentity> inventory;
        if (!JournalInventory(save_dir, document, control, inventory, errors))
            return fail();
        if (!DetachInitialControl(save_dir, document, bytes, control, errors))
            return fail();
        if (!RollbackEntries(save_dir, document, control, errors)) {
            return fail();
        }
        return FinishJournal(save_dir, document, control, errors) ? RecoveryOutcome::RolledBack
                                                                  : fail();
    } catch (const std::exception& ex) {
        AddError(errors, std::string("snapshot recovery failed: ") + ex.what());
        return fail();
    }
}

void set_snapshot_step_hook_for_testing(SnapshotStepHook hook) {
    StepHook() = hook;
}

void report_snapshot_step(const char* step, const fs::path& path) {
    if (SnapshotStepHook hook = StepHook()) {
        // Receipt relocation is a control-file disk transition, like the
        // initial journal publication. Keep it in the exhaustive disk walk;
        // member-publication walks count only logical payload boundaries.
        const std::string_view event(step);
        if ((event == "before-replace" || event == "after-replace" ||
             event == "publication-quarantined" || event == "retirement-quarantined") &&
            IsReceiptCarrierName(Filesystem::GenericUtf8PathString(path.filename()))) {
            if (event == "before-replace")
                step = "crash-receipt-before-publication";
            else if (event == "after-replace")
                step = "crash-receipt-after-publication";
            else if (event == "publication-quarantined")
                step = "crash-receipt-publication-quarantined";
            else
                step = "crash-receipt-retirement-quarantined";
        }
        invalidate_snapshot_observations();
        hook(step, path);
    }
}

std::uint64_t snapshot_observation_revision() {
    return ObservationRevision().load(std::memory_order_relaxed);
}

void invalidate_snapshot_observations() {
    ObservationRevision().fetch_add(1, std::memory_order_relaxed);
}

SaveTransaction::SaveTransaction(std::filesystem::path save_dir,
                                 std::uint64_t tick,
                                 std::vector<std::array<float, 3>> anchors,
                                 MemberDigestFn digest_fn,
                                 CreatedWorldArtifacts* artifacts)
    : m_save_dir(std::move(save_dir))
    , m_tick(tick)
    , m_anchors(std::move(anchors))
    , m_digest_fn(digest_fn)
    , m_digest_validation_started_at_ns(WrittenDigestNowNs())
    , m_artifacts(artifacts) {
    if (ActiveTransaction() == nullptr) {
        ActiveTransaction() = this;
        m_registered = true;
    }
}

SaveTransaction::~SaveTransaction() {
    if (m_state == State::Open || m_state == State::Committing) {
        try {
            abort(nullptr);
        } catch (...) {
            // Best-effort rollback must not throw during unwinding; always release registration.
        }
    }
    release_registration();
}

void SaveTransaction::release_registration() noexcept {
    m_written_digests.clear();
    if (m_registered && ActiveTransaction() == this)
        ActiveTransaction() = nullptr;
    m_registered = false;
}

bool detail::CurrentThreadOwnsSaveTransaction() {
    return ActiveTransaction() != nullptr;
}

SaveTransaction* SaveTransaction::active_for(const fs::path& save_dir) {
    SaveTransaction* active = ActiveTransaction();
    if (active == nullptr || active->m_state != State::Open) {
        return nullptr;
    }
    return SamePath(active->m_save_dir, save_dir) ? active : nullptr;
}

bool SaveTransaction::begin(std::vector<std::string>* errors) {
    if (m_state != State::Idle) {
        AddError(errors, "save transaction already begun");
        return false;
    }
    // Publication hooks consult the thread's active slot; a transaction that does not
    // own it would journal nothing while another transaction's journal is consulted.
    if (!m_registered && ActiveTransaction() == nullptr) {
        ActiveTransaction() = this;
        m_registered = true;
    }
    if (!m_registered) {
        AddError(errors, "another save transaction is active on this thread");
        return false;
    }
    try {
        // Registry inventories and journal-relative names must use one spelling,
        // including relative roots and Windows short-name ancestors.
        m_save_dir = Filesystem::WeaklyCanonicalPath(m_save_dir);
        auto ownership = std::make_unique<TransactionOwnership>(m_save_dir);
        const auto recovery = recover_pending_journal(m_save_dir, errors);
        if (recovery == RecoveryOutcome::Failed ||
            recovery == RecoveryOutcome::RetainedIncomplete) {
            if (recovery == RecoveryOutcome::RetainedIncomplete)
                AddError(errors, "incomplete namespace receipts retain transaction admission");
            release_registration();
            return false;
        }
        if (!read_snapshot_index(m_save_dir, m_previous, errors)) {
            release_registration();
            return false;
        }
        if (m_previous.generation == std::numeric_limits<std::uint64_t>::max() ||
            m_previous.txn_id == std::numeric_limits<std::uint64_t>::max()) {
            AddError(errors, "snapshot generation identity exhausted");
            release_registration();
            return false;
        }
        if (m_digest_fn == &WorldSaveService::member_digest &&
            std::any_of(m_previous.members.begin(),
                        m_previous.members.end(),
                        [](const SnapshotMember& member) {
                            return member.path == WorldSaveService::kPlantPath ||
                                   member.path == WorldSaveService::kRetiredPlantPath ||
                                   member.path == "chunks/region/world-manifest.json";
                        }) &&
            !WorldSaveService::read_plant_cursor(m_save_dir, m_plantCursor, errors)) {
            release_registration();
            return false;
        }
        m_new_generation = m_previous.generation + 1;
        m_txn_id = m_previous.txn_id + 1;
        // From here on, even a directory-create/flush failure needs journal cleanup.
        m_ownership = std::move(ownership);
        m_state = State::Open;
        std::error_code ec;
        PublicationFilesystem::create_directories(m_save_dir, ec);
        const auto create_bound_directory =
            [&](const fs::path& path, ArtifactIdentity& identity, const char* event) {
                bool missing = false;
                if (!PublicationFilesystem::create_directory(path, ec) ||
                    !WorldSaveService::artifact_identity(path, identity, missing, true) || missing)
                    return false;
                report_snapshot_step(event, path);
                return true;
            };
        const auto journal = journal_directory(m_save_dir);
        if (ec || !create_bound_directory(journal, m_journal_identity, "crash-journal-created") ||
            !create_bound_directory(
                journal / "undo", m_undo_directory_identity, "crash-undo-created")) {
            AddError(errors,
                     "cannot create and bind snapshot journal: " +
                         Filesystem::GenericUtf8PathString(m_save_dir));
            abort(errors);
            return false;
        }
        if (!WorldSaveService::durable_flush_directory(journal, errors)) {
            abort(errors);
            return false;
        }
        if (!WorldSaveService::durable_flush_directory(m_save_dir, errors)) {
            abort(errors);
            return false;
        }
        if (!write_journal(errors)) {
            abort(errors);
            return false;
        }
        // A fixed reserve is released before rollback, even if other work consumes the
        // remaining process descriptors. Member protection itself retains no handles.
        {
            const SavedInputFile control(journal_directory(m_save_dir) / "txn.json");
            for (auto& handle : m_rollback_handles) {
                handle = control.retain_identity();
                if (!handle) {
                    AddError(errors, "cannot reserve snapshot rollback handles");
                    throw std::runtime_error("cannot reserve snapshot rollback handles");
                }
            }
        }
        report_snapshot_step("journal-published", journal_directory(m_save_dir) / "txn.json");
        return true;
    } catch (const std::exception& ex) {
        AddError(errors, std::string("cannot begin snapshot transaction: ") + ex.what());
        abort(errors);
        release_registration();
        return false;
    }
}

bool SaveTransaction::record_publication(const fs::path& destination,
                                         const fs::path& incoming,
                                         std::vector<std::string>* errors) {
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return true;
    if (!transaction->m_protection_complete) {
        AddError(errors, "save transaction is not open");
        return false;
    }
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, destination, relative)) {
        AddError(errors, "snapshot publication path escapes transaction root");
        return false;
    }
    const auto position = transaction->m_entry_indices.find(relative);
    if (position == transaction->m_entry_indices.end()) {
        const bool control =
            !member_path_allowed(relative) && relative != kSnapshotIndexRelativePath;
        if (!control)
            AddError(errors, "snapshot publication member is not protected: " + relative);
        return control;
    }
    auto* entry = &transaction->m_entries[position->second];
    if (!check_publication_target(destination, errors))
        return false;
    transaction->m_written_digests.erase(relative);
    // Failed retries must preserve the installed stamp even when its native identity was reused.
    ArtifactIdentity installed{};
    bool missing = false;
    if (!WorldSaveService::artifact_identity(destination, installed, missing))
        return false;
    if (missing)
        entry->installed_version = {};
    else if (installed == entry->incoming_identity)
        entry->installed_version = entry->incoming_version;
    else if (installed != entry->installed_identity && installed == entry->previous_identity)
        entry->installed_version = entry->previous_version;
    if (!missing)
        entry->installed_identity = installed;
    entry->incoming_identity = {};
    entry->incoming_temporary.clear();
    if (!incoming.empty() &&
        !RelativePublicationPath(transaction->m_save_dir, incoming, entry->incoming_temporary)) {
        AddError(errors, "snapshot incoming path escapes transaction root");
        return false;
    }
    entry->incoming_version = {};
    if (!incoming.empty()) {
        const SavedInputFile input(incoming);
        if (!input.identity(entry->incoming_identity) || !input.version(entry->incoming_version))
            return false;
    }
    transaction->m_changed_entries.push_back(position->second);
    return true;
}

bool SaveTransaction::prepare_publication(const fs::path& destination,
                                          const fs::path& incoming,
                                          std::vector<std::string>* errors) {
    if (!record_publication(destination, incoming, errors))
        return false;
    auto* transaction = ActiveTransaction();
    return !transaction ||
           (transaction->m_state != State::Open && transaction->m_state != State::Committing) ||
           transaction->write_journal(errors);
}

bool SaveTransaction::prepare_publications(std::span<const Publication> publications,
                                           std::vector<std::string>* errors) {
    if (publications.size() > kMaxSnapshotMembers) {
        AddError(errors, "snapshot member count limit");
        return false;
    }
    if (publications.empty())
        return true;
    std::set<fs::path> destinations; // At most kMaxSnapshotMembers paths.
    for (const auto& publication : publications) {
        if (!destinations.insert(publication.destination.lexically_normal()).second) {
            AddError(errors, "duplicate snapshot publication member");
            return false;
        }
    }
    for (const auto& publication : publications) {
        if (!record_publication(publication.destination, publication.incoming, errors))
            return false;
    }
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return true;
    if (!transaction->write_journal(errors))
        return false;
#if defined(_WIN32)
    // File receipts qualify namespace retirement on Windows. Prepare every
    // binding before removing any occupant, then advance each receipt phase as
    // a group. The later single-member install observes already-completed slots.
    if (!transaction->m_journal_state)
        return true; // A batch containing only control writes records no members.
    auto& state = *transaction->m_journal_state;
    auto& document = state.document;
    document.append_reserve = transaction->m_rollback_reserve;
    state.valid = false;
    const RemovalJournalVerification verification(
        transaction->m_save_dir, document, transaction->m_control_identity);
    std::map<std::string, RetirementReceipt> candidates;
    std::vector<std::pair<fs::path, BoundPublicationStage>> retirements;
    for (const auto& publication : publications) {
        std::string relative;
        if (!RelativePublicationPath(transaction->m_save_dir, publication.destination, relative))
            return false;
        const auto position = transaction->m_entry_indices.find(relative);
        if (position == transaction->m_entry_indices.end())
            continue; // Control writes are outside member coordination.
        const auto& entry = transaction->m_entries[position->second];
        if (!transaction->check_member_version(entry, errors))
            return false;
        if (entry.installed_identity == ArtifactIdentity{})
            continue;
        ArtifactIdentity actual{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(publication.destination, actual, missing) ||
            (!missing && actual != entry.installed_identity))
            return false;
        if (missing)
            continue; // Retry completion remains with the ordinary recorded path.
        const auto stage = JournalStage(transaction->m_save_dir,
                                        document.undo_directory_identity,
                                        "retired",
                                        publication.destination);
        const auto name = Filesystem::GenericUtf8PathString(
            (stage.directory / stage.name).lexically_relative(transaction->m_save_dir));
        candidates.emplace(name,
                           RetirementReceipt{.path = name,
                                             .completion = {.identity = entry.installed_identity},
                                             .source_path = publication.destination});
        retirements.emplace_back(publication.destination, stage);
    }
    if (!PrepareReceipts(transaction->m_save_dir,
                         document,
                         candidates,
                         transaction->m_control_identity,
                         errors,
                         true))
        return false;
    std::vector<ReceiptRemoval> removals;
    removals.reserve(retirements.size()); // Bounded by the admitted member count.
    for (const auto& [destination, stage] : retirements) {
        const auto name = Filesystem::GenericUtf8PathString(
            (stage.directory / stage.name).lexically_relative(transaction->m_save_dir));
        auto& receipt = ReceiptFor(document, name);
        if (!verification.verify(errors) ||
            !WorldSaveService::remove_owned_entry(destination,
                                                  receipt.completion.identity,
                                                  errors,
                                                  false,
                                                  &stage,
                                                  &receipt.completion.stable_volume))
            return false;
        removals.push_back(ReceiptRemovalFor(transaction->m_save_dir, document, receipt, &stage));
    }
    if (CompleteReceipts(transaction->m_save_dir,
                         document,
                         removals,
                         transaction->m_control_identity,
                         errors,
                         &verification) == detail::NamespaceRetirementOutcome::Failed ||
        !verification.verify(errors))
        return false;
    state.valid = true;
#endif
    return true;
}

bool SaveTransaction::publication_identity(const fs::path& destination,
                                           std::array<std::uint64_t, 3>& expected,
                                           std::array<std::uint64_t, 3>& incoming) {
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return false;
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, destination, relative))
        return false;
    const auto entry = transaction->m_entry_indices.find(relative);
    if (entry == transaction->m_entry_indices.end())
        return false;
    expected = transaction->m_entries[entry->second].installed_identity;
    incoming = transaction->m_entries[entry->second].incoming_identity;
    return true;
}

bool SaveTransaction::publication_stages(const fs::path& destination,
                                         BoundPublicationStage& source,
                                         BoundPublicationStage& retired) {
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return false;
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, destination, relative) ||
        !transaction->m_entry_indices.contains(relative))
        return false;
    source = JournalStage(
        transaction->m_save_dir, transaction->m_undo_directory_identity, "incoming", destination);
    retired = JournalStage(
        transaction->m_save_dir, transaction->m_undo_directory_identity, "retired", destination);
    return true;
}

std::optional<bool> SaveTransaction::complete_owned_removal(const fs::path& path,
                                                            std::vector<std::string>* errors,
                                                            bool publication) {
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return std::nullopt;
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, path, relative))
        return publication ? std::nullopt : std::optional<bool>{false};
    const auto owned_path = transaction->m_save_dir / relative;
    const auto position = transaction->m_entry_indices.find(relative);
    if (publication && position == transaction->m_entry_indices.end())
        return std::nullopt;
    if (!transaction->read_live_journal(errors))
        return false;
    auto& state = *transaction->m_journal_state;
    auto& document = state.document;
    state.valid = false; // Any interrupted completion must reload its durable prefix.
    const RemovalJournalVerification verification(
        transaction->m_save_dir, document, transaction->m_control_identity);
    const auto error_begin = errors ? errors->size() : 0u;
    document.append_reserve = transaction->m_rollback_reserve;
    const auto complete = [&]() -> bool {
        if (!publication) {
            std::map<fs::path, ArtifactIdentity> inventory;
            if (!JournalInventory(transaction->m_save_dir,
                                  document,
                                  transaction->m_control_identity,
                                  inventory,
                                  errors,
                                  false,
                                  false,
                                  &state.inventory_entries))
                return false;
            const auto found = inventory.find(owned_path);
            if (found == inventory.end()) {
                AddError(errors, "staging outside recorded snapshot inventory");
                return false;
            }
            const auto slot =
                CleanupStage(transaction->m_save_dir, document.undo_directory_identity, owned_path);
            return CompleteRemoval(transaction->m_save_dir,
                                   document,
                                   owned_path,
                                   found->second,
                                   transaction->m_control_identity,
                                   errors,
                                   false,
                                   &slot,
                                   &verification);
        }
        // Forward publication consumes only this protected member and its bound
        // slots. Recheck those identities at use; the closed inventory is checked
        // on a journal reload and before staging cleanup, rollback or retirement.
        const auto recorded = document.entry_indices.find(relative);
        if (recorded == document.entry_indices.end()) {
            AddError(errors, "protected member missing from live snapshot journal");
            return false;
        }
        JournalDocument member_document;
        member_document.journal_identity = document.journal_identity;
        member_document.undo_directory_identity = document.undo_directory_identity;
        member_document.entries.push_back(document.entries[recorded->second]);
        // One entry contributes at most twelve file/cleanup slots plus the two
        // control names. Reuse the full inventory's identity checks, without
        // enumerating unrelated members or journal children on each publication.
        std::map<fs::path, ArtifactIdentity> member_files;
        if (!JournalInventory(transaction->m_save_dir,
                              member_document,
                              transaction->m_control_identity,
                              member_files,
                              errors,
                              false,
                              false,
                              &state.inventory_entries,
                              false))
            return false;
        const auto& entry = transaction->m_entries[position->second];
        const auto identity = entry.installed_identity;
        if (!transaction->check_member_version(entry, errors))
            return false;
        const auto stage = JournalStage(
            transaction->m_save_dir, document.undo_directory_identity, "retired", path);
        if (identity == ArtifactIdentity{}) {
            // No object has ever been installed. POSIX still repeats its barrier;
            // Windows records the already-absent create using the existing protocol.
#if defined(_WIN32)
            if (!PrepareReceipt(transaction->m_save_dir,
                                document,
                                owned_path,
                                document.journal_identity,
                                false,
                                transaction->m_control_identity,
                                errors,
                                true))
                return false;
            return CompleteReceipt(transaction->m_save_dir,
                                   document,
                                   ReceiptFor(document, relative),
                                   transaction->m_control_identity,
                                   nullptr,
                                   errors,
                                   &verification) != detail::NamespaceRetirementOutcome::Failed;
#else
            if (!verification.verify(errors))
                return false;
            // A protected create can still be absent beneath never-created chunk
            // directories. Persist the nearest existing ancestor, as rollback and
            // receipt completion do, without creating empty payload directories.
            return WorldSaveService::durable_flush_directory(
                NearestExistingDirectory(owned_path.parent_path()), errors);
#endif
        }
        // Publication reuses a private slot, never the destination's receipt name:
        // a later publication may install a different identity at the destination.
        const auto retired = stage.directory / stage.name;
        const auto retired_name =
            Filesystem::GenericUtf8PathString(retired.lexically_relative(transaction->m_save_dir));
        ArtifactIdentity actual{};
        bool missing = false;
        if (!WorldSaveService::artifact_identity(owned_path, actual, missing) ||
            (!missing && actual != identity))
            return false;
        // A fresh occupant starts another generation even when its native identity
        // equals a historical one. An absent retry keeps the existing generation.
        if ((kNeedsFileReceipts || HasReceipt(document, retired_name)) &&
            !PrepareReceipt(transaction->m_save_dir,
                            document,
                            retired,
                            identity,
                            false,
                            transaction->m_control_identity,
                            errors,
                            false,
                            !missing,
                            owned_path))
            return false;
        if (!missing && !verification.verify(errors))
            return false;
        const auto* stable_volume =
            HasReceipt(document, retired_name)
                ? &ReceiptFor(document, retired_name).completion.stable_volume
                : nullptr;
        if (!missing && !WorldSaveService::remove_owned_entry(
                            path, identity, errors, false, &stage, stable_volume)) {
            return false;
        }
        // Retained is usable for forward saves on unqualified filesystems, but
        // never for dependent rollback work (CompleteRemoval still requires Retired).
#if defined(_WIN32)
        const auto name =
            Filesystem::GenericUtf8PathString(retired.lexically_relative(transaction->m_save_dir));
        return CompleteReceipt(transaction->m_save_dir,
                               document,
                               ReceiptFor(document, name),
                               transaction->m_control_identity,
                               &stage,
                               errors,
                               &verification) != detail::NamespaceRetirementOutcome::Failed;
#else
        return CompleteRemoval(transaction->m_save_dir,
                               document,
                               retired,
                               identity,
                               transaction->m_control_identity,
                               errors,
                               false,
                               &stage,
                               &verification) &&
               WorldSaveService::durable_flush_directory(owned_path.parent_path(), errors);
#endif
    };
    const bool completed = complete() && verification.verify(errors);
    if (verification.failed()) {
        // Keep the original byte refusal without a receipt-completion wrapper.
        if (errors)
            errors->resize(error_begin + 1u);
    } else if (!completed) {
        // Inventory or a checked append may refuse before the removal check.
        // Preserve the byte-integrity refusal even when that earlier check fails.
        std::vector<std::string> verification_errors;
        if (!verification.verify(&verification_errors) && errors) {
            errors->resize(error_begin);
            errors->insert(errors->end(), verification_errors.begin(), verification_errors.end());
        }
    }
    state.valid = completed;
    return completed;
}

bool SaveTransaction::check_member_version(const Entry& entry,
                                           std::vector<std::string>* errors) const {
    SavedInputFile::Version current{};
    bool missing = false;
    const bool inspected =
        WorldSaveService::artifact_version(m_save_dir / entry.path, current, missing);
    if (inspected && missing)
        return true;
    if (!inspected || (!MatchesPublicationVersion(current, entry.previous_version) &&
                       !MatchesPublicationVersion(current, entry.installed_version) &&
                       !MatchesPublicationVersion(current, entry.incoming_version))) {
        AddError(errors, "snapshot publication occupant changed: " + entry.path);
        return false;
    }
    return true;
}

bool SaveTransaction::recovery_versions(const fs::path& destination,
                                        const ArtifactIdentity& control,
                                        std::array<SavedInputFile::Version, 3>& versions,
                                        std::vector<std::string>* errors) {
    const auto* transaction = ActiveTransaction();
    if (!transaction || transaction->m_control_identity != control ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return true;
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, destination, relative)) {
        AddError(errors, "snapshot recovery path escapes transaction root");
        return false;
    }
    const auto position = transaction->m_entry_indices.find(relative);
    if (position == transaction->m_entry_indices.end()) {
        AddError(errors, "snapshot recovery member is not protected: " + relative);
        return false;
    }
    const auto& entry = transaction->m_entries[position->second];
    versions = {entry.previous_version, entry.installed_version, entry.incoming_version};
    return true;
}

bool SaveTransaction::check_publication_target(const fs::path& destination,
                                               std::vector<std::string>* errors) {
    auto* transaction = ActiveTransaction();
    if (!transaction ||
        (transaction->m_state != State::Open && transaction->m_state != State::Committing))
        return true;
    if (!transaction->m_protection_complete) {
        AddError(errors, "save transaction is not open");
        return false;
    }
    std::string relative;
    if (!RelativePublicationPath(transaction->m_save_dir, destination, relative)) {
        AddError(errors, "snapshot publication path escapes transaction root");
        return false;
    }
    const auto position = transaction->m_entry_indices.find(relative);
    if (position == transaction->m_entry_indices.end()) {
        const bool control =
            !member_path_allowed(relative) && relative != kSnapshotIndexRelativePath;
        if (!control)
            AddError(errors, "snapshot publication member is not protected: " + relative);
        return control;
    }
    const auto* entry = &transaction->m_entries[position->second];
    if (!transaction->check_member_version(*entry, errors))
        return false;
    if (!entry->incoming_temporary.empty()) {
        SavedInputFile::Version incoming{};
        bool missing_incoming = false;
        if (!WorldSaveService::artifact_version(
                transaction->m_save_dir / entry->incoming_temporary, incoming, missing_incoming) ||
            (!missing_incoming && !MatchesPublicationVersion(incoming, entry->incoming_version))) {
            AddError(errors, "snapshot publication occupant changed: " + relative);
            return false;
        }
    }
    std::array<std::uint64_t, 3> current{};
    bool missing = false;
    if (!WorldSaveService::artifact_identity(destination, current, missing) ||
        (!missing && current != entry->previous_identity && current != entry->installed_identity &&
         current != entry->incoming_identity)) {
        AddError(errors, "snapshot publication occupant changed: " + relative);
        return false;
    }
    return true;
}

bool SaveTransaction::protect(const std::vector<std::string>& relative_paths,
                              std::vector<std::string>* errors) {
    if (m_state != State::Open || !m_protection_complete) {
        AddError(errors, "save transaction is not open");
        return false;
    }
    try {
        std::vector<std::string> todo;
        if (m_entries.empty()) {
            todo.emplace_back(kSnapshotIndexRelativePath);
        }
        todo.insert(todo.end(), relative_paths.begin(), relative_paths.end());

        const fs::path undo_directory = journal_directory(m_save_dir) / "undo";
        const auto first_added = m_entries.size();
        m_protection_complete = false;
        for (const std::string& rel : todo) {
            if (m_protected.contains(rel))
                continue;
            if (m_entries.size() == kMaxSnapshotMembers) {
                AddError(errors, "snapshot member count limit");
                return false;
            }
            if (rel != kSnapshotIndexRelativePath && !member_path_allowed(rel)) {
                AddError(errors, "path not allowed in snapshot transaction: " + rel);
                return false;
            }
            const fs::path destination = m_save_dir / rel;
            Entry entry;
            entry.path = rel;
            std::string previous;
            bool missing = false;
            {
                const SavedInputFile input(destination);
                missing = input.missing();
                if (!missing && (!input.identity(entry.previous_identity) ||
                                 !input.version(entry.previous_version) ||
                                 !input.read(previous,
                                             rel == SimulationPendingState::kMember
                                                 ? SimulationPendingState::kMaxFileBytes
                                                 : kMaxUndoBytes))) {
                    AddError(errors, "unreadable or oversized transaction member: " + rel);
                    return false;
                }
            } // An undo filename can share this reader's publication stripe.
            if (!missing) {
                const std::string undo_name = std::to_string(m_next_undo);
                fs::path temporary;
                if (!WorldSaveService::prepare_restoration(
                        m_save_dir / undo_name, previous, temporary, entry.undo_identity, errors))
                    return false;
                ++m_next_undo;
                entry.action = "replace";
                entry.prev_bytes = previous.size();
                entry.prev_fnv64 = fnv1a64_bytes(previous.data(), previous.size());
                entry.undo = "undo/" + undo_name;
                entry.undo_temporary =
                    Filesystem::GenericUtf8PathString(temporary.lexically_relative(m_save_dir));
            } else {
                entry.action = "create";
            }
            const auto index = m_entries.size();
            m_protected.insert(entry.path);
            m_entry_indices.emplace(entry.path, index);
            m_entries.push_back(std::move(entry));
            m_changed_entries.push_back(index);
        }
        if (m_entries.size() == first_added) {
            m_protection_complete = true;
            return true;
        }
        if (!write_journal(errors))
            return false;
        detail::DirectoryFlushBatch undo_flushes;
        for (auto index = first_added; index < m_entries.size(); ++index) {
            const auto& protected_entry = m_entries[index];
            const auto undo_stage =
                JournalStage(m_save_dir, m_undo_directory_identity, "undo", protected_entry.undo);
            if (!protected_entry.undo.empty() &&
                !WorldSaveService::publish_restoration(m_save_dir / protected_entry.undo_temporary,
                                                       journal_directory(m_save_dir) /
                                                           protected_entry.undo,
                                                       {},
                                                       protected_entry.undo_identity,
                                                       errors,
                                                       &undo_stage))
                return false;
        }
        if (!WorldSaveService::durable_flush_directory(undo_directory, errors)) {
            return false;
        }
        if (!undo_flushes.flush(errors) || !write_journal(errors)) {
            return false;
        }
        m_protection_complete = true;
        report_snapshot_step("journal-published", journal_directory(m_save_dir) / "txn.json");
        return true;
    } catch (const std::exception& ex) {
        AddError(errors, std::string("cannot protect snapshot members: ") + ex.what());
        return false;
    }
}

std::array<std::size_t, 2> SaveTransaction::journal_work() const {
    return m_journal_state
               ? std::array{m_journal_state->parsed_records, m_journal_state->inventory_entries}
               : std::array<std::size_t, 2>{};
}

std::size_t SaveTransaction::journal_byte_comparisons() const {
    return m_journal_state ? m_journal_state->document.byte_comparisons : 0u;
}

bool SaveTransaction::read_live_journal(std::vector<std::string>* errors) {
    if (!m_journal_state)
        m_journal_state = std::make_unique<JournalState>();
    auto& state = *m_journal_state;
    SavedInputFile::Version version{};
    {
        const SavedInputFile input(journal_directory(m_save_dir) / "txn.json");
        ArtifactIdentity identity{};
        if (!input.identity(identity) || identity != m_control_identity ||
            !input.version(version)) {
            state.valid = false;
            AddError(errors, "cannot inspect live snapshot journal");
            return false;
        }
        // The identity, size and high-resolution write/change times came from
        // this same open file. Unknown or changed versions require full replay.
        if (state.valid && version == state.document.version && state.document.cached_bytes)
            return true;
        std::string bytes, error;
        if (!input.read(bytes, kMaxSnapshotIndexBytes)) {
            state.valid = false;
            AddError(errors, "cannot read live snapshot journal bytes");
            return false;
        }
        SavedInputFile::Version after{};
        if (!input.version(after) || after != version) {
            state.valid = false;
            AddError(errors, "live snapshot journal changed while reading");
            return false;
        }
        state.valid = false;
        const auto byte_comparisons = state.document.byte_comparisons;
        const bool parsed = ParseJournal(bytes, state.document, error);
        state.document.byte_comparisons = byte_comparisons;
        if (!parsed || !state.document.current_schema || state.document.cleanup ||
            state.document.txn_id != m_txn_id ||
            state.document.base_generation != m_previous.generation ||
            state.document.new_generation != m_new_generation ||
            state.document.journal_identity != m_journal_identity ||
            state.document.undo_directory_identity != m_undo_directory_identity) {
            AddError(errors, "cannot read live snapshot journal: " + error);
            return false;
        }
        state.parsed_records += state.document.parsed_records;
        state.document.cached_bytes = std::move(bytes);
    }
    std::map<fs::path, ArtifactIdentity> inventory;
    if (!JournalInventory(m_save_dir,
                          state.document,
                          m_control_identity,
                          inventory,
                          errors,
                          false,
                          false,
                          &state.inventory_entries))
        return false;
    state.document.version = version;
    state.valid = true;
    return true;
}

bool SaveTransaction::write_journal(std::vector<std::string>* errors) {
    if (m_control_identity == std::array<std::uint64_t, 3>{}) {
        // Control name, its quarantine, and the two directories each need at
        // most five small completion records, plus the cleanup header.
        m_rollback_reserve = 32u * 1024u;
        const auto header = EncodeJournal(m_txn_id,
                                          m_previous.generation,
                                          m_new_generation,
                                          {},
                                          m_journal_identity,
                                          m_undo_directory_identity);
        if (!WorldSaveService::append_journal_record(journal_directory(m_save_dir) / "txn.json",
                                                     header,
                                                     m_control_identity,
                                                     errors,
                                                     m_rollback_reserve))
            return false;
    }
    std::string record; // Bounded by the existing 16 MiB control-stream limit.
    for (const auto index : m_changed_entries) {
        auto& entry = m_entries[index];
        JournalEntry copy;
        copy.path = entry.path;
        copy.action = entry.action;
        copy.prev_bytes = entry.prev_bytes;
        copy.prev_fnv64 = entry.prev_fnv64;
        copy.undo = entry.undo;
        copy.previous_identity = entry.previous_identity;
        copy.installed_identity = entry.installed_identity;
        copy.incoming_identity = entry.incoming_identity;
        copy.restored_identity = entry.restored_identity;
        copy.undo_identity = entry.undo_identity;
        copy.rollback_retired_identity = entry.rollback_retired_identity;
        copy.undo_temporary = entry.undo_temporary;
        copy.incoming_temporary = entry.incoming_temporary;
        copy.restored_temporary = entry.restored_temporary;
        const auto entry_record = EncodeJournal(m_txn_id,
                                                m_previous.generation,
                                                m_new_generation,
                                                {copy},
                                                m_journal_identity,
                                                m_undo_directory_identity);
        // Recovery appends at most retirement plus restoration for each member.
        // Reserve their largest encodings before admitting any forward mutation.
        copy.rollback_retired_identity.fill(std::numeric_limits<std::uint64_t>::max());
        copy.restored_identity.fill(std::numeric_limits<std::uint64_t>::max());
        copy.installed_identity.fill(std::numeric_limits<std::uint64_t>::max());
        copy.incoming_identity.fill(std::numeric_limits<std::uint64_t>::max());
        const auto maximum_counter = std::to_string(std::numeric_limits<std::uint64_t>::max());
        copy.restored_temporary =
            Filesystem::GenericUtf8PathString(fs::path(copy.path).filename()) + ".tmp." +
            maximum_counter + "." + maximum_counter;
        copy.incoming_temporary = copy.path + ".tmp." + maximum_counter + "." + maximum_counter;
        if (copy.path == "chunks/region/active-regions.arl")
            copy.incoming_temporary += ".0123456789abcdef0123456789abcdef";
        const auto rollback_entry_bytes = 2 * EncodeJournal(m_txn_id,
                                                            m_previous.generation,
                                                            m_new_generation,
                                                            {copy},
                                                            m_journal_identity,
                                                            m_undo_directory_identity)
                                                  .size();
        // At most sixteen member/temporary/quarantine names, five phase records
        // per name. Writer-generated names above bound the encoded path length;
        // 1024 bytes covers the fixed header, identities and JSON punctuation.
        const auto maximum_path_bytes =
            std::max(copy.incoming_temporary.size(), copy.restored_temporary.size()) + 64u;
        if (maximum_path_bytes > kMaxSnapshotIndexBytes / 80u - 1024u) {
            AddError(errors, "snapshot receipt reservation exceeds control byte limit");
            return false;
        }
        const auto receipt_bytes = kNeedsFileReceipts ? 80u * (1024u + maximum_path_bytes) : 0u;
        if (rollback_entry_bytes > kMaxSnapshotIndexBytes - receipt_bytes) {
            AddError(errors, "snapshot rollback reservation exceeds control byte limit");
            return false;
        }
        const auto rollback_bytes = rollback_entry_bytes + receipt_bytes;
        if (rollback_bytes > entry.rollback_reserve) {
            const auto additional = rollback_bytes - entry.rollback_reserve;
            if (additional > kMaxSnapshotIndexBytes - m_rollback_reserve) {
                AddError(errors, "snapshot journal rollback capacity exhausted");
                return false;
            }
            m_rollback_reserve += additional;
            entry.rollback_reserve = rollback_bytes;
        }
        if (entry_record.size() > kMaxSnapshotIndexBytes - record.size()) {
            AddError(errors, "snapshot journal append failed or exceeded control byte limit");
            return false;
        }
        record.append(entry_record);
    }
    if (record.empty())
        return true;
    auto append_reserve = m_rollback_reserve;
    if (!read_live_journal(errors))
        return false;
    auto& state = *m_journal_state;
    auto& document = state.document;
    if (!ReservePendingReceipts(document, append_reserve)) {
        AddError(errors, "cannot reserve pending snapshot completion records");
        return false;
    }
    if (record.size() > kMaxSnapshotIndexBytes - append_reserve) {
        AddError(errors, "snapshot journal append failed or exceeded control byte limit");
        return false;
    }
    state.valid = false;
    if (!WorldSaveService::append_journal_record(journal_directory(m_save_dir) / "txn.json",
                                                 record,
                                                 m_control_identity,
                                                 errors,
                                                 append_reserve,
                                                 nullptr,
                                                 &document.version,
                                                 document.cached_bytes ? &*document.cached_bytes
                                                                       : nullptr))
        return false;
    if (document.cached_bytes) {
        ++document.byte_comparisons;
        // Mirror truncation at the last complete line, including multi-record batches.
        document.cached_bytes->resize(document.cached_bytes->rfind('\n') + 1u);
        document.cached_bytes->append(record);
    }
    std::string error;
    if (!ApplyJournalRecords(record, document, error)) {
        AddError(errors, "cannot apply live snapshot journal record: " + error);
        return false;
    }
    state.parsed_records += m_changed_entries.size();
    state.valid = true;
    m_changed_entries.clear();
    return true;
}

void SaveTransaction::defer_until_commit(std::function<void()> action) {
    if (m_state != State::Open)
        throw std::logic_error("cannot defer acknowledgement on a closed save transaction");
    m_committed_actions.push_back(std::move(action));
}

namespace detail {
// Test seam (declared only in the test support header): shifts the digest clock,
// so racy and settled files are reproduced on any filesystem.
void set_written_digest_clock_offset_for_testing(std::int64_t nanoseconds) {
    WrittenDigestClockOffsetNs().store(nanoseconds, std::memory_order_release);
}
} // namespace detail

std::int64_t SaveTransaction::written_digest_validation_start() {
    return WrittenDigestNowNs();
}

void SaveTransaction::remember_written_digest(
    const fs::path& destination,
    const MemberDigest& digest,
    const std::array<std::uint64_t, 8>& version,
    std::int64_t validation_started,
    std::optional<std::uint64_t> publication_revision,
    std::shared_ptr<const detail::RegionWriteWatch> watch) {
    if (m_state != State::Open || m_digest_fn != &WorldSaveService::member_digest)
        return;
    std::string relative;
    if (!RelativePublicationPath(m_save_dir, destination, relative) ||
        !m_protected.contains(relative))
        return;
    // A newer write supersedes any earlier record, trusted or not.
    // Construction precedes every admitted byte validation/write, and the writer's own
    // start sample precedes its bytes. The earliest sample wins: a pause after validation
    // must not age a same-tick overwrite into a settled version, and a later or backward
    // clock sample may only tighten admission.
    const auto validation_started_at =
        std::min({m_digest_validation_started_at_ns, validation_started, WrittenDigestNowNs()});
    if (WrittenDigestIsRacy(version, validation_started_at) && (!watch || !publication_revision)) {
        m_written_digests.erase(relative);
        return;
    }
    m_written_digests.insert_or_assign(
        relative, WrittenDigest{digest, version, publication_revision, std::move(watch)});
}

bool SaveTransaction::commit(std::vector<std::string>* errors) {
    if (m_state != State::Open || !m_protection_complete) {
        AddError(errors, "save transaction is not open");
        return false;
    }
    try {
        // A chunk-only creator may publish its first manifest directly. It still
        // needs a roster before we enumerate and digest the initial generation.
        if (m_digest_fn == &WorldSaveService::member_digest && !was_indexed() &&
            !member_is_protected(WorldSaveService::kPlantPath) &&
            std::any_of(m_entries.begin(),
                        m_entries.end(),
                        [](const Entry& entry) {
                            return entry.action == "create" &&
                                   entry.path == "chunks/region/world-manifest.json";
                        }) &&
            !WorldSaveService::initialize_plant_member(*this, m_save_dir, errors, m_artifacts)) {
            abort(errors);
            return false;
        }
        SnapshotIndex next = m_previous;
        next.generation = m_new_generation;
        next.tick = m_tick;
        next.txn_id = m_txn_id;
        next.anchors = m_anchors;

        auto digest_member = [this, errors](const std::string& rel, MemberDigest& digest) {
            const auto written = m_written_digests.find(rel);
            if (written != m_written_digests.end()) {
                const auto& cached = written->second;
                SavedInputFile::Version version{};
                // Finish the metadata-only read before inspecting the watch and
                // revision, including any callbacks that ran on reader close.
                const bool inspected = SavedInputFile(m_save_dir / rel).version(version);
                if (inspected && version == cached.version &&
                    (!cached.publication_revision ||
                     cached.publication_revision == snapshot_observation_revision()) &&
                    (!cached.watch || cached.watch->unchanged())) {
                    digest = cached.digest;
                    return true;
                }
            }
            std::string error;
            if (m_digest_fn == nullptr || !m_digest_fn(m_save_dir, rel, digest, error)) {
                AddError(errors,
                         "cannot validate snapshot member " + rel +
                             (error.empty() ? std::string() : ": " + error));
                return false;
            }
            return true;
        };

        std::map<std::string, SnapshotMember> members;
        for (const SnapshotMember& member : m_previous.members) {
            members.emplace(member.path, member);
        }

        // Nothing writes between the baseline and entry passes of one commit, so an entry
        // the baseline already digested reuses that result.
        std::map<std::string, MemberDigest> baseline_digests;
        // A first ledger can enable a member ignored by the legacy baseline.
        // Compare original bytes with the old index and validate final bytes
        // against the installed siblings. A retained member is read just once.
        const std::string pending_path = SimulationPendingState::kMember;
        const auto pending = m_entry_indices.find(pending_path);
        const auto ledger = m_entry_indices.find("chunks/region/active-regions.arl");
        const bool ledger_change =
            ledger != m_entry_indices.end() &&
            (m_entries[ledger->second].action == "replace" ||
             !SavedInputFile(WorldSaveService::active_regions_path(m_save_dir)).missing());
        if (m_digest_fn == &WorldSaveService::member_digest &&
            (pending != m_entry_indices.end() || ledger_change ||
             m_entry_indices.contains(world::GroundObjectStore::kRelativePath))) {
            MemberDigest original;
            if (pending != m_entry_indices.end()) {
                const auto& entry = m_entries[pending->second];
                original = {entry.action == "replace", entry.prev_bytes, entry.prev_fnv64};
            } else {
                if (!digest_member(pending_path, original)) {
                    abort(errors);
                    return false;
                }
                baseline_digests.emplace(pending_path, original);
            }
            const auto prior = members.find(pending_path);
            const bool indexed = prior != members.end() && prior->second.present;
            if (original.present != indexed ||
                (indexed && (prior->second.bytes != original.bytes ||
                             prior->second.fnv64 != original.fnv64))) {
                AddError(errors, "inconsistent snapshot: " + pending_path);
                abort(errors);
                return false;
            }
        }
        if (m_previous.generation == 0) {
            // First indexing of this directory: enumerate the baseline members.
            std::vector<std::string> baseline = {
                "world_info.json",
                "aether_state.efs",
                "chunks/region/world-manifest.json",
                "chunks/region/plant-entities.json",
                "chunks/region/plant-identities.json",
                "chunks/region/creature-entities.json",
                "chunks/region/container-state.ctn",
                "chunks/region/trace-field.trc",
                "chunks/region/explored-areas.exa",
                "chunks/region/components.cmp",
                "chunks/region/ground-objects.json",
                "chunks/region/field-pages.fpg",
                "chunks/region/active-regions.arl",
            };
            std::error_code ec;
            auto it = PublicationFilesystem::DirectoryEntries(m_save_dir / "chunks" / "region", ec);
            const PublicationFilesystem::DirectoryIterator end;
            if (ec == std::errc::no_such_file_or_directory)
                ec.clear();
            std::size_t inspected = 0;
            // Count every entry, including ignored leaves, before extending the inventory.
            if (!ec) {
                for (; it != end; it.increment(ec)) {
                    if (ec) {
                        break;
                    }
                    if (inspected++ == kMaxSnapshotMembers) {
                        AddError(errors, "snapshot inventory count limit");
                        abort(errors);
                        return false;
                    }
                    const std::string rel =
                        "chunks/region/" + Filesystem::GenericUtf8PathString(it->path().filename());
                    if (member_path_allowed(rel)) {
                        baseline.push_back(rel);
                    }
                }
            }
            if (ec) {
                AddError(errors, "cannot enumerate complete snapshot inventory");
                abort(errors);
                return false;
            }
            for (const std::string& rel : baseline) {
                if (baseline_digests.contains(rel))
                    continue;
                MemberDigest digest;
                if (!digest_member(rel, digest)) {
                    abort(errors);
                    return false;
                }
                baseline_digests.insert_or_assign(rel, digest);
                if (!digest.present) {
                    continue;
                }
                SnapshotMember member;
                member.path = rel;
                member.cls = MemberClass::Authoritative;
                member.present = true;
                member.bytes = digest.bytes;
                member.fnv64 = digest.fnv64;
                member.generation = m_new_generation;
                members[rel] = std::move(member);
            }
        }

        for (const Entry& entry : m_entries) {
            if (entry.path == kSnapshotIndexRelativePath) {
                continue;
            }
            MemberDigest digest;
            if (const auto baseline = baseline_digests.find(entry.path);
                baseline != baseline_digests.end()) {
                digest = baseline->second;
            } else if (!digest_member(entry.path, digest)) {
                abort(errors);
                return false;
            }
            const bool known = members.count(entry.path) != 0;
            if (!digest.present && entry.action != "replace" && !known) {
                continue; // absent and never indexed: not recorded
            }
            if (known) {
                const auto& previous = members.at(entry.path);
                if (previous.present == digest.present &&
                    previous.bytes == (digest.present ? digest.bytes : 0) &&
                    previous.fnv64 == (digest.present ? digest.fnv64 : 0)) {
                    continue; // unchanged content retains its member generation (design.md D5)
                }
            }
            SnapshotMember member;
            member.path = entry.path;
            member.cls =
                entry.path.starts_with("far/") ? MemberClass::Derived : MemberClass::Authoritative;
            member.present = digest.present;
            member.bytes = digest.present ? digest.bytes : 0;
            member.fnv64 = digest.present ? digest.fnv64 : 0;
            member.generation = m_new_generation;
            members[entry.path] = std::move(member);
        }

        if (m_digest_fn == &WorldSaveService::member_digest &&
            (members.contains(WorldSaveService::kPlantPath) ||
             members.contains("chunks/region/world-manifest.json")) &&
            (!members.contains(WorldSaveService::kPlantPath) ||
             !members.at(WorldSaveService::kPlantPath).present ||
             members.contains(WorldSaveService::kRetiredPlantPath) ||
             !WorldSaveService::validate_plant_commit(m_save_dir, m_plantCursor, errors))) {
            AddError(errors, "Corrupt plant authority: unsupported or inconsistent v2 member.");
            abort(errors);
            return false;
        }
        if (members.size() > kMaxSnapshotMembers) {
            AddError(errors, "too many snapshot members");
            abort(errors);
            return false;
        }
        next.members.clear();
        next.members.reserve(members.size());
        for (auto& [path, member] : members) {
            next.members.push_back(std::move(member));
        }
        const std::string encoded = encode_snapshot_index(next);
        if (encoded.size() > kMaxSnapshotIndexBytes) {
            AddError(errors, "snapshot index exceeds size cap");
            abort(errors);
            return false;
        }

        m_state = State::Committing;
        const fs::path index_path = snapshot_index_path(m_save_dir);
        std::error_code directory_error;
        if (m_artifacts) {
            for (const auto& directory : {m_save_dir / "chunks", index_path.parent_path()}) {
                if (!PublicationFilesystem::exists(directory))
                    m_artifacts->create_directory(directory);
            }
        } else {
            PublicationFilesystem::create_directories(index_path.parent_path(), directory_error);
        }
        if (directory_error) {
            AddError(errors, "cannot create snapshot index directory");
            abort(errors);
            return false;
        }
        // First saves create chunks/region (and possibly the save directory itself): persist each
        // new directory entry through its parent before the index can become the commit point.
        const auto* ancestor_batch = detail::AncestorFlushBatch::current();
        for (const fs::path& directory :
             {index_path.parent_path().parent_path(), m_save_dir, m_save_dir.parent_path()}) {
            std::error_code exists_error;
            if (!directory.empty() && PublicationFilesystem::exists(directory, exists_error) &&
                (!ancestor_batch || !ancestor_batch->contains(directory)) &&
                !WorldSaveService::durable_flush_directory(directory, errors)) {
                abort(errors);
                return false;
            }
        }
        // Best effort for the ancestors above the save directory (a first world may have created
        // worlds/saves): a failure there cannot be repaired by rolling back.
        {
            fs::path ancestor = m_save_dir.parent_path();
            for (int level = 0; level < 3 && !ancestor.empty(); ++level) {
                if (!ancestor_batch || !ancestor_batch->contains(ancestor.parent_path()))
                    WorldSaveService::durable_flush_directory(ancestor.parent_path(), nullptr);
                const fs::path parent = ancestor.parent_path();
                if (parent == ancestor)
                    break;
                ancestor = parent;
            }
        }
        const bool published =
            m_artifacts
                ? WorldSaveService::write_file_durably(index_path, encoded, errors, m_artifacts)
                : WorldSaveService::durable_write_file(
                      index_path, encoded, errors, m_save_dir / "snapshot.json");
        if (!published) {
            abort(errors);
            return false;
        }
        m_state = State::Committed;
        release_registration();
        m_rollback_handles = {};
        auto actions = std::move(m_committed_actions);
        for (auto& action : actions) {
            try {
                action();
            } catch (const std::exception& error) {
                AddError(errors,
                         std::string("snapshot committed but memory acknowledgement failed: ") +
                             error.what());
            }
        }
        report_snapshot_step("commit-point", index_path);
        recover_pending_journal(m_save_dir, errors);
        m_ownership.reset();
        return true;
    } catch (const std::exception& ex) {
        AddError(errors, std::string("snapshot commit failed: ") + ex.what());
        if (m_state == State::Committed) {
            m_ownership.reset();
            return true; // cleanup faults cannot undo a published durable index
        }
        abort(errors);
        return false;
    }
}

void SaveTransaction::abort(std::vector<std::string>* errors) {
    if (m_state == State::CleanupPending) {
        // A failed cleanup already appended phases; replay that stream instead
        // of reconstructing a pre-cleanup document from the live entries.
        const TransactionOwnership ownership(m_save_dir);
        JournalDocument document;
        document.txn_id = m_txn_id;
        document.control_identity = m_control_identity;
        const auto journal = journal_directory(m_save_dir);
        if (!MatchesIdentity(ReceiptCarrier(m_save_dir, document), m_control_identity) &&
            !(MatchesIdentity(journal, m_journal_identity, true) &&
              (MatchesIdentity(journal / "txn.json", m_control_identity) ||
               MatchesIdentity(journal / "undo/cleanup.txn.json", m_control_identity)))) {
            if (journal_pending(m_save_dir))
                AddError(errors, "snapshot retry cleanup ownership changed");
            else if (m_artifacts && m_previous.generation == 0) {
                const auto error = m_artifacts->rollback();
                if (!error.empty())
                    AddError(errors, error);
                else
                    m_state = State::RolledBack;
            } else
                m_state = State::RolledBack;
            return;
        }
        if (recover_pending_journal(m_save_dir, errors) != RecoveryOutcome::Failed) {
            if (m_artifacts && m_previous.generation == 0) {
                const auto error = m_artifacts->rollback();
                if (!error.empty()) {
                    AddError(errors, error);
                    return;
                }
            }
            m_state = State::RolledBack;
        }
        return;
    }
    if (m_state != State::Open && m_state != State::Committing) {
        return;
    }
    m_rollback_handles = {};
    try {
        report_snapshot_step("before-rollback", m_save_dir);
        m_state = State::RollingBack;
        if (!m_artifacts || m_previous.generation != 0) {
            for (const auto& entry : m_entries) {
                if (!check_member_version(entry, errors)) {
                    m_state = State::RolledBack;
                    m_committed_actions.clear();
                    m_ownership.reset();
                    release_registration();
                    return;
                }
            }
        }
        if (!m_ownership)
            m_ownership = std::make_unique<TransactionOwnership>(m_save_dir);
        const auto journal = journal_directory(m_save_dir);
        if (m_entries.empty() && m_journal_identity != ArtifactIdentity{} &&
            SavedInputFile(journal / "txn.json").missing()) {
            // No control stream or member mutation is visible. Remove only
            // empty containers created and bound by this writer.
            const BoundPublicationStage undo_slot{.directory = journal,
                                                  .name = "undo",
                                                  .directory_identity = m_journal_identity,
                                                  .report = &report_snapshot_step};
            if ((m_undo_directory_identity != ArtifactIdentity{} &&
                 !WorldSaveService::remove_owned_entry(
                     journal / "undo", m_undo_directory_identity, errors, true, &undo_slot)) ||
                !WorldSaveService::remove_owned_entry(journal, m_journal_identity, errors, true))
                throw std::runtime_error("cannot discard unpublished snapshot journal");
            if (m_artifacts && m_previous.generation == 0) {
                const auto error = m_artifacts->rollback();
                if (!error.empty())
                    throw std::runtime_error(error);
            }
            m_state = State::RolledBack;
            m_committed_actions.clear();
            m_ownership.reset();
            release_registration();
            return;
        }
        JournalDocument document;
        {
            const SavedInputFile input(journal_directory(m_save_dir) / "txn.json");
            ArtifactIdentity identity{};
            std::string bytes, error;
            if (!input.identity(identity) || identity != m_control_identity ||
                !input.read(bytes, kMaxSnapshotIndexBytes) ||
                !ParseJournal(bytes, document, error) || document.txn_id != m_txn_id ||
                document.journal_identity != m_journal_identity ||
                document.undo_directory_identity != m_undo_directory_identity)
                throw std::runtime_error("cannot replay owned snapshot completion records");
        }
        for (auto& entry : document.entries) {
            const auto position = m_entry_indices.find(entry.path);
            if (position == m_entry_indices.end())
                throw std::runtime_error("unexpected live snapshot member");
            const auto& live = m_entries[position->second];
            entry.live_versions = {
                live.previous_version, live.installed_version, live.incoming_version};
        }
        if (m_artifacts && m_previous.generation == 0) {
            // Creation has no previous commit to restore. Its created-artifacts registry
            // retains identities and failed-rollback diagnostics until cleanup succeeds, so
            // the journal may retire first even if artifact rollback subsequently refuses.
            // Replacements must retain the recovery journal whenever rollback fails.
            std::map<fs::path, ArtifactIdentity> creation_inventory;
            if (!JournalInventory(
                    m_save_dir, document, m_control_identity, creation_inventory, errors))
                throw std::runtime_error("cannot admit initial snapshot cleanup inventory");
            m_artifacts->complete_files(
                journal_directory(m_save_dir),
                [&](const auto& path) { return creation_inventory.contains(path); },
                [&](const auto& path) {
                    const auto name =
                        Filesystem::GenericUtf8PathString(path.lexically_relative(m_save_dir));
                    return creation_inventory.contains(path) ||
                           name == kSnapshotIndexRelativePath || member_path_allowed(name);
                },
                [&](auto& files) {
                    return CompleteCreatedFiles(
                        m_save_dir, document, m_control_identity, files, errors);
                });
            m_state = State::CleanupPending;
            if (FinishJournal(m_save_dir, document, m_control_identity, errors)) {
                const auto error = m_artifacts->rollback();
                if (!error.empty())
                    AddError(errors, error);
                else
                    m_state = State::RolledBack;
            }
        } else {
            std::map<fs::path, ArtifactIdentity> inventory;
            if (JournalInventory(m_save_dir, document, m_control_identity, inventory, errors) &&
                RollbackEntries(m_save_dir, document, m_control_identity, errors)) {
                m_state = State::CleanupPending;
                if (FinishJournal(m_save_dir, document, m_control_identity, errors))
                    m_state = State::RolledBack;
            }
        }
    } catch (const std::exception& ex) {
        AddError(errors, std::string("snapshot rollback failed: ") + ex.what());
    }
    if (m_state != State::CleanupPending && m_state != State::RolledBack)
        m_state = m_artifacts && m_previous.generation == 0 ? State::Open : State::RolledBack;
    m_committed_actions.clear();
    m_ownership.reset();
    release_registration();
}

} // namespace Luminumbra::Persistence
